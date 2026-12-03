// The HTTP/1.1 request parser, response writer and loopback listener
// (app/mcp/http.h).
#include "app/mcp/http.h"
#include "plat/plat.h"
#include "support/test.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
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

// A plain HTTP GET on a worker thread, so the test can pump the plat loop
// while the listener answers. Raw sockets rather than net::Client: on Windows
// that is WinHTTP, whose process-wide proxy settings may not bypass loopback,
// and this test is about the listener, not the app's client stack.
std::string getLoopback(plat::App &app, int port, const std::string &path) {
#ifdef _WIN32
    static const bool winsock = [] {
        WSADATA wsa{};
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    (void)winsock;
#endif
    std::string       body;
    std::atomic<bool> done = false;
    std::thread       worker([&] {
        std::string request = "GET ";
        request += path;
        request += " HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
#ifdef _WIN32
        SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) {
            done = true;
            return;
        }
        DWORD timeout = 10000;
        ::setsockopt(
            s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout), sizeof timeout
        );
#else
        int s = ::socket(AF_INET, SOCK_STREAM, 0);
        if (s < 0) {
            done = true;
            return;
        }
        timeval timeout{10, 0};
        ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
#endif
        sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port        = htons(uint16_t(port));
        if (::connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof addr) == 0) {
            [[maybe_unused]] const auto sent = ::send(s, request.data(), int(request.size()), 0);
            std::string                 raw;
            size_t                      need = std::string::npos;
            while (raw.size() < need) {
                char      buf[64 * 1024];
                const int n = ::recv(s, buf, int(sizeof buf), 0);
                if (n <= 0)
                    break;
                raw.append(buf, size_t(n));
                if (need != std::string::npos)
                    continue;
                const size_t head = raw.find("\r\n\r\n");
                if (head == std::string::npos)
                    continue;
                need               = head + 4;
                const size_t lenAt = raw.find("Content-Length: ");
                if (lenAt != std::string::npos && lenAt < head) {
                    size_t i = lenAt + 16;
                    size_t n = 0;
                    while (i < head && raw[i] >= '0' && raw[i] <= '9')
                        n = n * 10 + size_t(raw[i++] - '0');
                    need += n;
                }
            }
            const size_t head = raw.find("\r\n\r\n");
            body              = head == std::string::npos ? raw : raw.substr(head + 4);
        }
#ifdef _WIN32
        ::closesocket(s);
#else
        ::close(s);
#endif
        done = true;
    });
    for (int i = 0; i < 2000 && !done; ++i)
        app.pump(10);
    worker.join();
    return body;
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
