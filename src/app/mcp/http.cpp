// winsock2.h must precede any windows.h, which a backend header may pull in.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include "app/mcp/http.h"

#include "base/thread.h"
#include "plat/plat.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <map>

#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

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

namespace {

// One socket type across POSIX and Winsock: an int fd there, a SOCKET here.
#ifdef _WIN32
using NativeSocket               = SOCKET;
constexpr NativeSocket kNoSocket = INVALID_SOCKET;
#else
using NativeSocket               = int;
constexpr NativeSocket kNoSocket = -1;
#endif

bool validSocket(NativeSocket s) {
#ifdef _WIN32
    return s != INVALID_SOCKET;
#else
    return s >= 0;
#endif
}

// Winsock needs one process-wide WSAStartup. The app may start and stop the
// server many times, so initialise once and let exit reclaim it.
bool socketLayerStart() {
#ifdef _WIN32
    static const bool ok = [] {
        WSADATA wsa{};
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    return ok;
#else
    return true;
#endif
}

void closeSocket(NativeSocket s) {
    if (!validSocket(s))
        return;
#ifdef _WIN32
    ::closesocket(s);
#else
    ::close(s);
#endif
}

// Non-blocking, and (on POSIX) close-on-exec. Windows sockets are not
// inherited unless made so, which is the same protection.
bool setNonBlockingCloexec(NativeSocket s) {
#ifdef _WIN32
    u_long one = 1;
    return ::ioctlsocket(s, FIONBIO, &one) == 0;
#else
    if (::fcntl(s, F_SETFD, FD_CLOEXEC) != 0)
        return false;
    const int flags = ::fcntl(s, F_GETFL);
    return flags >= 0 && ::fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

// True when the last read/write failed only because a non-blocking socket
// had nothing to do (or a signal interrupted the call).
bool retryable() {
#ifdef _WIN32
    return ::WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

// > 0 bytes, 0 on orderly close (or a spurious readiness), -1 on an error.
int readSocket(NativeSocket s, char *buf, int len) {
#ifdef _WIN32
    const int n = ::recv(s, buf, len, 0);
    return n == SOCKET_ERROR ? (retryable() ? 0 : -1) : n;
#else
    const ssize_t n = ::read(s, buf, size_t(len));
    if (n < 0)
        return retryable() ? 0 : -1;
    return int(n);
#endif
}

// > 0 bytes written, -2 when the socket is full or a signal interrupted,
// -1 on a fatal error.
int writeSocket(NativeSocket s, const char *buf, int len) {
#ifdef _WIN32
    const int n = ::send(s, buf, len, 0);
    if (n == SOCKET_ERROR)
        return retryable() ? -2 : -1;
    return n;
#else
    const ssize_t n = ::write(s, buf, size_t(len));
    if (n < 0)
        return retryable() ? -2 : -1;
    return int(n);
#endif
}

// One wait over the listener, the wake channel and every open connection.
// POSIX uses poll() with a self-pipe; Windows has no selectable pipe HANDLE,
// so its wake channel is a pair of connected loopback UDP sockets and the
// wait is select().
class Poller {
public:
    explicit Poller(NativeSocket wake) : _wake(wake) {}

    void clear() { _items.clear(); }

    void add(NativeSocket s, bool read, bool write) {
        _items.push_back(Item{s, read, write, false, false});
    }

    // false on timeout or a wait error; the ready flags only mean something
    // when it returns true.
    bool wait(int timeoutMs) {
#ifdef _WIN32
        fd_set rd;
        fd_set wr;
        FD_ZERO(&rd);
        FD_ZERO(&wr);
        for (const Item &it : _items) {
            if (it.read)
                FD_SET(it.sock, &rd);
            if (it.write)
                FD_SET(it.sock, &wr);
        }
        timeval   tv{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
        const int n = ::select(0, &rd, &wr, nullptr, &tv);
        if (n == SOCKET_ERROR)
            return false;
        for (Item &it : _items) {
            it.readable   = FD_ISSET(it.sock, &rd) != 0;
            it.writeReady = FD_ISSET(it.sock, &wr) != 0;
        }
        return n > 0;
#else
        std::vector<pollfd> fds;
        fds.reserve(_items.size());
        for (const Item &it : _items) {
            short events = 0;
            if (it.read)
                events |= POLLIN;
            if (it.write)
                events |= POLLOUT;
            fds.push_back({it.sock, events, 0});
        }
        if (::poll(fds.data(), nfds_t(fds.size()), timeoutMs) <= 0)
            return false;
        for (size_t i = 0; i < _items.size(); ++i) {
            _items[i].readable   = (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) != 0;
            _items[i].writeReady = (fds[i].revents & POLLOUT) != 0;
        }
        return true;
#endif
    }

    bool readable(NativeSocket s) const { return find(s).readable; }

    // Drains the wake channel so the next wait() can block again. A pipe (or
    // UDP socket) is non-blocking: read until it has nothing left.
    void drainWake() {
        char buf[64];
        while (readSocket(_wake, buf, int(sizeof buf)) > 0) {
        }
    }

private:
    struct Item {
        NativeSocket sock;
        bool         read;
        bool         write;
        bool         readable   = false;
        bool         writeReady = false;
    };

    const Item &find(NativeSocket s) const {
        for (const Item &it : _items)
            if (it.sock == s)
                return it;
        static const Item kNone{kNoSocket, false, false, false, false};
        return kNone;
    }

    NativeSocket      _wake;
    std::vector<Item> _items;
};

} // namespace

struct Listener::Impl : std::enable_shared_from_this<Listener::Impl> {
    struct Conn {
        NativeSocket fd = kNoSocket;
        std::string  buf;        // input so far
        std::string  out;        // response bytes not yet written
        size_t       outOff = 0; // bytes of `out` already written
    };

    plat::App                                    &app;
    Handler                                       handler;
    NativeSocket                                  listen   = kNoSocket;
    NativeSocket                                  wakeRecv = kNoSocket;
    NativeSocket                                  wakeSend = kNoSocket;
    base::Thread                                  thread;
    base::Mutex                                   lock;         // guards `out`
    std::vector<std::pair<uint64_t, std::string>> out;          // conn id → bytes
    std::map<uint64_t, Conn>                      conns;        // id → connection
    uint64_t                                      nextId   = 1; // listener thread only
    // Written by stop() on the loop thread, read by the listener loop: atomic so
    // the listener is guaranteed to observe it (a plain bool would be a race).
    std::atomic<bool>                             stopping = false;

    Impl(plat::App &a, Handler h) : app(a), handler(std::move(h)) {}

    void wakeUp() {
        if (!validSocket(wakeSend))
            return;
        const char                 c = 1;
        [[maybe_unused]] const int n = writeSocket(wakeSend, &c, 1);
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
    // Opens the wake channel (a self-pipe on POSIX, a loopback UDP pair on
    // Windows) and closes it; false when the OS refuses.
    bool openWake();
    void closeWake();
    // Writes as much of `c.out` as the non-blocking socket accepts. Returns
    // false when the connection is dead (a fatal write error) and should be
    // closed; a partial write leaves the rest buffered, and the loop waits for
    // writability for it.
    bool flushConn(Conn &c);
};

bool Listener::Impl::flushConn(Conn &c) {
    while (c.outOff < c.out.size()) {
        // Chunked so the length stays an int on every platform.
        const size_t left = c.out.size() - c.outOff;
        const int    n =
            writeSocket(c.fd, c.out.data() + c.outOff, int(left > (1u << 20) ? (1u << 20) : left));
        if (n > 0) {
            c.outOff += size_t(n);
            continue;
        }
        if (n == -2)
            return true; // the socket is full (or a signal): retry when writable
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
    Poller poller(wakeRecv);
    while (!stopping) {
        poller.clear();
        poller.add(listen, true, false);
        poller.add(wakeRecv, true, false);
        for (auto &[id, c] : conns) {
            // Wait for writability only when a response is still partly
            // unwritten, so a large body (an attachment's base64, a big CSV)
            // is flushed as the socket drains instead of being dropped.
            poller.add(c.fd, true, c.outOff < c.out.size());
        }
        if (!poller.wait(500))
            continue;

        if (poller.readable(wakeRecv))
            poller.drainWake();

        // Responses to write: look the id up and drop a reply whose connection
        // has closed, rather than write to a socket the OS may have reused.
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
        // in `out` and a writable wait (above) wakes us when the socket drains.
        for (auto it = conns.begin(); it != conns.end();) {
            if (!flushConn(it->second)) {
                closeSocket(it->second.fd);
                it = conns.erase(it);
            } else {
                ++it;
            }
        }

        if (poller.readable(listen)) {
            for (;;) {
                const NativeSocket c = ::accept(listen, nullptr, nullptr);
                if (!validSocket(c))
                    break;
                if (!setNonBlockingCloexec(c)) {
                    closeSocket(c);
                    continue;
                }
                if (conns.size() >= 16) {
                    static constexpr char kBusy[] =
                        "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n"
                        "Connection: close\r\n\r\n";
                    [[maybe_unused]] const int n = writeSocket(c, kBusy, int(sizeof kBusy) - 1);
                    closeSocket(c);
                    continue;
                }
                Conn conn;
                conn.fd = c;
                conns.emplace(nextId++, std::move(conn));
            }
        }
        // Reads.
        for (auto it = conns.begin(); it != conns.end();) {
            Conn &c = it->second;
            if (!poller.readable(c.fd)) {
                ++it;
                continue;
            }
            char      buf[16 * 1024];
            const int n = readSocket(c.fd, buf, int(sizeof buf));
            if (n <= 0) {
                closeSocket(c.fd);
                it = conns.erase(it);
                continue;
            }
            c.buf.append(buf, size_t(n));
            serve(it->first, c.buf);
            ++it;
        }
    }
    for (auto &[_, c] : conns)
        closeSocket(c.fd);
}

// The wake channel: a self-pipe on POSIX; a pair of connected loopback UDP
// sockets on Windows, where a pipe HANDLE cannot be select()ed.
bool Listener::Impl::openWake() {
#ifdef _WIN32
    wakeRecv = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    wakeSend = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (!validSocket(wakeRecv) || !validSocket(wakeSend))
        return false;
    sockaddr_in recvAddr{};
    recvAddr.sin_family      = AF_INET;
    recvAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(wakeRecv, reinterpret_cast<sockaddr *>(&recvAddr), sizeof recvAddr) != 0)
        return false;
    int len = sizeof recvAddr;
    if (::getsockname(wakeRecv, reinterpret_cast<sockaddr *>(&recvAddr), &len) != 0)
        return false;
    if (::connect(wakeSend, reinterpret_cast<sockaddr *>(&recvAddr), sizeof recvAddr) != 0)
        return false;
    sockaddr_in sendAddr{};
    sendAddr.sin_family      = AF_INET;
    sendAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(wakeSend, reinterpret_cast<sockaddr *>(&sendAddr), sizeof sendAddr) != 0)
        return false;
    len = sizeof sendAddr;
    if (::getsockname(wakeSend, reinterpret_cast<sockaddr *>(&sendAddr), &len) != 0)
        return false;
    if (::connect(wakeRecv, reinterpret_cast<sockaddr *>(&sendAddr), sizeof sendAddr) != 0)
        return false;
    return setNonBlockingCloexec(wakeRecv) && setNonBlockingCloexec(wakeSend);
#else
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0)
        return false;
    wakeRecv = fds[0];
    wakeSend = fds[1];
    return setNonBlockingCloexec(wakeRecv) && setNonBlockingCloexec(wakeSend);
#endif
}

void Listener::Impl::closeWake() {
    closeSocket(wakeRecv);
    closeSocket(wakeSend);
    wakeRecv = kNoSocket;
    wakeSend = kNoSocket;
}

Listener::Listener(plat::App &app, Handler handler)
    : _impl(std::make_shared<Impl>(app, std::move(handler))) {}

Listener::~Listener() {
    stop();
}

bool Listener::start(int port, std::string *error) {
    if (!socketLayerStart()) {
        if (error)
            *error = "winsock";
        return false;
    }
    Impl &i  = *_impl;
    i.listen = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (!validSocket(i.listen)) {
        if (error)
            *error = "socket";
        return false;
    }
    // Non-blocking: the accept loop drains what is ready and returns to wait;
    // a blocking listener would stall there waiting for the next connection.
    if (!setNonBlockingCloexec(i.listen)) {
        if (error)
            *error = "socket options";
        closeSocket(i.listen);
        i.listen = kNoSocket;
        return false;
    }
    int one = 1;
#ifdef _WIN32
    // SO_REUSEADDR on Windows lets another process take the port; the
    // exclusive option is the safe equivalent of the POSIX default.
    ::setsockopt(
        i.listen, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&one), sizeof one
    );
#else
    ::setsockopt(i.listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = htons(uint16_t(port));
    if (::bind(i.listen, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0 ||
        ::listen(i.listen, 16) != 0) {
        if (error)
            *error = "bind";
        closeSocket(i.listen);
        i.listen = kNoSocket;
        return false;
    }
    sockaddr_in got{};
#ifdef _WIN32
    int gl = sizeof got;
#else
    socklen_t gl = sizeof got;
#endif
    ::getsockname(i.listen, reinterpret_cast<sockaddr *>(&got), &gl);
    _port = ntohs(got.sin_port);
    if (!i.openWake()) {
        if (error)
            *error = "wake";
        i.closeWake();
        closeSocket(i.listen);
        i.listen = kNoSocket;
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
    closeSocket(_impl->listen);
    _impl->closeWake();
    _impl->listen = kNoSocket;
}

} // namespace mcp::http
