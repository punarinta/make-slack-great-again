// A minimal HTTP/1.1 server for the MCP endpoint: request parsing and response
// writing, no dependencies. The listener (Listener, http.cpp) runs on its own
// thread; the parser and writer are pure and unit-tested.
#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace plat {
class App;
}

namespace mcp::http {

struct Request {
    std::string                                      method, target, path, query, body;
    std::vector<std::pair<std::string, std::string>> headers;

    // Case-insensitive lookup; "" when absent.
    std::string header(std::string_view name) const;
};

enum class ParseResult { Incomplete, Complete, Bad };

// Parses the first request in `buf`. Complete: *consumed is its length. Bad:
// *badStatus is the HTTP status to answer (400 malformed, 413 body too large,
// 431 header too big, 501 a transfer-encoding this server cannot frame).
// Transfer-Encoding: chunked is decoded; anything else is 501. A reused
// Request is reset, so it never keeps a previous request's fields.
// `maxHeader`/`maxBody` bound a single request.
ParseResult parseRequest(
    std::string_view buf,
    Request         *req,
    size_t          *consumed,
    int             *badStatus,
    size_t           maxHeader = 64 * 1024,
    size_t           maxBody   = 1024 * 1024
);

struct Response {
    int                                              status      = 200;
    std::string                                      contentType = "application/json";
    std::string                                      body;
    std::vector<std::pair<std::string, std::string>> headers;
    bool                                             close = false; // Connection: close
};

const char *statusText(int status);
std::string serialize(const Response &r);

// The reply to one request; `handler` may call it later (an async Slack call),
// and the listener thread writes it.
using Reply   = std::function<void(Response)>;
// Handles one parsed request on the loop thread. The listener posts the call.
using Handler = std::function<void(const Request &, Reply)>;

// A loopback HTTP/1.1 server on a thread of its own. Each parsed request is
// posted to the loop (app.post), so `handler` runs on the loop thread; the
// reply may come later (an async Slack call) and is written by the listener
// thread. POSIX and Winsock.
class Listener {
public:
    Listener(plat::App &app, Handler handler);
    ~Listener();
    Listener(const Listener &)            = delete;
    Listener &operator=(const Listener &) = delete;

    // Binds 127.0.0.1:port (0 = ephemeral) and starts serving. False + *error
    // on failure. Safe to call once.
    bool start(int port, std::string *error);
    void stop();
    int  port() const { return _port; }

private:
    struct Impl;
    // Shared: every posted handler and reply holds a reference, so the Impl
    // outlives a Listener destroyed while work is still queued on the loop.
    std::shared_ptr<Impl> _impl;
    int                   _port = 0;
};

} // namespace mcp::http
