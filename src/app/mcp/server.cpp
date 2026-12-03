#include "app/mcp/server.h"

#include "app/mcp/jsonrpc.h"
#include "app/mcp/protocol.h"
#include "app/mcp/token.h"
#include "app/mcp/tools.h"
#include "base/json.h"
#include "base/str.h"
#include "plat/plat.h"

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace mcp {

namespace {

// The raw id of a request as JSON (number, string, or null): echoed back.
std::string idJson(const json::Value &id) {
    if (!id.exists())
        return "null";
    return json::write(id);
}

// The slug and kind of a slack://<slug>/<kind> resource URI; false when it is
// not one of the two directory resources (channels or users).
bool parseResourceUri(std::string_view uri, std::string *slug, std::string *kind) {
    constexpr std::string_view kPrefix = "slack://";
    if (!str::startsWith(uri, kPrefix))
        return false;
    const std::string_view rest  = uri.substr(kPrefix.size());
    const size_t           slash = rest.find('/');
    if (slash == std::string_view::npos)
        return false;
    *slug = std::string(rest.substr(0, slash));
    *kind = std::string(rest.substr(slash + 1));
    if (slug->empty())
        return false;
    return *kind == "channels" || *kind == "users";
}

// The workspace segment of a /mcp/<workspace> path, percent-decoded, so a
// display name with a space (or any reserved character) routes:
// /mcp/Acme%20Corp → "Acme Corp". A malformed '%' stays as it is.
std::string percentDecode(std::string_view s) {
    return str::percentDecode(s);
}

// The workspaces a selector could have named, for an unknown-workspace error.
std::string knownWorkspaces(const std::vector<Workspace> &all) {
    std::string out;
    for (const Workspace &w : all) {
        if (!out.empty())
            out += ", ";
        out += w.key;
        if (!w.slug.empty())
            out += str::concat({" (", w.slug, ")"});
    }
    return out.empty() ? "none" : out;
}

// ServerOptions.gates == nullptr means "no gating configured" (tests, and the
// pre-settings default): expose every tool. Built once.
const Gates &allGates() {
    static const Gates g = [] {
        Gates x;
        x.addMessage        = "true";
        x.reaction          = "true";
        x.mark              = "true";
        x.attachment        = "true";
        x.channelMembership = "true";
        x.usergroupsWrite   = "true";
        x.savedWrite        = "true";
        return x;
    }();
    return g;
}

// A tools/call must not pin the loop forever when Slack stops answering
// (30 s). The tool's own `done` and a one-shot timer race;
// whichever fires first answers, and the other is dropped. With no app (tests
// construct Server without one) there is no timer and no bound, as before.
constexpr int kToolTimeoutMs = 30 * 1000;

struct ToolCall {
    plat::App                         *app   = nullptr;
    plat::TimerId                      timer = 0;
    bool                               fired = false;
    http::Reply                        reply;
    std::string                        id;
    // Flipped when the call answers (its own `done` or the timeout), so a
    // multi-step hydration chain (infoNext, hydrateNext, savedHydrateNext)
    // stops touching the Store/Auth/Client instead of finishing work whose
    // answer is already dropped.
    std::shared_ptr<std::atomic<bool>> cancelled = std::make_shared<std::atomic<bool>>(false);

    // Answers with an already-framed JSON-RPC body (a tool result, or a
    // resources/read failure). Idempotent: the loser of the done/timer race is
    // dropped.
    void finishBody(std::string body) {
        if (fired)
            return;
        fired = true;
        cancelled->store(true, std::memory_order_release);
        if (app && timer)
            app->cancelTimer(timer); // a no-op when the timer itself fired
        http::Response r;
        r.body = std::move(body);
        reply(std::move(r));
    }

    void finish(std::string result) { finishBody(jsonrpc::success(id, result)); }
};

} // namespace

struct Server::Impl {
    plat::App                      *app;
    net::Client                    *client;
    Workspaces                     &workspaces;
    ServerOptions                   opts;
    Server                         *self = nullptr;
    std::unique_ptr<http::Listener> listener; // null without an app (tests)

    // The /mcp/<workspace> binding for the request in flight (empty = the
    // aggregate endpoint), resolved once at entry. find() hands back a pointer
    // into the registry's scratch, which the next list()/find() overwrites, so
    // we keep a copy of the workspace. Single-threaded on the loop: one member
    // is enough, and Task 10's tools read it.
    std::string              bound;
    std::optional<Workspace> boundWorkspace;

    // Flipped in ~Server, before the listener stops: an in-flight tool call or
    // hydration chain sees it through Ctx::serverAlive and stops touching the
    // Store/Auth/App/Client that the workspace host may be tearing down.
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);

    Impl(plat::App *a, net::Client *c, Workspaces &w, ServerOptions o)
        : app(a), client(c), workspaces(w), opts(std::move(o)) {}
};

