// The HTTP/1.1 request parser, response writer and loopback listener
// (app/mcp/http.h).
#include "app/mcp/http.h"
#include "plat/plat.h"
#include "support/test.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

using namespace mcp::http;

namespace {

#ifdef _WIN32
using RawSocket                  = SOCKET;
constexpr RawSocket kNoRawSocket = INVALID_SOCKET;
#else
using RawSocket                  = int;
constexpr RawSocket kNoRawSocket = -1;
#endif

bool validRaw(RawSocket s) {
#ifdef _WIN32
    return s != INVALID_SOCKET;
#else
    return s >= 0;
#endif
}

void closeRaw(RawSocket s) {
#ifdef _WIN32
    ::closesocket(s);
#else
    ::close(s);
#endif
}

// Winsock needs a process-wide start before any test socket is opened.
void startRawSockets() {
#ifdef _WIN32
    static const bool ok = [] {
        WSADATA wsa{};
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    (void)ok;
#else
    // A test that keeps sending while the server has already closed (the
    // oversize-body test) would otherwise take SIGPIPE and die instead of
    // reading the response it was sent.
    static const bool ignored = [] {
        std::signal(SIGPIPE, SIG_IGN);
        return true;
    }();
    (void)ignored;
#endif
}

// A connected loopback TCP socket with a 10 s receive timeout (so a test that
// waits for a close the server never sends fails instead of hanging forever).
RawSocket connectLoopback(int port) {
    startRawSockets();
#ifdef _WIN32
    RawSocket s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
    RawSocket s = ::socket(AF_INET, SOCK_STREAM, 0);
#endif
    if (!validRaw(s))
        return kNoRawSocket;
#ifdef _WIN32
    DWORD timeout = 10000;
    ::setsockopt(
        s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout), sizeof timeout
    );
#else
    timeval timeout{10, 0};
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
#endif
    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = htons(uint16_t(port));
    if (::connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0) {
        closeRaw(s);
        return kNoRawSocket;
    }
    return s;
}

void sendBytes(RawSocket s, std::string_view bytes) {
    size_t off = 0;
    while (off < bytes.size()) {
        const int n = int(::send(s, bytes.data() + off, int(bytes.size() - off), 0));
        if (n <= 0)
            return;
        off += size_t(n);
    }
}

// Reads until the peer closes (closed, when given, says so) or the timeout
// expires.
std::string recvAll(RawSocket s, bool *closed = nullptr) {
    std::string raw;
    for (;;) {
        char      buf[64 * 1024];
        const int n = int(::recv(s, buf, int(sizeof buf), 0));
        if (n == 0) {
            if (closed)
                *closed = true;
            break;
        }
        if (n < 0)
            break; // timeout: the server did not close
        raw.append(buf, size_t(n));
    }
    return raw;
}

// Reads until `marker` appears (the rest of the stream is left unread).
std::string recvUntil(RawSocket s, std::string_view marker) {
    std::string raw;
    while (raw.find(marker) == std::string::npos) {
        char      buf[4096];
        const int n = int(::recv(s, buf, int(sizeof buf), 0));
        if (n <= 0)
            break;
        raw.append(buf, size_t(n));
    }
    return raw;
}

// Runs `run` on a worker thread while the main thread pumps the loop, so a
// listener can answer. Raw sockets rather than net::Client: on Windows that is
// WinHTTP, whose process-wide proxy settings may not bypass loopback, and these
// tests are about the listener, not the app's client stack.
template <typename Fn>
void runClient(plat::App &app, Fn run) {
    std::atomic<bool> done = false;
    std::thread       worker([&] {
        run();
        done = true;
    });
    for (int i = 0; i < 2000 && !done; ++i)
        app.pump(10);
    worker.join();
}

// A plain GET with Connection: close; returns the body.
std::string getLoopback(plat::App &app, int port, const std::string &path) {
    std::string raw;
    runClient(app, [&] {
        const RawSocket s = connectLoopback(port);
        if (!validRaw(s))
            return;
        std::string request = "GET ";
        request += path;
        request += " HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
        sendBytes(s, request);
        raw = recvAll(s);
        closeRaw(s);
    });
    const size_t head = raw.find("\r\n\r\n");
    return head == std::string::npos ? raw : raw.substr(head + 4);
}

size_t countOf(const std::string &haystack, std::string_view needle) {
    size_t n = 0;
    for (size_t at = haystack.find(needle); at != std::string::npos;
         at        = haystack.find(needle, at + needle.size()))
        ++n;
    return n;
}

} // namespace

