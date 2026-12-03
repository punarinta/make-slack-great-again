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

// Decodes an HTTP/1.1 chunked body (RFC 9112 §7.1): <hex-size>[;ext]\r\n then
// the chunk's bytes and \r\n, repeated, ended by a zero-size chunk and the
// trailer section. `body` is the request buffer from just past the headers.
struct ChunkedBody {
    ParseResult result = ParseResult::Incomplete;
    size_t      used   = 0; // Complete: bytes of the whole chunked message
    int         bad    = 0; // Bad: 400 malformed framing, 413 over the limit
};

ChunkedBody decodeChunked(std::string_view body, std::string *out, size_t limit) {
    out->clear();
    size_t pos = 0;
    for (;;) {
        const size_t eol = body.find("\r\n", pos);
        if (eol == std::string_view::npos)
            return {ParseResult::Incomplete, 0, 0};
        std::string_view line = body.substr(pos, eol - pos);
        // A chunk extension (;name=value) is ignored.
        const size_t     semi = line.find(';');
        if (semi != std::string_view::npos)
            line = line.substr(0, semi);
        line = trim(line);
        if (line.empty())
            return {ParseResult::Bad, 0, 400};
        size_t size = 0;
        for (char c : line) {
            const int digit = c >= '0' && c <= '9'   ? c - '0'
                              : c >= 'a' && c <= 'f' ? c - 'a' + 10
                              : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                                     : -1;
            if (digit < 0)
                return {ParseResult::Bad, 0, 400};
            size = size * 16 + size_t(digit);
            if (size > limit) // a chunk this big cannot fit the body limit
                return {ParseResult::Bad, 0, 413};
        }
        pos = eol + 2;
        if (size == 0) {
            // Trailer section: header lines, then an empty line.
            for (;;) {
                const size_t end = body.find("\r\n", pos);
                if (end == std::string_view::npos)
                    return {ParseResult::Incomplete, 0, 0};
                if (end == pos)
                    return {ParseResult::Complete, end + 2, 0};
                pos = end + 2;
            }
        }
        if (body.size() < pos + size + 2)
            return {ParseResult::Incomplete, 0, 0};
        if (out->size() + size > limit)
            return {ParseResult::Bad, 0, 413};
        out->append(body.substr(pos, size));
        if (body.substr(pos + size, 2) != "\r\n")
            return {ParseResult::Bad, 0, 400};
        pos += size + 2;
    }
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
    *req = Request{}; // a reused request must not keep the previous one's fields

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

    // Body: Transfer-Encoding: chunked takes precedence over Content-Length
    // (RFC 9112 §6.3), and a coding this server cannot frame is unanswerable.
    const size_t      bodyStart = headEnd + 4;
    const std::string te        = req->header("transfer-encoding");
    if (!te.empty()) {
        if (!iequals(trim(te), "chunked")) {
            *badStatus = 501;
            return ParseResult::Bad;
        }
        const ChunkedBody chunked = decodeChunked(buf.substr(bodyStart), &req->body, maxBody);
        if (chunked.result == ParseResult::Bad) {
            *badStatus = chunked.bad;
            return ParseResult::Bad;
        }
        if (chunked.result == ParseResult::Incomplete)
            return ParseResult::Incomplete;
        *consumed = bodyStart + chunked.used;
        return ParseResult::Complete;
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
    case 202:
        return "Accepted";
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
    case 411:
        return "Length Required";
    case 413:
        return "Payload Too Large";
    case 431:
        return "Request Header Fields Too Large";
    case 500:
        return "Internal Server Error";
    case 501:
        return "Not Implemented";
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
#ifdef SO_NOSIGPIPE
    // macOS/BSD have no MSG_NOSIGNAL: a write to a vanished peer raises
    // SIGPIPE unless the socket opts out here.
    const int one = 1;
    ::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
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

// > 0 bytes, 0 on orderly close, -2 when there was nothing to read yet (or a
// signal interrupted the call), -1 on a fatal error. Returning 0 for a
// spurious readiness would look like EOF and kill a live connection.
int readSocket(NativeSocket s, char *buf, int len) {
#ifdef _WIN32
    const int n = ::recv(s, buf, len, 0);
    if (n == SOCKET_ERROR)
        return retryable() ? -2 : -1;
    return n;
#else
    const ssize_t n = ::read(s, buf, size_t(len));
    if (n < 0)
        return retryable() ? -2 : -1;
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
#ifdef MSG_NOSIGNAL
    constexpr int kFlags = MSG_NOSIGNAL; // a peer that vanished must not raise SIGPIPE
#else
    constexpr int kFlags = 0; // BSD/macOS: SO_NOSIGPIPE is set on the socket instead
#endif
    const ssize_t n = ::send(s, buf, size_t(len), kFlags);
    if (n < 0)
        return retryable() ? -2 : -1;
    return int(n);
#endif
}

// The wake channel is a pipe on POSIX, where ::send does not work on an fd,
// and a loopback UDP socket pair on Windows. Same return convention.
int readWake(NativeSocket s, char *buf, int len) {
#ifdef _WIN32
    const int n = ::recv(s, buf, len, 0);
    if (n == SOCKET_ERROR)
        return retryable() ? -2 : -1;
    return n;
#else
    const ssize_t n = ::read(s, buf, size_t(len));
    if (n < 0)
        return retryable() ? -2 : -1;
    return int(n);
#endif
}

int writeWake(NativeSocket s, const char *buf, int len) {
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
        // Stops on 0 (drained), -2 (nothing left right now) and -1 alike.
        while (readWake(_wake, buf, int(sizeof buf)) > 0) {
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
        std::string  buf;                     // input so far
        std::string  out;                     // response bytes not yet written
        size_t       outOff          = 0;     // bytes of `out` already written
        bool         closing         = false; // no more reads are served
        bool         closeAfterFlush = false; // close once `out` has drained
        bool         sentContinue    = false; // a 100 Continue went out
    };

    // A reply queued from the loop thread: the connection id (an fd may be
    // closed and reused before it is written), the bytes, and whether the
    // connection must close after they are flushed.
    struct Queued {
        uint64_t    id;
        std::string bytes;
        bool        close;
    };

    plat::App               &app;
    Handler                  handler;
    NativeSocket             listen   = kNoSocket;
    NativeSocket             wakeRecv = kNoSocket;
    NativeSocket             wakeSend = kNoSocket;
    base::Thread             thread;
    base::Mutex              lock;         // guards `out`
    std::vector<Queued>      out;          // conn id → bytes to write
    std::map<uint64_t, Conn> conns;        // id → connection
    uint64_t                 nextId   = 1; // listener thread only
    // Written by stop() on the loop thread, read by the listener loop: atomic so
    // the listener is guaranteed to observe it (a plain bool would be a race).
    std::atomic<bool>        stopping = false;

    Impl(plat::App &a, Handler h) : app(a), handler(std::move(h)) {}

    void wakeUp() {
        if (!validSocket(wakeSend))
            return;
        const char                 c = 1;
        [[maybe_unused]] const int n = writeWake(wakeSend, &c, 1);
    }

    // Called from the loop thread (the handler's reply). Queued by connection id,
    // not fd: by the time it is written the fd may have closed and been reused.
    // `r.close` (Connection: close, or an error) closes the socket after the
    // bytes are flushed.
    void reply(uint64_t id, const Response &r) {
        base::Lock l(lock);
        out.push_back(Queued{id, serialize(r), r.close});
        wakeUp();
    }

    void loop();
    void serve(uint64_t id, Conn &c);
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

void Listener::Impl::serve(uint64_t id, Conn &c) {
    size_t used = 0;
    int    bad  = 0;
    for (;;) {
        // A fresh request per attempt: parseRequest fills one in place, and a
        // pipelined or retried parse must not inherit the previous fields.
        Request           req;
        const ParseResult pr = parseRequest(c.buf, &req, &used, &bad);
        if (pr == ParseResult::Incomplete) {
            // Expect: 100-continue: the headers are complete (that is why the
            // body is what is missing), so answer once before waiting for it.
            // A client that never sends the body just leaves the connection to
            // time out; the interim reply is a hint, not a promise.
            if (!c.sentContinue && c.buf.find("\r\n\r\n") != std::string::npos &&
                iequals(trim(req.header("expect")), "100-continue")) {
                c.out += "HTTP/1.1 100 Continue\r\n\r\n";
                c.sentContinue = true;
                flushConn(c);
            }
            return;
        }
        if (pr == ParseResult::Bad) {
            Response r;
            r.status = bad;
            r.body   = R"({"error":"bad request"})";
            r.close  = true;
            // Nothing after malformed bytes can be framed, so drop them rather
            // than re-parse and answer the same error forever.
            c.buf.clear();
            c.closing = true;
            reply(id, r);
            return;
        }
        c.sentContinue         = false; // this request is whole; the next may ask again
        Request    copy        = req;   // the loop owns it
        const bool clientClose = iequals(copy.header("connection"), "close");
        // The handler must run on the loop thread; its reply may come later and
        // is written from the listener thread. Capture the shared Impl so both
        // survive a Listener destroyed while this is still queued.
        auto       self        = shared_from_this();
        app.post([self, copy, id, clientClose] {
            self->handler(copy, [self, id, clientClose](Response r) {
                if (clientClose)
                    r.close = true;
                self->reply(id, r);
            });
        });
        c.buf.erase(0, used);
        if (clientClose) {
            // The client asked for one request only: ignore anything pipelined
            // behind it and close once this reply is flushed.
            c.closing = true;
            return;
        }
    }
}

void Listener::Impl::loop() {
    Poller poller(wakeRecv);
    while (!stopping) {
        poller.clear();
        poller.add(listen, true, false);
        poller.add(wakeRecv, true, false);
        for (auto &[id, c] : conns) {
            // A connection waiting on an async reply after its last request
            // takes no reads and has nothing to write: keep it out of the wait
            // so a hang-up on it cannot spin the loop before the reply comes.
            if (c.closing && c.outOff >= c.out.size())
                continue;
            // Wait for writability only when a response is still partly
            // unwritten, so a large body (an attachment's base64, a big CSV)
            // is flushed as the socket drains instead of being dropped. A
            // connection closing after its flush takes no more reads.
            poller.add(c.fd, !c.closing, c.outOff < c.out.size());
        }
        if (!poller.wait(500))
            continue;

        if (poller.readable(wakeRecv))
            poller.drainWake();

        // Responses to write: look the id up and drop a reply whose connection
        // has closed, rather than write to a socket the OS may have reused.
        std::vector<Queued> pending;
        {
            base::Lock l(lock);
            pending.swap(out);
        }
        for (auto &q : pending) {
            auto it = conns.find(q.id);
            if (it == conns.end())
                continue;
            it->second.out += q.bytes; // flush below, so a partial write is kept
            if (q.close)
                it->second.closing = it->second.closeAfterFlush = true;
        }
        // Flush every connection that has output queued. A partial write stays
        // in `out` and a writable wait (above) wakes us when the socket drains.
        for (auto it = conns.begin(); it != conns.end();) {
            Conn &c = it->second;
            if (!flushConn(c)) {
                closeSocket(c.fd);
                it = conns.erase(it);
                continue;
            }
            // A response that ends the conversation (Connection: close, an
            // error) closes the socket once all of its bytes are out.
            if (c.out.empty() && c.closeAfterFlush) {
                closeSocket(c.fd);
                it = conns.erase(it);
                continue;
            }
            ++it;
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
            if (c.closing || !poller.readable(c.fd)) {
                ++it;
                continue;
            }
            char      buf[16 * 1024];
            const int n = readSocket(c.fd, buf, int(sizeof buf));
            if (n == -2) {
                ++it; // spurious readiness (EAGAIN/EINTR): the connection is live
                continue;
            }
            if (n == 0 || n == -1) {
                closeSocket(c.fd);
                it = conns.erase(it);
                continue;
            }
            c.buf.append(buf, size_t(n));
            serve(it->first, c);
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
    // Bind both sockets before either connect(): Winsock implicitly binds a
    // UDP socket on connect(), and the later explicit bind() then fails.
    if (::bind(wakeRecv, reinterpret_cast<sockaddr *>(&recvAddr), sizeof recvAddr) != 0)
        return false;
    int len = sizeof recvAddr;
    if (::getsockname(wakeRecv, reinterpret_cast<sockaddr *>(&recvAddr), &len) != 0)
        return false;
    sockaddr_in sendAddr{};
    sendAddr.sin_family      = AF_INET;
    sendAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(wakeSend, reinterpret_cast<sockaddr *>(&sendAddr), sizeof sendAddr) != 0)
        return false;
    len = sizeof sendAddr;
    if (::getsockname(wakeSend, reinterpret_cast<sockaddr *>(&sendAddr), &len) != 0)
        return false;
    if (::connect(wakeSend, reinterpret_cast<sockaddr *>(&recvAddr), sizeof recvAddr) != 0)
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