Server::Server(plat::App *app, net::Client *client, Workspaces &w, ServerOptions opts)
    : _impl(std::make_shared<Impl>(app, client, w, std::move(opts))) {
    _impl->self = this;
    if (app)
        _impl->listener = std::make_unique<http::Listener>(
            *app, [impl = _impl](const http::Request &req, http::Reply reply) {
                // The listener posts here, so this already runs on the loop.
                // `impl` keeps the Impl alive; `self` is cleared by the
                // destructor, so a queued call after that is dropped.
                if (impl->self)
                    impl->self->handleHttpAsync(req, std::move(reply));
            }
        );
}

Server::~Server() {
    // Before anything else: in-flight tool work must stop touching the
    // Store/Auth/App/Client, which the host may free as soon as this returns.
    _impl->alive->store(false, std::memory_order_release);
    if (_impl->listener) {
        // Stop the listener now (freeing the port for a restart) rather than
        // when the last shared reference to Impl goes: a queued handler may
        // hold it.
        _impl->listener->stop();
        // Break the ownership cycle Impl → Listener → Listener::Impl → handler
        // → Impl: the listener's handler captures this Server's Impl, and this
        // Impl owns the Listener, so neither is freed without this. A queued
        // post still holds Listener::Impl through shared_from_this, so it stays
        // safe; its `self` is null below and it drops.
        _impl->listener.reset();
    }
    // A handler already queued on the loop must not call back into a Server
    // that is being destroyed.
    _impl->self = nullptr;
}

bool Server::start(std::string *error) {
    if (!_impl->listener)
        return true; // tests construct without an app and call handle() directly
    return _impl->listener->start(_impl->opts.port, error);
}

void Server::stop() {
    if (_impl->listener)
        _impl->listener->stop();
}

int Server::port() const {
    return _impl->listener ? _impl->listener->port() : 0;
}

std::string Server::handle(const http::Request &req) {
    // No path binding: the aggregate endpoint (or a direct test call).
    return handleWithWorkspace(req, "").body;
}

http::Response Server::handleWithWorkspace(const http::Request &req, std::string_view bound) {
    auto out = std::make_shared<http::Response>();
    handleWithWorkspaceAsync(req, bound, [out](http::Response r) { *out = std::move(r); });
    return *out;
}

http::Response Server::handleHttp(const http::Request &req) {
    auto out = std::make_shared<http::Response>();
    handleHttpAsync(req, [out](http::Response r) { *out = std::move(r); });
    return *out;
}