TEST("mcp_http: parses a simple request") {
    const std::string raw = "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 2\r\n\r\nhi";
    Request           req;
    size_t            used = 0;
    int               bad  = 0;
    REQUIRE(parseRequest(raw, &req, &used, &bad) == ParseResult::Complete);
    CHECK_STR(req.method, "POST");
    CHECK_STR(req.path, "/mcp");
    CHECK_STR(req.body, "hi");
    CHECK(used == raw.size());
    CHECK_STR(req.header("host"), "127.0.0.1"); // case-insensitive
}

TEST("mcp_http: splits path and query") {
    Request req;
    size_t  used = 0;
    int     bad  = 0;
    REQUIRE(
        parseRequest("GET /health?x=1 HTTP/1.1\r\n\r\n", &req, &used, &bad) == ParseResult::Complete
    );
    CHECK_STR(req.path, "/health");
    CHECK_STR(req.query, "x=1");
}

TEST("mcp_http: an incomplete request asks for more") {
    Request req;
    size_t  used = 0;
    int     bad  = 0;
    CHECK(
        parseRequest("POST /mcp HTTP/1.1\r\nContent-Length: 5\r\n\r\nab", &req, &used, &bad) ==
        ParseResult::Incomplete
    );
}

TEST("mcp_http: a malformed request line is bad") {
    Request req;
    size_t  used = 0;
    int     bad  = 0;
    CHECK(parseRequest("NONSENSE\r\n\r\n", &req, &used, &bad) == ParseResult::Bad);
    CHECK(bad == 400);
}

TEST("mcp_http: serialises a response with a body") {
    Response r;
    r.status              = 200;
    r.body                = R"({"ok":true})";
    const std::string out = serialize(r);
    CHECK(out.find("HTTP/1.1 200 OK\r\n") == 0);
    CHECK(out.find("Content-Type: application/json\r\n") != std::string::npos);
    CHECK(out.find("Content-Length: 11\r\n") != std::string::npos);
    // The body is appended verbatim: the output ends with exactly the body.
    CHECK(
        out.size() >= r.body.size() &&
        out.compare(out.size() - r.body.size(), r.body.size(), r.body) == 0
    );
}

TEST("mcp_http: listener answers a request on the loop") {
    std::unique_ptr<plat::App> app = plat::App::create(nullptr);
    REQUIRE(app != nullptr);
    bool        saw = false;
    Listener    listener(*app, [&](const Request &req, Reply reply) {
        // The listener already posts this to the loop.
        saw = true;
        Response r;
        r.body = req.path == "/health" ? R"({"status":"ok"})" : R"({"nope":true})";
        reply(r);
    });
    std::string err;
    REQUIRE(listener.start(0, &err)); // 0 = ephemeral port
    REQUIRE(listener.port() > 0);

    // Drive a request from a worker so the loop can pump it.
    const std::string response = getLoopback(*app, listener.port(), "/health");
    CHECK(saw);
    CHECK(response.find("\"status\":\"ok\"") != std::string::npos);
    listener.stop();
}

TEST("mcp_http: listener writes a response larger than the socket buffer") {
    std::unique_ptr<plat::App> app = plat::App::create(nullptr);
    REQUIRE(app != nullptr);
    // 8 MB is far past a default send buffer (a few hundred KB here), so a
    // single write() cannot take it all: the rest must be buffered and flushed
    // as the socket drains, or Content-Length would promise bytes never sent.
    const size_t      big = 8 * 1024 * 1024;
    const std::string body(big, 'x');
    Listener          listener(*app, [&](const Request &, Reply reply) {
        Response r;
        r.body = body;
        reply(std::move(r));
    });
    std::string       err;
    REQUIRE(listener.start(0, &err)); // 0 = ephemeral port
    REQUIRE(listener.port() > 0);

    const std::string response = getLoopback(*app, listener.port(), "/mcp");
    CHECK(response.size() == big);
    CHECK(response == body);
    listener.stop();
}

