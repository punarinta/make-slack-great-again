// The HTTP/1.1 request parser and response writer (app/mcp/http.h).
#include "app/mcp/http.h"
#include "net/net.h"
#include "plat/plat.h"
#include "support/test.h"

#include <memory>

using namespace mcp::http;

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
    std::string  response;
    net::Client  client(*app);
    net::Request req;
    req.url = "http://127.0.0.1:" + std::to_string(listener.port()) + "/health";
    client.send(std::move(req), [&](net::Response r) { response = r.body; });
    for (int i = 0; i < 200 && response.empty(); ++i)
        app->pump(10);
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

    std::string  response;
    net::Client  client(*app);
    net::Request req;
    req.url = "http://127.0.0.1:" + std::to_string(listener.port()) + "/mcp";
    client.send(std::move(req), [&](net::Response r) { response = std::move(r.body); });
    for (int i = 0; i < 2000 && response.size() < big; ++i)
        app->pump(5);
    CHECK(response.size() == big);
    CHECK(response == body);
    listener.stop();
}