void Server::handleWithWorkspaceAsync(
    const http::Request &req, std::string_view bound, http::Reply reply
) {
    // Resolve the bound workspace once and copy it. find() returns a pointer
    // into the registry's scratch, which the next list()/find() overwrites (the
    // tools/call below does), so the copy is what stays valid.
    _impl->bound = std::string(bound);
    _impl->boundWorkspace.reset();
    if (!_impl->bound.empty())
        if (const Workspace *w = _impl->workspaces.find(_impl->bound))
            _impl->boundWorkspace = *w;

    json::Document doc;
    std::string    err;
    if (!doc.parse(req.body, &err)) {
        http::Response r;
        r.body = jsonrpc::failure("null", jsonrpc::kParseError, "parse error");
        reply(std::move(r));
        return;
    }

    const json::Value root = doc.root();
    // JSON-RPC 2.0: a request is an object with a string method. Anything else
    // (an array, a bare number, a missing method) is an invalid request.
    if (!root.isObject() || !root["method"].isString()) {
        http::Response r;
        r.body = jsonrpc::failure(idJson(root["id"]), jsonrpc::kInvalidRequest, "invalid request");
        reply(std::move(r));
        return;
    }
    // A notification carries no "id" member (notifications/initialized,
    // notifications/cancelled, …): MCP Streamable HTTP answers 202 Accepted
    // with no body. It is not an error and it has no JSON-RPC response.
    if (!root["id"].exists()) {
        http::Response r;
        r.status = 202;
        r.body.clear();
        reply(std::move(r));
        return;
    }

    const std::string id = idJson(root["id"]);
    const std::string method(root["method"].str());

    if (method == "initialize") {
        std::string result = R"({"protocolVersion":")";
        result += kProtocolVersion;
        result += R"(","capabilities":{"tools":{},"resources":{}},"serverInfo":{"name":")";
        result += kServerName;
        result += R"(","version":")";
        result += MSGA_MCP_VERSION; // see Step 5
        result += R"("}})";
        http::Response r;
        r.body = jsonrpc::success(id, result);
        reply(std::move(r));
        return;
    }
    if (method == "ping") {
        http::Response r;
        r.body = jsonrpc::success(id, "{}");
        reply(std::move(r));
        return;
    }

    if (method == "resources/list") {
        // A bound route advertises only its own workspace's directories; the
        // aggregate endpoint advertises every signed-in workspace's.
        std::vector<std::string> slugs;
        if (!_impl->bound.empty()) {
            if (_impl->boundWorkspace && !_impl->boundWorkspace->slug.empty())
                slugs.push_back(_impl->boundWorkspace->slug);
        } else {
            for (const Workspace &w : _impl->workspaces.list())
                if (!w.slug.empty())
                    slugs.push_back(w.slug);
        }
        http::Response r;
        r.body = jsonrpc::success(id, tools::resourcesJson(slugs));
        reply(std::move(r));
        return;
    }
    if (method == "resources/read") {
        const std::string uri(root["params"]["uri"].str());
        std::string       slug, kind;
        const Workspace  *found = nullptr;
        if (parseResourceUri(uri, &slug, &kind)) {
            if (!_impl->bound.empty()) {
                // A client pinned to /mcp/<workspace> reads only that
                // workspace's directories: slack://other/users must never
                // resolve here.
                if (_impl->boundWorkspace && matchWorkspace({*_impl->boundWorkspace}, slug))
                    found = &*_impl->boundWorkspace;
            } else {
                found = _impl->workspaces.find(slug);
            }
        }
        // An unknown URI, a slug that names no signed-in workspace, or a slug
        // outside the bound workspace is a resource-not-found error (-32002),
        // never a tool result.
        if (!found) {
            http::Response r;
            r.body = jsonrpc::failure(
                id, jsonrpc::kResourceNotFound, str::concat({"resource not found: ", uri})
            );
            reply(std::move(r));
            return;
        }

        // The read may hydrate through Slack calls; a one-shot timer bounds it
        // like tools/call, and serverAlive/cancelled stop the chain on teardown
        // or timeout.
        auto call   = std::make_shared<ToolCall>();
        call->app   = _impl->app;
        call->reply = reply;
        call->id    = id;

        tools::Ctx ctx;
        ctx.app         = _impl->app;
        ctx.client      = _impl->client;
        ctx.workspace   = *found; // a copy: `found` is registry scratch
        ctx.gates       = _impl->opts.gates;
        ctx.serverAlive = _impl->alive;
        ctx.cancelled   = call->cancelled;
        if (_impl->app) {
            call->timer = _impl->app->addTimer(kToolTimeoutMs, false, [call] {
                call->finishBody(
                    jsonrpc::failure(
                        call->id,
                        jsonrpc::kInternal,
                        "resource read timed out after 30 seconds; Slack did not answer"
                    )
                );
            });
        }
        tools::resourceRead(ctx, kind, [call, uri](std::string csv, std::string err) {
            if (!err.empty()) {
                call->finishBody(jsonrpc::failure(call->id, jsonrpc::kInternal, err));
                return;
            }
            json::Writer w;
            w.beginObject()
                .key("contents")
                .beginArray()
                .beginObject()
                .key("uri")
                .value(uri)
                .key("mimeType")
                .value("text/csv")
                .key("text")
                .value(csv)
                .endObject()
                .endArray()
                .endObject();
            call->finishBody(jsonrpc::success(call->id, w.take()));
        });
        return;
    }

    if (method == "tools/list") {
        const Gates   &gates = _impl->opts.gates ? *_impl->opts.gates : allGates();
        http::Response r;
        r.body = jsonrpc::success(id, tools::schemaJson(gates));
        reply(std::move(r));
        return;
    }
    if (method == "tools/call") {
        const std::string name(root["params"]["name"].str());
        const json::Value args = root["params"]["arguments"];

        // A bound route whose workspace does not resolve is an error, never a
        // silent fallback to another account — and never a JSON-RPC error: the
        // calling model should see it as a failed tool call.
        if (!_impl->bound.empty() && !_impl->boundWorkspace) {
            http::Response r;
            r.body = jsonrpc::success(
                id,
                tools::errorResult(
                    str::concat(
                        {"unknown workspace: ",
                         _impl->bound,
                         "; known: ",
                         knownWorkspaces(_impl->workspaces.list())}
                    )
                )
            );
            reply(std::move(r));
            return;
        }

        // An unknown tool name is a protocol error, as before (the client named
        // a tool that does not exist); a known but disabled tool is an isError
        // result (it is also absent from tools/list).
        const tools::Row *row = tools::find(name);
        if (!row) {
            http::Response r;
            r.body = jsonrpc::failure(id, jsonrpc::kMethodNotFound, "unknown tool");
            reply(std::move(r));
            return;
        }
        if (_impl->opts.gates && !_impl->opts.gates->toolEnabled(name)) {
            http::Response r;
            r.body = jsonrpc::success(id, tools::errorResult(str::concat({name, " is disabled"})));
            reply(std::move(r));
            return;
        }

        // list_workspaces needs every account, which only the server has — but
        // a pinned /mcp/<workspace> route reports only its own workspace, so it
        // cannot enumerate the others.
        if (name == "list_workspaces") {
            const std::vector<Workspace> all = !_impl->bound.empty()
                                                   ? std::vector<Workspace>{*_impl->boundWorkspace}
                                                   : _impl->workspaces.list();
            http::Response               r;
            r.body = jsonrpc::success(id, tools::successResult(tools::workspacesCsv(all)));
            reply(std::move(r));
            return;
        }

        // Resolve the workspace: the bound route wins, then the `workspace`
        // argument, else the active account. A miss is a tool result naming the
        // known workspaces, never a silent fallback.
        const std::string selector =
            !_impl->bound.empty() ? _impl->bound : std::string(args["workspace"].str());
        const Workspace *found = nullptr;
        if (!_impl->bound.empty()) {
            found = _impl->boundWorkspace ? &*_impl->boundWorkspace : nullptr;
        } else {
            found = _impl->workspaces.find(selector); // "" = the active account
        }
        if (!found) {
            http::Response r;
            r.body = jsonrpc::success(
                id,
                tools::errorResult(
                    str::concat(
                        {"unknown workspace: ",
                         selector.empty() ? "(none signed in)" : selector,
                         "; known: ",
                         knownWorkspaces(_impl->workspaces.list())}
                    )
                )
            );
            reply(std::move(r));
            return;
        }

        // The answer holder exists before dispatch: its cancellation flag is
        // what a multi-step chain reads, and its one-shot reply wins either the
        // tool's `done` or the timeout.
        auto call   = std::make_shared<ToolCall>();
        call->app   = _impl->app;
        call->reply = reply;
        call->id    = id;

        tools::Ctx ctx;
        ctx.app         = _impl->app;
        ctx.client      = _impl->client;
        ctx.workspace   = *found; // a copy: `found` is registry scratch
        // The handler re-checks its gate (defense in depth); null
        // when no gates are configured, which the handler reads as all-on.
        ctx.gates       = _impl->opts.gates;
        ctx.serverAlive = _impl->alive;
        ctx.cancelled   = call->cancelled;

        // A gated tool that names a channel must pass its group's channel
        // policy, checked against the canonical id (#name/@user resolved).
        // Tools with no channel argument (usergroups_*, saved_*) skip this.
        if (_impl->opts.gates && row->gate[0] != '\0') {
            const std::string channelId = tools::gatedChannelId(ctx.workspace.store, args);
            if (!channelId.empty() && !_impl->opts.gates->channelAllowed(row->gate, channelId)) {
                http::Response r;
                r.body = jsonrpc::success(
                    id,
                    tools::errorResult(
                        str::concat({"channel ", channelId, " is not allowed for ", name})
                    )
                );
                reply(std::move(r));
                return;
            }
        }

        ctx.done = [call](std::string result) { call->finish(std::move(result)); };
        if (_impl->app) {
            call->timer = _impl->app->addTimer(kToolTimeoutMs, false, [call] {
                call->finish(
                    tools::errorResult("tool call timed out after 30 seconds; Slack did not answer")
                );
            });
        }
        tools::call(ctx, name, args);
        return;
    }

    http::Response r;
    r.body = jsonrpc::failure(id, jsonrpc::kMethodNotFound, "method not found");
    reply(std::move(r));
}

