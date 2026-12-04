// JSON-RPC framing and the dispatch core (initialize/ping/unknown).
#include "app/mcp/gates.h"
#include "app/mcp/jsonrpc.h"
#include "app/mcp/server.h"
#include "base/json.h"
#include "support/test.h"

namespace {
// A stub Workspaces with no accounts.
struct NoWorkspaces : mcp::Workspaces {
    std::vector<mcp::Workspace> list() const override { return {}; }
    const mcp::Workspace       *find(std::string_view) const override { return nullptr; }
};
} // namespace

TEST("mcp_jsonrpc: success and failure envelopes") {
    CHECK_STR(
        mcp::jsonrpc::success("1", R"({"ok":true})"),
        R"({"jsonrpc":"2.0","id":1,"result":{"ok":true}})"
    );
    const std::string e = mcp::jsonrpc::failure("2", mcp::jsonrpc::kMethodNotFound, "nope");
    CHECK(e.find(R"("error":{"code":-32601)") != std::string::npos);
    CHECK(e.find(R"("message":"nope")") != std::string::npos);
}

TEST("mcp_jsonrpc: initialize returns server info") {
    NoWorkspaces       ws;
    mcp::ServerOptions opt;
    mcp::Server        s(nullptr, nullptr, ws, opt);
    mcp::http::Request req;
    req.body              = R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})";
    const std::string out = s.handle(req);
    CHECK(out.find(R"("name":"msga")") != std::string::npos);
    CHECK(out.find(R"("tools":{})") != std::string::npos);
    CHECK(out.find(R"("resources":{})") != std::string::npos);
}

TEST("mcp_jsonrpc: unknown method is -32601") {
    NoWorkspaces       ws;
    mcp::Server        s(nullptr, nullptr, ws, mcp::ServerOptions{});
    mcp::http::Request req;
    req.body = R"({"jsonrpc":"2.0","id":7,"method":"nope"})";
    CHECK(s.handle(req).find("-32601") != std::string::npos);
}

TEST("mcp_jsonrpc: a parse error is -32700 with a null id") {
    NoWorkspaces       ws;
    mcp::Server        s(nullptr, nullptr, ws, mcp::ServerOptions{});
    mcp::http::Request req;
    req.body = "{not json";
    CHECK(s.handle(req).find("-32700") != std::string::npos);
}

TEST("mcp_jsonrpc: ping is an empty result") {
    NoWorkspaces       ws;
    mcp::Server        s(nullptr, nullptr, ws, mcp::ServerOptions{});
    mcp::http::Request req;
    req.body = R"({"jsonrpc":"2.0","id":3,"method":"ping"})";
    CHECK(s.handle(req).find(R"("result":{})") != std::string::npos);
}

// The Settings UI and docs/MCP.md advertise "on"/"off"; treating them as a
// channel name would enable every gated tool ("off") or reject every channel
// ("on"), so the spellings must be case-insensitive on/off.
TEST("mcp_jsonrpc: on/off gate spellings are case-insensitive") {
    for (const char *text : {"on", "ON", "On"}) {
        mcp::Gates g;
        g.addMessage      = text;
        g.attachment      = text;
        g.usergroupsWrite = text;
        g.savedWrite      = text;
        CHECK(g.toolEnabled("conversations_add_message"));
        CHECK(g.toolEnabled("attachment_get_data"));
        CHECK(g.toolEnabled("usergroups_create"));
        CHECK(g.toolEnabled("saved_update"));
        // "on" is on everywhere, not an allowlist of a channel named "on".
        CHECK(g.channelAllowed("add-message", "C123"));
        CHECK(g.channelAllowed("attachment", "C123"));
        CHECK(g.channelAllowed("usergroups-write", "C123"));
        CHECK(g.channelAllowed("saved-write", "C123"));
    }
    for (const char *text : {"off", "OFF", "Off"}) {
        mcp::Gates g;
        g.addMessage      = text;
        g.attachment      = text;
        g.usergroupsWrite = text;
        g.savedWrite      = text;
        CHECK_FALSE(g.toolEnabled("conversations_add_message"));
        CHECK_FALSE(g.toolEnabled("attachment_get_data"));
        CHECK_FALSE(g.toolEnabled("usergroups_create"));
        CHECK_FALSE(g.toolEnabled("saved_update"));
        CHECK_FALSE(g.channelAllowed("add-message", "C123"));
        CHECK_FALSE(g.channelAllowed("attachment", "C123"));
    }
}

TEST("mcp_jsonrpc: a channel list cannot scope a workspace-wide group") {
    // The User groups field is on/off only, so a hand-edited list fails closed.
    for (const char *text : {"C1,C2", "!C3"}) {
        mcp::Gates g;
        g.usergroupsWrite = text;
        CHECK_FALSE(g.toolEnabled("usergroups_create"));
        CHECK_FALSE(g.groupEnabled("usergroups-write"));
        CHECK_FALSE(g.groupUnrestricted("usergroups-write"));
    }
    mcp::Gates on;
    on.usergroupsWrite = "on";
    CHECK(on.toolEnabled("usergroups_create"));
    CHECK(on.groupEnabled("usergroups-write"));
    CHECK(on.groupUnrestricted("usergroups-write"));

    // saved_clear_completed needs an unrestricted policy; a list is not one.
    mcp::Gates list;
    list.savedWrite = "C1,C2";
    CHECK(list.toolEnabled("saved_clear_completed"));
    CHECK_FALSE(list.groupUnrestricted("saved-write"));
    mcp::Gates deny;
    deny.savedWrite = "!C3";
    CHECK_FALSE(deny.groupUnrestricted("saved-write"));
    mcp::Gates all;
    all.savedWrite = "true";
    CHECK(all.groupUnrestricted("saved-write"));
}

// A JSON-RPC notification has no "id": MCP Streamable HTTP answers 202 with no
// body. It must not fall through to the unknown-method error (-32601).
TEST("mcp_jsonrpc: a notification is 202 with an empty body") {
    NoWorkspaces ws;
    mcp::Server  s(nullptr, nullptr, ws, mcp::ServerOptions{});
    for (const char *method : {"notifications/initialized", "notifications/cancelled"}) {
        mcp::http::Request req;
        req.method = "POST";
        req.path   = "/mcp";
        req.body   = std::string(R"({"jsonrpc":"2.0","method":")") + method + R"("})";
        const mcp::http::Response r = s.handleHttp(req);
        CHECK(r.status == 202);
        CHECK(r.body.empty());
    }
}

TEST("mcp_jsonrpc: a non-object request is -32600") {
    NoWorkspaces ws;
    mcp::Server  s(nullptr, nullptr, ws, mcp::ServerOptions{});
    for (const char *body : {"[]", "123", R"({"jsonrpc":"2.0","id":1})"}) {
        mcp::http::Request req;
        req.body = body;
        CHECK(s.handle(req).find("-32600") != std::string::npos);
    }
}
