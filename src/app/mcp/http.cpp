// winsock2.h must precede any windows.h, which a backend header may pull in.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX // SetHandleInformation pulls windows.h; keep std::min intact
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#endif

#include "app/mcp/http.h"

#include "base/str.h"
#include "base/thread.h"
#include "base/time.h"
#include "plat/plat.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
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

using str::iequals;

// Optional whitespace (RFC 9110 OWS) is space and tab only; str::trim also
// takes CR/LF, which would accept a bare-LF chunk-size line.
std::string_view trim(std::string_view s) {
    return prim::trim(s, " \t");
}

// Decodes an HTTP/1.1 chunked body (RFC 9112 §7.1): <hex-size>[;ext]\r\n then
// the chunk's bytes and \r\n, repeated, ended by a zero-size chunk and the
// trailer section. `body` is the request buffer from just past the headers.
// A null `out` only frames the message, so a partial body is not copied on
// every read; the caller decodes once it is Complete.
struct ChunkedBody {
    ParseResult result = ParseResult::Incomplete;
    size_t      used   = 0; // Complete: bytes of the whole chunked message
    int         bad    = 0; // Bad: 400 malformed framing, 413 over the limit
};

ChunkedBody decodeChunked(std::string_view body, std::string *out, size_t limit) {
    size_t pos   = 0;
    size_t total = 0; // body bytes so far, for the limit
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
        if (total + size > limit)
            return {ParseResult::Bad, 0, 413};
        total += size;
        if (out)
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
        const ChunkedBody chunked = decodeChunked(buf.substr(bodyStart), nullptr, maxBody);
        if (chunked.result == ParseResult::Bad) {
            *badStatus = chunked.bad;
            return ParseResult::Bad;
        }
        if (chunked.result == ParseResult::Incomplete)
            return ParseResult::Incomplete;
        decodeChunked(buf.substr(bodyStart), &req->body, maxBody); // framed: now copy once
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
    std::string out;
    out.reserve(256 + r.contentType.size() + r.body.size()); // status line and headers fit 256
    out += "HTTP/1.1 ";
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

// Closes an accepted connection. On Windows the default graceful close puts
// the socket into TIME_WAIT, and SO_EXCLUSIVEADDRUSE (the exclusive bind this
// server uses) then refuses to rebind the port until it drains, so MCP off and
// straight back on after a request would fail. An abortive close (linger 0)
// resets out of TIME_WAIT. Only used once the reply has been flushed, or when
// the connection is already dead.
void closeAccepted(NativeSocket s) {
    if (!validSocket(s))
        return;
#ifdef _WIN32
    const linger l{1, 0};
    ::setsockopt(s, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char *>(&l), sizeof l);
#endif
    closeSocket(s);
}

#ifdef _WIN32
// Sends FIN but keeps reading. Used on Windows once a reply is flushed: an
// abortive close (the only way out of TIME_WAIT under SO_EXCLUSIVEADDRUSE)
// resets, and a reset can discard data the peer has not read yet. Half-closing
// first lets it read the whole reply; the caller resets once it closes.
void halfCloseSend(NativeSocket s) {
    if (validSocket(s))
        ::shutdown(s, SD_SEND);
}
#endif

// Non-blocking, and close-on-exec: POSIX via FD_CLOEXEC; on Windows by
// clearing the inheritable flag, since socket() handles are inheritable by
// default and a child the app spawns (the Claude relay uses CreateProcessW
// with inheritance on) would otherwise hold the listen socket and its port.
bool setNonBlockingCloexec(NativeSocket s) {
#ifdef _WIN32
    u_long one = 1;
    if (::ioctlsocket(s, FIONBIO, &one) != 0)
        return false;
    return ::SetHandleInformation(reinterpret_cast<HANDLE>(s), HANDLE_FLAG_INHERIT, 0) != 0;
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

#ifdef _WIN32
// A stale ICMP "port unreachable" is reported as WSAECONNRESET on the next
// send on a connected UDP socket. The wake channel is a pair of connected UDP
// sockets, and a lost wake byte means select() never returns, so stop() would
// join forever. Disable that reporting. SIO_UDP_CONNRESET lives in mstcpip.h,
// which this file does not otherwise pull in.
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
void disableUdpConnReset(NativeSocket s) {
    BOOL  off = FALSE;
    DWORD got = 0;
    ::WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, nullptr, 0, &got, nullptr, nullptr);
}
#endif

// True when the last read/write failed only because a non-blocking socket
// had nothing to do (or a signal interrupted the call).
bool retryable() {
#ifdef _WIN32
    return ::WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

// True when the last accept() failed for a resource reason (out of
// descriptors, buffers or memory). The pending connection stays in the
// backlog, so the listener remains readable and the loop must not re-poll it
// at once or it would spin at full CPU.
bool acceptOverloaded() {
#ifdef _WIN32
    const int e = ::WSAGetLastError();
    return e == WSAEMFILE || e == WSAENOBUFS;
#else
    return errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM;
#endif
}

// A connection that has neither read, queued nor flushed anything for this
// long is dropped, so an idle local process cannot hold all 16 slots forever.
constexpr int kIdleTimeoutMs   = 5 * 60 * 1000;
// After a resource failure (accept overloaded), poll on a short timer so the
// loop retries accept instead of spinning on a listener that stays readable.
constexpr int kAcceptBackoffMs = 100;

// A single request's framing limits. parseRequest() is handed these, and the
// read loop caps a connection's buffer at kMaxRequest, so the two cannot drift.
constexpr size_t kMaxHeader  = 64 * 1024;
constexpr size_t kMaxBody    = 1024 * 1024;
// A whole request: the header block, the body, and the framing around a chunked
// body (chunk-size lines, trailers) that the body limit does not count.
constexpr size_t kMaxRequest = kMaxHeader + kMaxBody + 4096;

// The idle timeout, with a test-only override (MSGA_MCP_IDLE_TIMEOUT_MS, a
// positive millisecond count) so a suite need not wait five minutes.
int idleTimeoutMs() {
    if (const char *v = std::getenv("MSGA_MCP_IDLE_TIMEOUT_MS")) {
        const int ms = std::atoi(v);
        if (ms > 0)
            return ms;
    }
    return kIdleTimeoutMs;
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
    // when it returns true. A negative timeout waits until something is ready.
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
        const int n = ::select(0, &rd, &wr, nullptr, timeoutMs < 0 ? nullptr : &tv);
        if (n == SOCKET_ERROR)
            return false;
        for (Item &it : _items) {
            it.readable   = FD_ISSET(it.sock, &rd) != 0;
            it.writeReady = FD_ISSET(it.sock, &wr) != 0;
        }
        return n > 0;
#else
        std::vector<pollfd> &fds = _fds; // reused: no allocation per wait
        fds.clear();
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
#ifndef _WIN32
    std::vector<pollfd> _fds;
#endif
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
        bool         halfClosed      = false; // Windows: FIN sent, awaiting the peer
        bool         rejected        = false; // a 503: does not count toward the cap
        int          pending         = 0;     // requests posted, awaiting a reply
        int64_t      lastActive      = 0;     // monotonicMs of the last traffic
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
        const char c = 1;
#ifdef _WIN32
        // A connected UDP send can fail transiently: WSAEWOULDBLOCK when the
        // receive queue is momentarily full, or a stale WSAECONNRESET. A lost
        // wake byte means select() never returns, so retry; after a reset the
        // next send succeeds. The receive queue already holds a byte when the
        // send is blocked, so that case cannot lose the wake either.
        for (int i = 0; i < 4; ++i)
            if (writeSocket(wakeSend, &c, 1) >= 0)
                break;
#else
        // A pipe: ::send (writeSocket) does not work on a non-socket fd.
        [[maybe_unused]] const ssize_t n = ::write(wakeSend, &c, 1);
#endif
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
            c.lastActive = base::monotonicMs();
            continue;
        }
        if (n == -2)
            return true; // the socket is full (or a signal): retry when writable
        return false;    // a real error (EPIPE, ECONNRESET): drop the connection
    }
    std::string().swap(c.out); // release a big reply's buffer; a keep-alive conn may idle long
    c.outOff = 0;
    return true;
}