void Server::handleHttpAsync(const http::Request &req, http::Reply reply) {
    // /health is a tokenless liveness probe: report the workspace count and
    // stop, before auth and before any JSON-RPC parsing.
    if (req.method == "GET" && req.path == "/health") {
        http::Response r;
        r.body = std::string("{\"status\":\"ok\",\"workspaces\":") +
                 std::to_string(_impl->workspaces.list().size()) + "}";
        reply(std::move(r));
        return;
    }

    // Only the aggregate /mcp and the per-workspace /mcp/<workspace> routes
    // exist; anything else is a 404. A trailing slash names no workspace, so
    // /mcp/ is not silently the aggregate endpoint.
    if (req.path != "/mcp" && req.path.rfind("/mcp/", 0) != 0) {
        http::Response r;
        r.status = 404;
        r.body   = R"({"error":"not found"})";
        reply(std::move(r));
        return;
    }
    if (req.path == "/mcp/") {
        http::Response r;
        r.status = 404;
        r.body   = R"({"error":"not found"})";
        reply(std::move(r));
        return;
    }

    // We offer no server-initiated SSE stream and no sessions, so nothing but
    // POST has a meaning on /mcp*: GET/DELETE/PUT/PATCH/HEAD/OPTIONS are all
    // 405, with the allowed method named.
    if (req.method != "POST") {
        http::Response r;
        r.status = 405;
        r.body   = R"({"error":"method not allowed"})";
        r.headers.push_back({"Allow", "POST"});
        reply(std::move(r));
        return;
    }

    // An empty configured token means "no auth" and is for tests only; a real
    // server always has one, so a missing or wrong token is a 401 with a JSON
    // body (never echo the token back).
    if (!_impl->opts.token.empty()) {
        std::string                auth    = req.header("authorization");
        constexpr std::string_view kPrefix = "Bearer ";
        if (!str::iequals(auth.substr(0, kPrefix.size()), kPrefix) ||
            !token::equal(auth.substr(kPrefix.size()), _impl->opts.token)) {
            http::Response r;
            r.status = 401;
            r.body   = R"({"error":"unauthorized"})";
            reply(std::move(r));
            return;
        }
    }

    // /mcp/<workspace> binds the request to one account; /mcp is aggregate.
    // The workspace segment is percent-decoded, so /mcp/Acme%20Corp reaches the
    // workspace displayed as "Acme Corp".
    std::string bound;
    if (req.path.rfind("/mcp/", 0) == 0)
        bound = percentDecode(std::string_view(req.path).substr(5));
    handleWithWorkspaceAsync(req, bound, std::move(reply));
}

} // namespace mcp
