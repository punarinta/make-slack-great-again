#include "app/mcp/http.h"

#include "base/thread.h"
#include "plat/plat.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <errno.h>
#include <fcntl.h>
#include <map>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace mcp::http {

namespace {

bool iequals(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) ==
                      std::tolower(static_cast<unsigned char>(y));
           });
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
        s.remove_suffix(1);
    return s;
}

// Non-blocking and close-on-exec, set with fcntl: the socket() flags for these
// (SOCK_NONBLOCK/SOCK_CLOEXEC) are Linux/BSD-only and macOS has neither. False
// when fcntl fails, so a caller can refuse to serve on a blocking socket.
bool setNonBlockingCloexec(int fd) {
    if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0)
        return false;
    const int flags = ::fcntl(fd, F_GETFL);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

} // namespace

std::string Request::header(std::string_view name) const {
    for (const auto &[k, v] : headers)
        if (iequals(k, name))
            return v;
    return {};
}

ParseResult parseRequest(
    std::string_view buf,
    Request         *req,
    size_t          *consumed,
    int             *badStatus,
    size_t           maxHeader,
    size_t           maxBody
) {
    const size_t headEnd = buf.find("\r\n\r\n");
    if (headEnd == std::string_view::npos) {
        if (buf.size() > maxHeader) {
            *badStatus = 431;
            return ParseResult::Bad;
        }
        return ParseResult::Incomplete;
    }
    if (headEnd > maxHeader) {
        *badStatus = 431;
        return ParseResult::Bad;
    }

    // Request line: METHOD SP TARGET SP HTTP/1.x
    const std::string_view head    = buf.substr(0, headEnd);
    const size_t           lineEnd = head.find("\r\n");
    const std::string_view line    = head.substr(0, lineEnd);
    const size_t           sp1     = line.find(' ');
    const size_t           sp2     = sp1 == std::string_view::npos ? sp1 : line.find(' ', sp1 + 1);
    if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
        *badStatus = 400;
        return ParseResult::Bad;
    }
    req->method                    = std::string(line.substr(0, sp1));
    req->target                    = std::string(line.substr(sp1 + 1, sp2 - sp1 - 1));
    const std::string_view version = line.substr(sp2 + 1);
    if (version.substr(0, 5) != "HTTP/") {
        *badStatus = 400;
        return ParseResult::Bad;
    }
    const size_t q = req->target.find('?');
    if (q == std::string::npos) {
        req->path = req->target;
    } else {
        req->path  = req->target.substr(0, q);
        req->query = req->target.substr(q + 1);
    }

    // Headers.
    size_t pos = lineEnd == std::string_view::npos ? head.size() : lineEnd + 2;
    while (pos < head.size()) {
        const size_t           eol = head.find("\r\n", pos);
        const size_t           end = eol == std::string_view::npos ? head.size() : eol;
        const std::string_view h   = head.substr(pos, end - pos);
        const size_t           c   = h.find(':');
        if (c != std::string_view::npos)
            req->headers.emplace_back(
                std::string(h.substr(0, c)), std::string(trim(h.substr(c + 1)))
            );
        pos = end + 2;
    }

    // Body by Content-Length.
    size_t            len = 0;
    const std::string cl  = req->header("content-length");
    if (!cl.empty()) {
        for (char c : cl) {
            if (c < '0' || c > '9') {
                *badStatus = 400;
                return ParseResult::Bad;
            }
            len = len * 10 + size_t(c - '0');
            if (len > maxBody) {
                *badStatus = 413;
                return ParseResult::Bad;
            }
        }
    }
    const size_t bodyStart = headEnd + 4;
    if (buf.size() < bodyStart + len)
        return ParseResult::Incomplete;
    req->body = std::string(buf.substr(bodyStart, len));
    *consumed = bodyStart + len;
    return ParseResult::Complete;
}

const char *statusText(int status) {
    switch (status) {
    case 200:
        return "OK";
    case 204:
        return "No Content";
    case 400:
        return "Bad Request";
    case 401:
        return "Unauthorized";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 413:
        return "Payload Too Large";
    case 431:
        return "Request Header Fields Too Large";
    case 500:
        return "Internal Server Error";
    case 503:
        return "Service Unavailable";
    case 504:
        return "Gateway Timeout";
    default:
        return "OK";
    }
}

std::string serialize(const Response &r) {
    std::string out = "HTTP/1.1 ";
    out += std::to_string(r.status);
    out += ' ';
    out += statusText(r.status);
    out += "\r\n";
    out += "Content-Type: ";
    out += r.contentType;
    out += "\r\nContent-Length: ";
    out += std::to_string(r.body.size());
    out += "\r\n";
    for (const auto &[k, v] : r.headers) {
        out += k;
        out += ": ";
        out += v;
        out += "\r\n";
    }
    if (r.close)
        out += "Connection: close\r\n";
    out += "\r\n";
    out += r.body;
    return out;
}

