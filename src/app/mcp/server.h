// mcp::Server — the HTTP endpoint and JSON-RPC dispatch over the app's
// workspaces (see docs/MCP.md).
#pragma once

#include "app/mcp/gates.h"
#include "app/mcp/http.h"
#include "app/mcp/workspaces.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace net {
class Client;
}
namespace plat {
class App;
}

namespace mcp {

struct ServerOptions {
    int          port = 8765;
    std::string  token;           // required on /mcp* ("" = no auth: tests only)
    const Gates *gates = nullptr; // null = everything enabled
};

class Server {
public:
    Server(plat::App *app, net::Client *client, Workspaces &workspaces, ServerOptions opts);
    ~Server();
    Server(const Server &)            = delete;
    Server &operator=(const Server &) = delete;

    // Starts listening (127.0.0.1). False + *error on failure.
    bool start(std::string *error);
    void stop();
    int  port() const;

    // The synchronous JSON-RPC core: a POST body in, a JSON-RPC body out.
    // Used by tests; the listener calls it through the loop. Only methods and
    // tools that answer inline (ping, initialize, list_workspaces, the Store
    // reads) complete here — an API-backed tool answers later through the
    // listener and leaves this empty.
    std::string handle(const http::Request &req);

    // As handle(), but bound to one workspace: `bound` is the selector from the
    // /mcp/<workspace> route ("" = the aggregate /mcp endpoint). Resolves the
    // bound workspace once for the call. The HTTP-facing entry (below) routes
    // here after auth.
    http::Response handleWithWorkspace(const http::Request &req, std::string_view bound);

    // The HTTP-facing entry: routes by path, checks the bearer token, then
    // handles. The listener calls this on the loop.
    http::Response handleHttp(const http::Request &req);

    // The asynchronous core the listener uses: the same routing and auth, but
    // an API-backed tool calls `reply` later (when Slack answers). `reply` runs
    // exactly once, on the loop thread.
    void handleHttpAsync(const http::Request &req, http::Reply reply);
    void
    handleWithWorkspaceAsync(const http::Request &req, std::string_view bound, http::Reply reply);

private:
    struct Impl;
    // Shared: a request handler queued on the loop holds a reference, so the
    // Impl outlives a Server destroyed while work is still queued (the same
    // hardening as http::Listener; the destructor stops the listener and
    // clears Impl::self so the queued handler cannot call back into us).
    std::shared_ptr<Impl> _impl;
};

} // namespace mcp