void Listener::Impl::serve(uint64_t id, Conn &c) {
    size_t used = 0;
    int    bad  = 0;
    for (;;) {
        // One request at a time: while one is in flight the next pipelined
        // request stays in `buf` and is parsed only after the reply lands, so
        // two replies on one socket cannot be written out of request order.
        if (c.pending > 0)
            return;
        // A fresh request per attempt: parseRequest fills one in place, and a
        // pipelined or retried parse must not inherit the previous fields.
        Request           req;
        const ParseResult pr = parseRequest(c.buf, &req, &used, &bad, kMaxHeader, kMaxBody);
        if (pr == ParseResult::Incomplete) {
            // A body that never completes — a chunk-size line with no CRLF, a
            // trailer section with no blank line — keeps parseRequest Incomplete
            // forever while the read loop appends, and every append refreshes
            // lastActive so the idle reaper never fires. Cap the buffer at the
            // most a whole request can need; past it, answer 413 and close.
            if (c.buf.size() > kMaxRequest) {
                Response r;
                r.status = 413;
                r.body   = R"({"error":"request too large"})";
                r.close  = true;
                c.buf.clear();
                c.closing = true;
                reply(id, r);
                return;
            }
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
        const bool clientClose = iequals(req.header("connection"), "close");
        // The handler must run on the loop thread; its reply may come later and
        // is written from the listener thread. Capture the shared Impl so both
        // survive a Listener destroyed while this is still queued.
        auto       self        = shared_from_this();
        ++c.pending; // keeps the idle reaper off until the reply is queued
        // `req` is fresh each iteration, so it moves to the loop rather than copy.
        app.post([self, req = std::move(req), id, clientClose] {
            self->handler(req, [self, id, clientClose](Response r) {
                if (clientClose)
                    r.close = true;
                self->reply(id, r);
            });
        });
        c.buf.erase(0, used);
        if (c.buf.empty() && c.buf.capacity() > 64 * 1024)
            std::string().swap(c.buf); // a big body's buffer would stay pinned while idle
        if (clientClose) {
            // The client asked for one request only: ignore anything pipelined
            // behind it and close once this reply is flushed.
            c.closing = true;
            return;
        }
    }
}

void Listener::Impl::loop() {
    Poller    poller(wakeRecv);
    // Set when accept() failed for a resource reason; the wait then runs on a
    // short timer so the loop retries accept instead of spinning.
    bool      acceptBackoff = false;
    const int idleMs        = idleTimeoutMs();
    while (!stopping) {
        // Drop connections idle past the timeout. Output still to write does
        // not exempt one: lastActive advances on every write, so a peer that
        // stopped reading is idle too and must not pin its slot and buffer.
        const int64_t now    = base::monotonicMs();
        int           waitMs = -1;
        for (auto it = conns.begin(); it != conns.end();) {
            Conn &c = it->second;
            if (c.pending == 0 && now - c.lastActive >= idleMs) {
                closeAccepted(c.fd);
                it = conns.erase(it);
                continue;
            }
            ++it;
        }
        // Wake at the nearest idle deadline so the reaper runs on time; a
        // connection with a request in flight is event-driven, not on a timer.
        for (const auto &[id, c] : conns) {
            if (c.pending > 0)
                continue;
            const int left = int(idleMs - (now - c.lastActive));
            waitMs         = waitMs < 0 ? left : std::min(waitMs, left);
        }
        if (acceptBackoff)
            waitMs = waitMs < 0 ? kAcceptBackoffMs : std::min(waitMs, kAcceptBackoffMs);

        poller.clear();
        // Backing off: the listener stays readable while accept() fails, so
        // leave it out for this one wait or the timeout would never be reached.
        poller.add(listen, !acceptBackoff, false);
        acceptBackoff = false;
        poller.add(wakeRecv, true, false);
        for (auto &[id, c] : conns) {
            // A connection waiting on an async reply after its last request
            // takes no reads and has nothing to write: keep it out of the wait
            // so a hang-up on it cannot spin the loop before the reply comes.
            // A half-closed one still reads, to see the peer's close.
            if (c.closing && !c.halfClosed && c.outOff >= c.out.size())
                continue;
            // Wait for writability only when a response is still partly
            // unwritten, so a large body (an attachment's base64, a big CSV)
            // is flushed as the socket drains instead of being dropped. A
            // connection closing after its flush takes no more reads.
            poller.add(c.fd, !c.closing || c.halfClosed, c.outOff < c.out.size());
        }
        // No timeout while healthy: every reason to act is a socket event or a
        // wake byte (reply() and stop() both write the wake channel). With an
        // idle connection or an accept backoff, waitMs bounds the sleep.
        if (!poller.wait(waitMs))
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
            // Flush below, so a partial write is kept; an empty `out` has outOff 0.
            if (it->second.out.empty())
                it->second.out = std::move(q.bytes);
            else
                it->second.out += q.bytes;
            it->second.lastActive = base::monotonicMs(); // the reply counts as traffic
            if (it->second.pending > 0)
                --it->second.pending;
            if (q.close)
                it->second.closing = it->second.closeAfterFlush = true;
        }
        // Flush every connection that has output queued. A partial write stays
        // in `out` and a writable wait (above) wakes us when the socket drains.
        for (auto it = conns.begin(); it != conns.end();) {
            Conn &c = it->second;
            if (!flushConn(c)) {
                closeAccepted(c.fd);
                it = conns.erase(it);
                continue;
            }
            // A response that ends the conversation (Connection: close, an
            // error) closes the socket once all of its bytes are out. On
            // Windows, half-close first and let the peer's own close (or the
            // idle reaper) trigger the reset: resetting right after the flush
            // can discard a reply the peer has not read yet.
            if (c.out.empty() && c.closeAfterFlush) {
#ifdef _WIN32
                if (!c.halfClosed) {
                    halfCloseSend(c.fd);
                    c.halfClosed = true;
                    c.lastActive = base::monotonicMs();
                }
                // else: wait for the peer's FIN (or the reaper) to reset.
#else
                closeAccepted(c.fd);
                it = conns.erase(it);
                continue;
#endif
            }
            ++it;
        }

        // Resume held-back pipelined requests: a reply just flushed may have
        // cleared `pending`, and the request queued behind it is parsed now, in
        // request order. A connection with no buffered input is skipped.
        for (auto it = conns.begin(); it != conns.end(); ++it) {
            Conn &c = it->second;
            if (!c.closing && c.pending == 0 && !c.buf.empty())
                serve(it->first, c);
        }

        if (poller.readable(listen)) {
            for (;;) {
                const NativeSocket c = ::accept(listen, nullptr, nullptr);
                if (!validSocket(c)) {
                    // A resource failure leaves the pending connection in the
                    // backlog, so the listener stays readable: back off rather
                    // than re-poll it immediately and spin.
                    acceptBackoff = acceptOverloaded();
                    break;
                }
                acceptBackoff = false;
                if (!setNonBlockingCloexec(c)) {
                    closeAccepted(c);
                    continue;
                }
                // The cap counts real connections, not 503 rejections, which
                // are transient (half-closed, then reset once the peer reads).
                size_t active = 0;
                for (const auto &[id, other] : conns)
                    if (!other.rejected)
                        ++active;
                if (active >= 16) {
                    static constexpr char kBusy[] =
                        "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n"
                        "Connection: close\r\n\r\n";
                    [[maybe_unused]] const int n = writeSocket(c, kBusy, int(sizeof kBusy) - 1);
#ifdef _WIN32
                    // Half-close now and keep it until the peer closes: the
                    // poller reads it to see that FIN. Waiting for the next
                    // loop pass would leave it out of the wait until some other
                    // event, and resetting right after the write could discard
                    // the 503. The ceiling bounds a flood and keeps select()
                    // under FD_SETSIZE (64).
                    if (conns.size() < 64) {
                        halfCloseSend(c);
                        Conn busy;
                        busy.fd         = c;
                        busy.rejected   = true;
                        busy.closing    = true; // no request is served on it
                        busy.halfClosed = true;
                        busy.lastActive = base::monotonicMs();
                        conns.emplace(nextId++, std::move(busy));
                        continue;
                    }
                    // Past the ceiling, close gracefully (FIN after the data)
                    // so the 503 is delivered rather than reset away.
                    closeSocket(c);
#else
                    // A plain close on POSIX: FIN after the data.
                    closeAccepted(c);
#endif
                    continue;
                }
                Conn conn;
                conn.fd         = c;
                conn.lastActive = base::monotonicMs();
                conns.emplace(nextId++, std::move(conn));
            }
        }
        // Reads.
        for (auto it = conns.begin(); it != conns.end();) {
            Conn &c = it->second;
            // A half-closed connection is still read, to see the peer's close.
            if ((c.closing && !c.halfClosed) || !poller.readable(c.fd)) {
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
                closeAccepted(c.fd);
                it = conns.erase(it);
                continue;
            }
            if (c.halfClosed) {
                ++it; // draining to the peer's FIN; drop anything after our FIN
                continue;
            }
            c.buf.append(buf, size_t(n));
            c.lastActive = base::monotonicMs();
            serve(it->first, c);
            ++it;
        }
    }
    for (auto &[_, c] : conns)
        closeAccepted(c.fd);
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
    disableUdpConnReset(wakeRecv);
    disableUdpConnReset(wakeSend);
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
    if (!self->thread.start([self] { self->loop(); })) {
        if (error)
            *error = "thread";
        i.closeWake();
        closeSocket(i.listen);
        i.listen = kNoSocket;
        _port    = 0;
        return false;
    }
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