#ifdef _WIN32
// Windows is out of scope for the MCP server.
Listener::Listener(plat::App &, Handler) : _impl(nullptr) {}
Listener::~Listener() = default;
bool Listener::start(int, std::string *error) {
    if (error)
        *error = "not supported";
    return false;
}
void Listener::stop() {}
#else

struct Listener::Impl : std::enable_shared_from_this<Listener::Impl> {
    struct Conn {
        int         fd = -1;
        std::string buf;        // input so far
        std::string out;        // response bytes not yet written
        size_t      outOff = 0; // bytes of `out` already written
    };

    plat::App                                    &app;
    Handler                                       handler;
    int                                           listen  = -1;
    int                                           wake[2] = {-1, -1};
    base::Thread                                  thread;
    base::Mutex                                   lock;         // guards `out`
    std::vector<std::pair<uint64_t, std::string>> out;          // conn id → response bytes
    std::map<uint64_t, Conn>                      conns;        // id → open connection
    uint64_t                                      nextId   = 1; // listener thread only
    // Written by stop() on the loop thread, read by the listener loop: atomic so
    // the listener is guaranteed to observe it (a plain bool would be a race).
    std::atomic<bool>                             stopping = false;

    Impl(plat::App &a, Handler h) : app(a), handler(std::move(h)) {}

    void wakeUp() {
        const char                     c = 1;
        [[maybe_unused]] const ssize_t n = ::write(wake[1], &c, 1);
    }

    // Called from the loop thread (the handler's reply). Queued by connection id,
    // not fd: by the time it is written the fd may have closed and been reused.
    void reply(uint64_t id, const Response &r) {
        base::Lock l(lock);
        out.emplace_back(id, serialize(r));
        wakeUp();
    }

    void loop();
    void serve(uint64_t id, std::string &buf);
    // Writes as much of `c.out` as the non-blocking socket accepts. Returns
    // false when the connection is dead (a fatal write error) and should be
    // closed; a partial write (EAGAIN) leaves the rest buffered, and the loop
    // watches POLLOUT for it.
    bool flushConn(Conn &c);
};

bool Listener::Impl::flushConn(Conn &c) {
    while (c.outOff < c.out.size()) {
        const ssize_t n = ::write(c.fd, c.out.data() + c.outOff, c.out.size() - c.outOff);
        if (n > 0) {
            c.outOff += size_t(n);
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            return true; // the socket is full (or a signal): retry on POLLOUT
        return false;    // a real error (EPIPE, ECONNRESET): drop the connection
    }
    c.out.clear();
    c.outOff = 0;
    return true;
}

void Listener::Impl::serve(uint64_t id, std::string &buf) {
    Request req;
    size_t  used = 0;
    int     bad  = 0;
    for (;;) {
        const ParseResult pr = parseRequest(buf, &req, &used, &bad);
        if (pr == ParseResult::Incomplete)
            return;
        if (pr == ParseResult::Bad) {
            Response r;
            r.status = bad;
            r.body   = R"({"error":"bad request"})";
            r.close  = true;
            reply(id, r);
            return;
        }
        Request copy = req; // the loop owns it
        // The handler must run on the loop thread; its reply may come later and
        // is written from the listener thread. Capture the shared Impl so both
        // survive a Listener destroyed while this is still queued.
        auto    self = shared_from_this();
        app.post([self, copy, id] {
            self->handler(copy, [self, id](Response r) { self->reply(id, r); });
        });
        buf.erase(0, used);
        if (copy.header("connection") == "close")
            return;
    }
}

void Listener::Impl::loop() {
    while (!stopping) {
        std::vector<pollfd>   fds;
        std::vector<uint64_t> ids; // parallel to fds[2..]: the connection id
        fds.push_back({listen, POLLIN, 0});
        fds.push_back({wake[0], POLLIN, 0});
        for (auto &[id, c] : conns) {
            // Watch POLLOUT only when a response is still partly unwritten, so
            // a large body (an attachment's base64, a big CSV) is flushed as
            // the socket drains instead of being dropped on EAGAIN.
            short events = POLLIN;
            if (c.outOff < c.out.size())
                events |= POLLOUT;
            fds.push_back({c.fd, events, 0});
            ids.push_back(id);
        }
        if (::poll(fds.data(), nfds_t(fds.size()), 500) <= 0)
            continue;

        if (fds[1].revents & POLLIN) {
            char b[64];
            while (::read(wake[0], b, sizeof b) > 0) {
            }
        }
        // Responses to write: look the id up and drop a reply whose connection
        // has closed, rather than write to an fd the OS may have reused.
        std::vector<std::pair<uint64_t, std::string>> pending;
        {
            base::Lock l(lock);
            pending.swap(out);
        }
        for (auto &[id, bytes] : pending) {
            auto it = conns.find(id);
            if (it == conns.end())
                continue;
            it->second.out += bytes; // flush below, so a partial write is kept
        }
        // Flush every connection that has output queued. A partial write stays
        // in `out` and POLLOUT (above) wakes us when the socket can take more.
        for (auto it = conns.begin(); it != conns.end();) {
            if (!flushConn(it->second)) {
                ::close(it->second.fd);
                it = conns.erase(it);
            } else {
                ++it;
            }
        }

        if (fds[0].revents & POLLIN) {
            for (;;) {
                const int c = ::accept(listen, nullptr, nullptr);
                if (c < 0)
                    break;
                if (!setNonBlockingCloexec(c)) {
                    ::close(c);
                    continue;
                }
                if (conns.size() >= 16) {
                    const std::string busy =
                        "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n"
                        "Connection: close\r\n\r\n";
                    [[maybe_unused]] const ssize_t n = ::write(c, busy.data(), busy.size());
                    ::close(c);
                    continue;
                }
                conns.emplace(nextId++, Conn{c, std::string()});
            }
        }
        // Reads.
        for (size_t i = 2; i < fds.size(); ++i) {
            const uint64_t id = ids[i - 2];
            if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR)))
                continue;
            auto it = conns.find(id);
            if (it == conns.end())
                continue;
            char          buf[16 * 1024];
            const ssize_t n = ::read(it->second.fd, buf, sizeof buf);
            if (n <= 0) {
                ::close(it->second.fd);
                conns.erase(it);
                continue;
            }
            it->second.buf.append(buf, size_t(n));
            serve(id, it->second.buf);
        }
    }
    for (auto &[_, c] : conns)
        ::close(c.fd);
}