TEST("mcp_http: a stalled reader is reaped instead of pinning its slot") {
    base::test::setEnv("MSGA_MCP_IDLE_TIMEOUT_MS", "200"); // don't wait five minutes
    std::unique_ptr<plat::App> app = plat::App::create(nullptr);
    REQUIRE(app != nullptr);
    // Far past any socket buffer, so the server cannot hand it all to the
    // kernel at once and has to wait for the peer to drain it.
    const std::string body(8 * 1024 * 1024, 'x');
    Listener          listener(*app, [&](const Request &, Reply reply) {
        Response r;
        r.body = body;
        reply(std::move(r));
    });
    std::string       err;
    REQUIRE(listener.start(0, &err));
    REQUIRE(listener.port() > 0);

    std::string raw;
    runClient(*app, [&] {
        const RawSocket s = connectLoopback(listener.port());
        if (!validRaw(s))
            return;
        sendBytes(s, "GET /big HTTP/1.1\r\nHost: h\r\n\r\n");
        // Never read while the server fills its send buffer: lastActive then
        // stops advancing and the idle reaper must close the connection.
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        raw = recvAll(s);
        closeRaw(s);
    });
    listener.stop();
    base::test::unsetEnv("MSGA_MCP_IDLE_TIMEOUT_MS");
    CHECK(raw.size() < body.size()); // the whole body never made it
}

TEST("mcp_http: a reused request does not keep the old fields") {
    Request req;
    size_t  used = 0;
    int     bad  = 0;
    REQUIRE(
        parseRequest(
            "POST /one?a=1 HTTP/1.1\r\nX-Mark: first\r\nContent-Length: 1\r\n\r\nx",
            &req,
            &used,
            &bad
        ) == ParseResult::Complete
    );
    CHECK_STR(req.path, "/one");
    CHECK_STR(req.query, "a=1");
    CHECK_STR(req.body, "x");
    CHECK_STR(req.header("x-mark"), "first");
    CHECK(req.headers.size() == 2);

    // The same struct, a request with no query, body or X-Mark header.
    REQUIRE(
        parseRequest("GET /two HTTP/1.1\r\nHost: h\r\n\r\n", &req, &used, &bad) ==
        ParseResult::Complete
    );
    CHECK_STR(req.method, "GET");
    CHECK_STR(req.path, "/two");
    CHECK_STR(req.query, "");            // the first request's query is gone
    CHECK_STR(req.body, "");             // and its body
    CHECK_STR(req.header("x-mark"), ""); // and its headers
    CHECK_STR(req.header("host"), "h");
    CHECK(req.headers.size() == 1);
}

TEST("mcp_http: decodes a chunked body") {
    // A chunk extension and an uppercase chunk size, which RFC 9112 allows.
    const std::string raw = "POST /mcp HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n"
                            "5;ext=1\r\nhello\r\nA\r\n0123456789\r\n1\r\n!\r\n0\r\n\r\n";
    Request           req;
    size_t            used = 0;
    int               bad  = 0;
    REQUIRE(parseRequest(raw, &req, &used, &bad) == ParseResult::Complete);
    CHECK_STR(req.body, "hello0123456789!");
    CHECK(used == raw.size());
}

TEST("mcp_http: a chunked body ends after its trailer section") {
    const std::string raw = "POST /mcp HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
                            "3\r\nabc\r\n0\r\nX-Sum: 1\r\n\r\n";
    Request           req;
    size_t            used = 0;
    int               bad  = 0;
    REQUIRE(parseRequest(raw, &req, &used, &bad) == ParseResult::Complete);
    CHECK_STR(req.body, "abc");
    CHECK(used == raw.size());
}

TEST("mcp_http: an incomplete chunked body asks for more") {
    Request           req;
    size_t            used = 0;
    int               bad  = 0;
    const std::string head = "POST /mcp HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n";
    // No chunk yet.
    CHECK(parseRequest(head, &req, &used, &bad) == ParseResult::Incomplete);
    // Part of a chunk's data.
    CHECK(parseRequest(head + "5\r\nhel", &req, &used, &bad) == ParseResult::Incomplete);
    // The terminating chunk without the final CRLF of the trailer section.
    CHECK(parseRequest(head + "5\r\nhello\r\n0\r\n", &req, &used, &bad) == ParseResult::Incomplete);
    // A malformed chunk size is bad, and malformed framing is a 400.
    CHECK(parseRequest(head + "zz\r\n", &req, &used, &bad) == ParseResult::Bad);
    CHECK(bad == 400);
    CHECK(parseRequest(head + "2\r\nabX\r\n0\r\n\r\n", &req, &used, &bad) == ParseResult::Bad);
    CHECK(bad == 400);
}

TEST("mcp_http: a chunked body over maxBody is a 413") {
    const std::string raw =
        "POST /mcp HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n6\r\nabcdef\r\n0\r\n\r\n";
    Request req;
    size_t  used = 0;
    int     bad  = 0;
    REQUIRE(parseRequest(raw, &req, &used, &bad, 64 * 1024, 4) == ParseResult::Bad);
    CHECK(bad == 413);
}

TEST("mcp_http: a body that never completes is capped and answered 413") {
    std::unique_ptr<plat::App> app = plat::App::create(nullptr);
    REQUIRE(app != nullptr);
    bool        handled = false;
    Listener    listener(*app, [&](const Request &, Reply reply) {
        handled = true;
        reply(Response{});
    });
    std::string err;
    REQUIRE(listener.start(0, &err));
    REQUIRE(listener.port() > 0);

    std::string raw;
    bool        closed = false;
    runClient(*app, [&] {
        const RawSocket s = connectLoopback(listener.port());
        if (!validRaw(s))
            return;
        // A chunked request whose chunk-size line never ends (no CRLF), one
        // byte past the request cap (header + body + framing). parseRequest
        // stays Incomplete forever, so the read loop must bound the buffer and
        // answer 413 rather than grow it until the connection is reaped (which
        // never happens, since every append refreshes lastActive). Sending
        // exactly one byte past the cap leaves nothing unread, so the close
        // after the 413 is a clean FIN rather than a reset that could discard
        // the reply before the client reads it.
        constexpr size_t  kCap    = 64 * 1024 + 1024 * 1024 + 4096;
        const std::string head    = "POST /mcp HTTP/1.1\r\nHost: h\r\n"
                                    "Transfer-Encoding: chunked\r\n\r\n";
        std::string       request = head;
        request.append(kCap + 1 - head.size(), 'A');
        sendBytes(s, request);
        raw = recvAll(s, &closed);
        closeRaw(s);
    });
    CHECK(!handled); // the malformed body was never handed to the server
    CHECK(raw.find("HTTP/1.1 413") != std::string::npos);
    CHECK(raw.find("\"request too large\"") != std::string::npos);
    CHECK(closed); // the 413 ended the connection instead of hanging
    listener.stop();
}

TEST("mcp_http: an unsupported transfer-encoding is a 501") {
    const std::string raw =
        "POST /mcp HTTP/1.1\r\nTransfer-Encoding: gzip\r\nContent-Length: 0\r\n\r\n";
    Request req;
    size_t  used = 0;
    int     bad  = 0;
    REQUIRE(parseRequest(raw, &req, &used, &bad) == ParseResult::Bad);
    CHECK(bad == 501);
}

TEST("mcp_http: serialises 202 Accepted") {
    Response r;
    r.status              = 202;
    r.body                = "queued";
    const std::string out = serialize(r);
    CHECK(out.find("HTTP/1.1 202 Accepted\r\n") == 0);
    CHECK(out.find("Content-Length: 6\r\n") != std::string::npos);
}

TEST("mcp_http: listener answers pipelined requests from one write") {
    std::unique_ptr<plat::App> app = plat::App::create(nullptr);
    REQUIRE(app != nullptr);
    Listener    listener(*app, [](const Request &req, Reply reply) {
        Response r;
        r.contentType = "text/plain";
        r.body        = req.path + "|" + req.query + "|" + req.header("x-mark");
        reply(std::move(r));
    });
    std::string err;
    REQUIRE(listener.start(0, &err));
    REQUIRE(listener.port() > 0);

    std::string raw;
    runClient(*app, [&] {
        const RawSocket s = connectLoopback(listener.port());
        if (!validRaw(s))
            return;
        // Both requests in a single write, the second ending the connection.
        sendBytes(
            s,
            "GET /first?x=1 HTTP/1.1\r\nHost: h\r\nX-Mark: one\r\n\r\n"
            "GET /second HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n"
        );
        raw = recvAll(s);
        closeRaw(s);
    });
    CHECK(countOf(raw, "HTTP/1.1 200 OK") == 2);
    const size_t first  = raw.find("/first|x=1|one");
    const size_t second = raw.find("/second||");
    CHECK(first != std::string::npos);
    CHECK(second != std::string::npos);
    // The second request kept neither the first's query nor its header.
    CHECK(first < second);
}