Listener::Listener(plat::App &app, Handler handler)
    : _impl(std::make_shared<Impl>(app, std::move(handler))) {}

Listener::~Listener() {
    stop();
}

bool Listener::start(int port, std::string *error) {
    Impl &i  = *_impl;
    i.listen = ::socket(AF_INET, SOCK_STREAM, 0);
    if (i.listen < 0) {
        if (error)
            *error = "socket";
        return false;
    }
    // Non-blocking: the accept loop drains what is ready and returns to poll;
    // a blocking listener would stall there waiting for the next connection.
    if (!setNonBlockingCloexec(i.listen)) {
        if (error)
            *error = "fcntl";
        ::close(i.listen);
        i.listen = -1;
        return false;
    }
    int one = 1;
    ::setsockopt(i.listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = htons(uint16_t(port));
    if (::bind(i.listen, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0 ||
        ::listen(i.listen, 16) != 0) {
        if (error)
            *error = "bind";
        ::close(i.listen);
        i.listen = -1;
        return false;
    }
    sockaddr_in got{};
    socklen_t   gl = sizeof got;
    ::getsockname(i.listen, reinterpret_cast<sockaddr *>(&got), &gl);
    _port = ntohs(got.sin_port);
    if (::pipe(i.wake) != 0 || !setNonBlockingCloexec(i.wake[0]) ||
        !setNonBlockingCloexec(i.wake[1])) {
        if (error)
            *error = "pipe";
        if (i.wake[0] >= 0)
            ::close(i.wake[0]);
        if (i.wake[1] >= 0)
            ::close(i.wake[1]);
        i.wake[0] = i.wake[1] = -1;
        ::close(i.listen);
        i.listen = -1;
        _port    = 0;
        return false;
    }
    // The thread keeps the Impl alive on its own reference: a Listener that is
    // destroyed without stop() cannot free what the listener loop is using.
    auto self = _impl;
    self->thread.start([self] { self->loop(); });
    return true;
}

void Listener::stop() {
    if (!_impl)
        return;
    // Atomic exchange: two callers racing stop() must not both join() the thread.
    if (_impl->stopping.exchange(true))
        return;
    _impl->wakeUp();
    _impl->thread.join();
    if (_impl->listen >= 0)
        ::close(_impl->listen);
    if (_impl->wake[0] >= 0) {
        ::close(_impl->wake[0]);
        ::close(_impl->wake[1]);
    }
    _impl->listen  = -1;
    _impl->wake[0] = _impl->wake[1] = -1;
}

#endif // _WIN32

} // namespace mcp::http