TEST("mcp_http: a slow first reply does not let the second overtake it") {
    std::unique_ptr<plat::App> app = plat::App::create(nullptr);
    REQUIRE(app != nullptr);
    std::mutex  mu;
    Reply       held; // the first request's reply, deferred by the handler
    bool        heldReady = false;
    Listener    listener(*app, [&](const Request &req, Reply reply) {
        if (req.path == "/first") {
            std::lock_guard<std::mutex> l(mu);
            held      = std::move(reply);
            heldReady = true;
            return; // answered only when the test releases `held`
        }
        Response r;
        r.contentType = "text/plain";
        r.body        = req.path;
        reply(std::move(r));
    });
    std::string err;
    REQUIRE(listener.start(0, &err));
    REQUIRE(listener.port() > 0);

    std::string raw;
    runClient(*app, [&] {
        const RawSocket s = connectLoopback(listener.port());
        if (!validRaw(s))
            return;
        // Both requests pipelined; the second ends the connection.
        sendBytes(
            s,
            "GET /first HTTP/1.1\r\nHost: h\r\n\r\n"
            "GET /second HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n"
        );
        // Wait for the first handler, then release its reply. Until then the
        // listener must not have parsed the second request, so its reply cannot
        // be written first.
        Reply first;
        for (int i = 0; i < 500 && !first; ++i) {
            {
                std::lock_guard<std::mutex> l(mu);
                if (heldReady)
                    first = held;
            }
            if (!first)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (first) {
            Response r;
            r.contentType = "text/plain";
            r.body        = "/first";
            first(std::move(r));
        }
        raw = recvAll(s);
        closeRaw(s);
    });
    CHECK(countOf(raw, "HTTP/1.1 200 OK") == 2);
    const size_t first  = raw.find("/first");
    const size_t second = raw.find("/second");
    CHECK(first != std::string::npos);
    CHECK(second != std::string::npos);
    CHECK(first < second); // the deferred first reply still came out first
    listener.stop();
}

TEST("mcp_http: Connection: close closes the socket after the response") {
    std::unique_ptr<plat::App> app = plat::App::create(nullptr);
    REQUIRE(app != nullptr);
    Listener    listener(*app, [](const Request &, Reply reply) {
        Response r;
        r.body = "bye";
        reply(std::move(r));
    });
    std::string err;
    REQUIRE(listener.start(0, &err));
    REQUIRE(listener.port() > 0);

    std::string raw;
    bool        closed = false;
    runClient(*app, [&] {
        const RawSocket s = connectLoopback(listener.port());
        if (!validRaw(s))
            return;
        sendBytes(s, "GET /bye HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n");
        raw = recvAll(s, &closed);
        closeRaw(s);
    });
    CHECK(raw.find("HTTP/1.1 200 OK") != std::string::npos);
    CHECK(raw.find("Connection: close\r\n") != std::string::npos);
    CHECK(raw.size() >= 3 && raw.compare(raw.size() - 3, 3, "bye") == 0);
    CHECK(closed); // the server closed after flushing, not just went quiet
}

TEST("mcp_http: an idle connection is closed after the timeout") {
    base::test::setEnv("MSGA_MCP_IDLE_TIMEOUT_MS", "150"); // don't wait five minutes
    std::unique_ptr<plat::App> app = plat::App::create(nullptr);
    REQUIRE(app != nullptr);
    Listener    listener(*app, [](const Request &, Reply reply) { reply(Response{}); });
    std::string err;
    REQUIRE(listener.start(0, &err));
    REQUIRE(listener.port() > 0);

    const RawSocket s = connectLoopback(listener.port());
    REQUIRE(validRaw(s));
    // Send nothing: the listener reaps the idle connection on its own.
    bool        closed = false;
    std::string raw    = recvAll(s, &closed);
    closeRaw(s);
    listener.stop();
    base::test::unsetEnv("MSGA_MCP_IDLE_TIMEOUT_MS");
    CHECK(closed);
    CHECK(raw.empty());
}

TEST("mcp_http: a connection past the cap gets a 503 and is closed at once") {
    std::unique_ptr<plat::App> app = plat::App::create(nullptr);
    REQUIRE(app != nullptr);
    Listener    listener(*app, [](const Request &, Reply reply) { reply(Response{}); });
    std::string err;
    REQUIRE(listener.start(0, &err));

    std::vector<RawSocket> held;
    for (int i = 0; i < 16; ++i) {
        held.push_back(connectLoopback(listener.port()));
        REQUIRE(validRaw(held.back()));
    }
    const RawSocket s = connectLoopback(listener.port());
    REQUIRE(validRaw(s));
    bool              closed = false;
    const std::string raw    = recvAll(s, &closed);
    closeRaw(s);
    for (RawSocket h : held)
        closeRaw(h);
    listener.stop();
    CHECK(raw.find("503") != std::string::npos);
    CHECK(closed); // not left open until some other event wakes the listener
}

TEST("mcp_http: a malformed request answers once and closes") {
    std::unique_ptr<plat::App> app = plat::App::create(nullptr);
    REQUIRE(app != nullptr);
    bool        handled = false;
    Listener    listener(*app, [&](const Request &, Reply reply) {
        handled = true;
        reply(Response{});
    });
    std::string err;
    REQUIRE(listener.start(0, &err));
    REQUIRE(listener.port() > 0);

    std::string raw;
    bool        closed = false;
    runClient(*app, [&] {
        const RawSocket s = connectLoopback(listener.port());
        if (!validRaw(s))
            return;
        // Garbage, then a well-formed request behind it: nothing after the
        // malformed bytes can be framed, so only the 400 is answered.
        sendBytes(s, "NONSENSE\r\n\r\nGET /health HTTP/1.1\r\nHost: h\r\n\r\n");
        raw = recvAll(s, &closed);
        closeRaw(s);
    });
    CHECK(raw.find("HTTP/1.1 400 Bad Request") != std::string::npos);
    CHECK(countOf(raw, "HTTP/1.1 ") == 1);
    CHECK(raw.find("\"bad request\"") != std::string::npos);
    CHECK(!handled); // the request behind the garbage was never served
    CHECK(closed);
}

TEST("mcp_http: Expect 100-continue is answered before the body") {
    std::unique_ptr<plat::App> app = plat::App::create(nullptr);
    REQUIRE(app != nullptr);
    std::atomic<bool> handled = false;
    Listener          listener(*app, [&](const Request &req, Reply reply) {
        handled = true;
        Response r;
        r.contentType = "text/plain";
        r.body        = req.body;
        reply(std::move(r));
    });
    std::string       err;
    REQUIRE(listener.start(0, &err));
    REQUIRE(listener.port() > 0);

    std::string interim;
    std::string raw;
    bool        handledBeforeBody = true;
    runClient(*app, [&] {
        const RawSocket s = connectLoopback(listener.port());
        if (!validRaw(s))
            return;
        sendBytes(
            s,
            "POST /mcp HTTP/1.1\r\nHost: h\r\nContent-Length: 5\r\n"
            "Connection: close\r\nExpect: 100-Continue\r\n\r\n"
        );
        interim           = recvUntil(s, "\r\n\r\n");
        // The interim response arrives while the body is still unsent, so the
        // handler has not run yet.
        handledBeforeBody = handled;
        sendBytes(s, "hello");
        raw = interim + recvAll(s);
        closeRaw(s);
    });
    CHECK_STR(interim, "HTTP/1.1 100 Continue\r\n\r\n");
    CHECK(!handledBeforeBody); // the body, not the headers, completed the request
    CHECK(handled);
    CHECK(raw.find("HTTP/1.1 200 OK") != std::string::npos);
    CHECK(raw.size() >= 5 && raw.compare(raw.size() - 5, 5, "hello") == 0);
    listener.stop();
}
