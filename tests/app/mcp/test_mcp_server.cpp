// The MCP server end to end (auth, routing, tools), against the fake Slack.
#include "app/mcp/gates.h"
#include "app/mcp/server.h"
#include "app/mcp/token.h"
#include "app/model/store.h"
#include "app/slack/web_api.h"
#include "net/net.h"
#include "support/fake_slack_server.h"
#include "support/test.h"

namespace {
struct NoWorkspaces : mcp::Workspaces {
    std::vector<mcp::Workspace> list() const override { return {}; }
    const mcp::Workspace       *find(std::string_view) const override { return nullptr; }
};

// A registry with real rows, so /mcp/<workspace> can resolve one.
struct OneWorkspace : mcp::Workspaces {
    std::vector<mcp::Workspace> all;
    std::vector<mcp::Workspace> list() const override { return all; }
    const mcp::Workspace       *find(std::string_view s) const override {
        return mcp::matchWorkspace(all, s);
    }
};

// A POST body for one JSON-RPC call.
std::string rpcBody(std::string_view method, std::string_view params = "") {
    std::string out = R"({"jsonrpc":"2.0","id":1,"method":")";
    out += method;
    out += '"';
    if (!params.empty()) {
        out += R"(,"params":)";
        out += params;
    }
    out += '}';
    return out;
}
} // namespace

TEST("mcp_server: token round-trips and compares") {
    const std::string t = mcp::token::generate();
    CHECK(t.size() == 64); // 32 bytes hex
    CHECK(mcp::token::equal(t, t));
    CHECK_FALSE(mcp::token::equal(t, t.substr(0, 63)));
    CHECK_FALSE(mcp::token::equal("", t));
}

TEST("mcp_server: a request without the token is rejected") {
    NoWorkspaces       ws;
    mcp::ServerOptions opt;
    opt.token = "secret";
    mcp::Server        s(nullptr, nullptr, ws, opt);
    mcp::http::Request req;
    req.method                  = "POST";
    req.path                    = "/mcp";
    req.body                    = R"({"jsonrpc":"2.0","id":1,"method":"ping"})";
    const mcp::http::Response r = s.handleHttp(req);
    CHECK(r.status == 401);
}

TEST("mcp_server: a valid token reaches handle") {
    NoWorkspaces       ws;
    mcp::ServerOptions opt;
    opt.token = "secret";
    mcp::Server        s(nullptr, nullptr, ws, opt);
    mcp::http::Request req;
    req.method = "POST";
    req.path   = "/mcp";
    req.headers.push_back({"Authorization", "Bearer secret"});
    req.body                    = R"({"jsonrpc":"2.0","id":1,"method":"ping"})";
    const mcp::http::Response r = s.handleHttp(req);
    CHECK(r.status == 200);
    CHECK(r.body.find(R"("result":{})") != std::string::npos);
}

TEST("mcp_server: a lowercase bearer scheme is accepted") {
    NoWorkspaces       ws;
    mcp::ServerOptions opt;
    opt.token = "secret";
    mcp::Server        s(nullptr, nullptr, ws, opt);
    mcp::http::Request req;
    req.method = "POST";
    req.path   = "/mcp";
    req.headers.push_back({"Authorization", "bearer secret"});
    req.body                    = R"({"jsonrpc":"2.0","id":1,"method":"ping"})";
    const mcp::http::Response r = s.handleHttp(req);
    CHECK(r.status == 200);
    CHECK(r.body.find(R"("result":{})") != std::string::npos);
}

TEST("mcp_server: health needs no token") {
    NoWorkspaces       ws;
    mcp::ServerOptions opt;
    opt.token = "secret";
    mcp::Server        s(nullptr, nullptr, ws, opt);
    mcp::http::Request req;
    req.method = "GET";
    req.path   = "/health";
    CHECK(s.handleHttp(req).status == 200);
}

TEST("mcp_server: a bad path is 404") {
    NoWorkspaces       ws;
    mcp::Server        s(nullptr, nullptr, ws, mcp::ServerOptions{});
    mcp::http::Request req;
    req.method = "POST";
    req.path   = "/nope";
    CHECK(s.handleHttp(req).status == 404);
}

TEST("mcp_server: GET on /mcp is 405") {
    NoWorkspaces       ws;
    mcp::Server        s(nullptr, nullptr, ws, mcp::ServerOptions{});
    mcp::http::Request req;
    req.method = "GET";
    req.path   = "/mcp";
    CHECK(s.handleHttp(req).status == 405);
}

TEST("mcp_server: /mcp/<workspace> routes to the bound request") {
    mcp::Workspace w;
    w.key    = "slack:T1";
    w.teamId = "T1";
    w.slug   = "acme";
    w.name   = "Acme";
    w.active = true;
    OneWorkspace ws;
    ws.all.push_back(w);
    mcp::Server        s(nullptr, nullptr, ws, mcp::ServerOptions{});
    mcp::http::Request req;
    req.method = "POST";
    req.path   = "/mcp/acme";
    req.body =
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"list_workspaces"}})";
    const mcp::http::Response r = s.handleHttp(req);
    CHECK(r.status == 200);
    CHECK(r.body.find("key,team_id,slug,name,active") != std::string::npos);
}

TEST("mcp_server: an unknown bound workspace is an error") {
    OneWorkspace       ws; // no workspaces: every selector misses
    mcp::Server        s(nullptr, nullptr, ws, mcp::ServerOptions{});
    mcp::http::Request req;
    req.method = "POST";
    req.path   = "/mcp/ghost";
    req.body =
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"list_workspaces"}})";
    const mcp::http::Response r = s.handleHttp(req);
    CHECK(r.status == 200);
    CHECK(r.body.find(R"("isError":true)") != std::string::npos); // unknown workspace
    CHECK(r.body.find("unknown workspace") != std::string::npos);
}

TEST("mcp_server: resources/list names every workspace's directories") {
    mcp::Workspace a;
    a.key    = "slack:T1";
    a.teamId = "T1";
    a.slug   = "acme";
    a.name   = "Acme";
    mcp::Workspace b;
    b.key    = "slack:T2";
    b.teamId = "T2";
    b.slug   = "lumen";
    b.name   = "Lumen";
    OneWorkspace ws;
    ws.all.push_back(a);
    ws.all.push_back(b);
    mcp::Server        s(nullptr, nullptr, ws, mcp::ServerOptions{});
    mcp::http::Request req;
    req.method                  = "POST";
    req.path                    = "/mcp";
    req.body                    = rpcBody("resources/list");
    const mcp::http::Response r = s.handleHttp(req);
    CHECK(r.status == 200);
    CHECK(r.body.find("slack://acme/channels") != std::string::npos);
    CHECK(r.body.find("slack://lumen/users") != std::string::npos);
    CHECK(r.body.find("text/csv") != std::string::npos);
}

TEST("mcp_server: resources/read serves the user directory") {
    model::Store store;
    model::User  alice;
    alice.id          = "U1";
    alice.name        = "alice";
    alice.realName    = "Alice A";
    alice.profileName = "alice";
    store.addUser(alice);
    mcp::Workspace w;
    w.key   = "slack:T1";
    w.slug  = "acme";
    w.store = &store;
    OneWorkspace ws;
    ws.all.push_back(w);
    mcp::Server        s(nullptr, nullptr, ws, mcp::ServerOptions{});
    mcp::http::Request req;
    req.method                  = "POST";
    req.path                    = "/mcp";
    req.body                    = rpcBody("resources/read", R"({"uri":"slack://acme/users"})");
    const mcp::http::Response r = s.handleHttp(req);
    CHECK(r.status == 200);
    CHECK(r.body.find("text/csv") != std::string::npos);
    CHECK(r.body.find("U1,alice,Alice A,alice") != std::string::npos);
}

TEST("mcp_server: an unknown resource URI or slug is -32002") {
    OneWorkspace ws; // no workspaces: slack://ghost/users misses
    mcp::Server  s(nullptr, nullptr, ws, mcp::ServerOptions{});
    for (const char *uri : {"slack://acme/nope", "slack://ghost/users", "not-a-uri"}) {
        mcp::http::Request req;
        req.method = "POST";
        req.path   = "/mcp";
        req.body   = rpcBody("resources/read", std::string(R"({"uri":")") + uri + "\"}");
        const mcp::http::Response r = s.handleHttp(req);
        CHECK(r.status == 200);
        CHECK(r.body.find("-32002") != std::string::npos);
    }
}

TEST("mcp_server: only POST is allowed on /mcp") {
    NoWorkspaces ws;
    mcp::Server  s(nullptr, nullptr, ws, mcp::ServerOptions{});
    for (const char *method : {"PUT", "PATCH", "DELETE", "HEAD", "OPTIONS"}) {
        mcp::http::Request req;
        req.method                  = method;
        req.path                    = "/mcp";
        const mcp::http::Response r = s.handleHttp(req);
        CHECK(r.status == 405);
        bool allow = false;
        for (const auto &[k, v] : r.headers)
            if (k == "Allow" && v == "POST")
                allow = true;
        CHECK(allow);
    }
}

TEST("mcp_server: a trailing slash on /mcp is 404") {
    NoWorkspaces       ws;
    mcp::Server        s(nullptr, nullptr, ws, mcp::ServerOptions{});
    mcp::http::Request req;
    req.method = "POST";
    req.path   = "/mcp/";
    req.body   = R"({"jsonrpc":"2.0","id":1,"method":"ping"})";
    CHECK(s.handleHttp(req).status == 404);
}

// A workspace display name may carry a space, so the route segment is
// percent-decoded before it is matched.
TEST("mcp_server: a percent-decoded workspace segment routes") {
    mcp::Workspace w;
    w.key    = "slack:T1";
    w.teamId = "T1";
    w.slug   = "acme";
    w.name   = "Acme Corp";
    w.active = true;
    OneWorkspace ws;
    ws.all.push_back(w);
    mcp::Server        s(nullptr, nullptr, ws, mcp::ServerOptions{});
    mcp::http::Request req;
    req.method = "POST";
    req.path   = "/mcp/Acme%20Corp";
    req.body =
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"list_workspaces"}})";
    const mcp::http::Response r = s.handleHttp(req);
    CHECK(r.status == 200);
    CHECK(r.body.find("slack:T1,T1,acme,Acme Corp,true") != std::string::npos);
}

TEST("mcp_server: a bound route lists only its own workspace") {
    mcp::Workspace a;
    a.key    = "slack:T1";
    a.teamId = "T1";
    a.slug   = "acme";
    a.name   = "Acme";
    mcp::Workspace b;
    b.key    = "slack:T2";
    b.teamId = "T2";
    b.slug   = "lumen";
    b.name   = "Lumen";
    OneWorkspace ws;
    ws.all.push_back(a);
    ws.all.push_back(b);
    mcp::Server        s(nullptr, nullptr, ws, mcp::ServerOptions{});
    mcp::http::Request req;
    req.method = "POST";
    req.path   = "/mcp/acme";
    req.body =
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"list_workspaces"}})";
    const mcp::http::Response r = s.handleHttp(req);
    CHECK(r.status == 200);
    CHECK(r.body.find("acme") != std::string::npos);
    CHECK(r.body.find("lumen") == std::string::npos);
}

TEST("mcp_server: a bound route reads only its own resources") {
    model::Store acmeStore;
    model::User  alice;
    alice.id          = "U1";
    alice.name        = "alice";
    alice.realName    = "Alice A";
    alice.profileName = "alice";
    acmeStore.addUser(alice);

    model::Store otherStore;
    model::User  bob;
    bob.id          = "U2";
    bob.name        = "bob";
    bob.realName    = "Bob B";
    bob.profileName = "bob";
    otherStore.addUser(bob);

    mcp::Workspace a;
    a.key   = "slack:T1";
    a.slug  = "acme";
    a.store = &acmeStore;
    mcp::Workspace b;
    b.key   = "slack:T2";
    b.slug  = "other";
    b.store = &otherStore;
    OneWorkspace ws;
    ws.all.push_back(a);
    ws.all.push_back(b);

    mcp::Server s(nullptr, nullptr, ws, mcp::ServerOptions{});

    mcp::http::Request denied;
    denied.method               = "POST";
    denied.path                 = "/mcp/acme";
    denied.body                 = rpcBody("resources/read", R"({"uri":"slack://other/users"})");
    const mcp::http::Response d = s.handleHttp(denied);
    CHECK(d.status == 200);
    CHECK(d.body.find("-32002") != std::string::npos);
    CHECK(d.body.find("U2") == std::string::npos);

    mcp::http::Request allowed;
    allowed.method               = "POST";
    allowed.path                 = "/mcp/acme";
    allowed.body                 = rpcBody("resources/read", R"({"uri":"slack://acme/users"})");
    const mcp::http::Response ok = s.handleHttp(allowed);
    CHECK(ok.status == 200);
    CHECK(ok.body.find("U1,alice,Alice A,alice") != std::string::npos);
    CHECK(ok.body.find("U2") == std::string::npos);
}

// ── The real listener over HTTP ─────────────────────────────────────────────

// Drives the actual mcp::Server (its Listener on an ephemeral loopback port)
// with net::Client, against the shared fake Slack. The listener and the Slack
// calls both report back through the loop, so every step pumps fakeslack's app.
TEST("mcp_server: full lifecycle over HTTP") {
    REQUIRE(!fakeslack::server().empty()); // python3 missing: skip
    fakeslack::ctl("POST", "/_ctl/reset");

    // A live directory with one channel and one user, so list_workspaces, the
    // Store-backed resources/read and the async conversations_history all have
    // real rows. The stub and store must outlive the server's calls.
    model::Store store;
    store.workspaceUrl = "https://acme.slack.com/";
    model::Conversation general;
    general.id          = "C1";
    general.name        = "general";
    general.topic       = "deploy";
    general.kind        = model::ConvKind::Channel;
    general.memberCount = 3;
    general.member      = true;
    store.addConversation(std::move(general));
    model::User alice;
    alice.id          = "U1";
    alice.name        = "alice";
    alice.realName    = "Alice A";
    alice.profileName = "alice";
    store.addUser(alice);

    // The one workspace's auth points at the fake (MSGA_SLACK_API_BASE also
    // does, but a real registry carries this).
    slack::Auth auth;
    auth.token  = "xoxc-test";
    auth.cookie = "xoxd-test";
    auth.base   = fakeslack::server() + "/api/";

    OneWorkspace   ws;
    mcp::Workspace w;
    w.key    = "slack:T1";
    w.teamId = "T1";
    w.slug   = "acme";
    w.name   = "Acme";
    w.auth   = &auth;
    w.store  = &store;
    w.active = true;
    ws.all.push_back(w);

    // add-message off, every other gate on: exercises the write gate over HTTP
    // without touching the read tools.
    mcp::Gates gates;
    gates.reaction          = "true";
    gates.mark              = "true";
    gates.attachment        = "true";
    gates.channelMembership = "true";
    gates.usergroupsWrite   = "true";
    gates.savedWrite        = "true";

    plat::App         &app = fakeslack::app();
    net::Client        client(app);
    mcp::ServerOptions opt;
    opt.port  = 0; // ephemeral loopback port
    opt.token = "t";
    opt.gates = &gates;
    mcp::Server s(&app, &client, ws, opt);
    std::string err;
    REQUIRE(s.start(&err));
    REQUIRE(s.port() > 0);

    // POST one JSON-RPC body to the running server and pump until its answer
    // lands. The reply comes back through the loop (the listener posts the
    // handler, and an API-backed tool answers later).
    auto call = [&](std::string_view path, std::string body) {
        net::Request req;
        req.method  = "POST";
        req.url     = "http://127.0.0.1:" + std::to_string(s.port()) + std::string(path);
        req.body    = std::move(body);
        req.headers = {{"Authorization", "Bearer t"}, {"Content-Type", "application/json"}};
        std::string out;
        client.send(std::move(req), [&](net::Response r) { out = std::move(r.body); });
        for (int i = 0; i < 500 && out.empty(); ++i)
            app.pump(10);
        return out;
    };

    // initialize → tools/list.
    const std::string init = call("/mcp", rpcBody("initialize"));
    CHECK(init.find("protocolVersion") != std::string::npos);
    CHECK(init.find("serverInfo") != std::string::npos);

    const std::string listed = call("/mcp", rpcBody("tools/list"));
    CHECK(listed.find("list_workspaces") != std::string::npos);
    CHECK(listed.find("conversations_history") != std::string::npos);
    CHECK(listed.find("conversations_add_message") == std::string::npos); // gate off

    // tools/call list_workspaces (server-only, answered inline).
    const std::string lw = call("/mcp", rpcBody("tools/call", R"({"name":"list_workspaces"})"));
    CHECK(lw.find("key,team_id,slug,name,active") != std::string::npos);
    CHECK(lw.find("slack:T1,T1,acme,Acme,true") != std::string::npos);
    CHECK(lw.find("isError") == std::string::npos);

    // resources/read (Store-backed, answered on the loop).
    const std::string res =
        call("/mcp", rpcBody("resources/read", R"({"uri":"slack://acme/users"})"));
    CHECK(res.find("text/csv") != std::string::npos);
    CHECK(res.find("U1,alice,Alice A,alice") != std::string::npos);

    // A read tool returning CSV, through the asynchronous Slack path.
    fakeslack::ctl(
        "POST",
        "/_ctl/script",
        R"({"method":"conversations.history","responses":[{"ok":true,
        "messages":[{"ts":"1700000000.000100","user":"U1","text":"hi"}]}]})"
    );
    const std::string hist = call(
        "/mcp/acme",
        rpcBody(
            "tools/call",
            R"({"name":"conversations_history","arguments":{"channel_id":"C1","limit":"50"}})"
        )
    );
    CHECK(hist.find("msgID,userID,userUser,realName") != std::string::npos);
    CHECK(hist.find("1700000000.000100,U1,alice,Alice A,C1,,hi,") != std::string::npos);

    // A gated tool is refused over HTTP (add-message is off), answered inline.
    const std::string denied = call(
        "/mcp",
        rpcBody(
            "tools/call",
            R"({"name":"conversations_add_message","arguments":{"channel_id":"C1","text":"hi"}})"
        )
    );
    CHECK(denied.find(R"("isError":true)") != std::string::npos);
    CHECK(denied.find("disabled") != std::string::npos);

    // A Slack error surfaces as a failed tool call, not a JSON-RPC error.
    fakeslack::ctl(
        "POST",
        "/_ctl/script",
        R"({"method":"conversations.history","responses":[{"ok":false,"error":"channel_not_found"}]})"
    );
    const std::string bad = call(
        "/mcp/acme",
        rpcBody("tools/call", R"({"name":"conversations_history","arguments":{"channel_id":"C1"}})")
    );
    CHECK(bad.find(R"("isError":true)") != std::string::npos);
    CHECK(bad.find("channel_not_found") != std::string::npos);

    s.stop();
}

// Start/stop/restart is the path the Settings UI drives (Accounts::
// applyMcpSettings). Each cycle must stop its listener and free its port; the
// shared-Impl ownership cycle is broken by ~Server, so neither Impl leaks. A
// precise leak assertion would have to instrument the private Impls (there is
// no allocation counter in this harness), so this exercises the cycle — some
// iterations stopped explicitly, some destroyed with the destructor — and then
// binds the first cycle's port again.
TEST("mcp_server: start/stop/restart cycles free their ports") {
    NoWorkspaces ws;
    plat::App   &app = fakeslack::app();
    net::Client  client(app);

    int first = 0;
    for (int i = 0; i < 8; ++i) {
        mcp::ServerOptions opt;
        opt.port      = 0; // ephemeral
        opt.token     = "t";
        auto        s = std::make_unique<mcp::Server>(&app, &client, ws, opt);
        std::string err;
        REQUIRE(s->start(&err));
        REQUIRE(s->port() > 0);
        if (i == 0)
            first = s->port();
        if (i % 2 == 1)
            s->stop(); // the explicit stop path
        s.reset();     // …and the destructor path (no stop first)
    }

    // The first cycle's port binds again: its listener really stopped.
    mcp::ServerOptions opt;
    opt.port  = first;
    opt.token = "t";
    mcp::Server s(&app, &client, ws, opt);
    std::string err;
    REQUIRE(s.start(&err));
    CHECK(s.port() == first);
    s.stop();
}

TEST("mcp_server: tools/list reflects compactSchemas and gates end-to-end") {
    if (fakeslack::server().empty())
        return;
    net::Client  client(fakeslack::app());
    NoWorkspaces ws;

    mcp::Gates gates;
    gates.compactSchemas = true;
    mcp::ServerOptions opt;
    opt.port  = 0;
    opt.token = "secret";
    opt.gates = &gates;
    mcp::Server s(&fakeslack::app(), &client, ws, opt);
    std::string err;
    REQUIRE(s.start(&err));

    const auto listTools = [&]() -> std::string {
        net::Request req;
        req.method = "POST";
        req.url    = "http://127.0.0.1:" + std::to_string(s.port()) + "/mcp";
        req.headers.push_back({"Authorization", "Bearer secret"});
        req.headers.push_back({"Content-Type", "application/json"});
        req.body = R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})";
        net::Response resp;
        bool          done = false;
        client.send(std::move(req), [&](net::Response r) {
            resp = std::move(r);
            done = true;
        });
        const bool ok = fakeslack::pumpUntil([&] { return done; });
        CHECK(ok);
        if (!ok)
            return {};
        CHECK(resp.status == 200);
        return resp.body;
    };

    const std::string compactBody = listTools();
    json::Document    d;
    REQUIRE(d.parse(compactBody));
    const json::Value tools = d.root()["result"]["tools"];
    REQUIRE(tools.isArray());
    CHECK(tools.size() > 0);
    for (json::Value t : tools) {
        CHECK_FALSE(t.has("title"));
        CHECK_FALSE(t.has("description"));
        CHECK_FALSE(std::string(t["name"].str()) == "attachment_get_data");
    }

    // Live gate flip takes effect on the next tools/list without restarting.
    gates.compactSchemas = false;
    gates.attachment     = "true";
    const std::string fullBody = listTools();
    CHECK(fullBody.find(R"("title":"Get Conversation History")") != std::string::npos);
    CHECK(fullBody.find("attachment_get_data") != std::string::npos);
    s.stop();
}

TEST("mcp_server: /mcp/<workspace> omits workspace from tools/list") {
    mcp::Workspace w;
    w.key    = "slack:T1";
    w.teamId = "T1";
    w.slug   = "acme";
    w.name   = "Acme";
    w.active = true;
    OneWorkspace ws;
    ws.all.push_back(w);

    for (const bool compact : {false, true}) {
        mcp::Gates gates;
        gates.compactSchemas = compact;
        mcp::ServerOptions opt;
        opt.gates = &gates;
        mcp::Server s(nullptr, nullptr, ws, opt);

        auto hasWorkspaceProp = [&](const std::string &path) -> bool {
            mcp::http::Request req;
            req.method                  = "POST";
            req.path                    = path;
            req.body                    = rpcBody("tools/list");
            const mcp::http::Response r = s.handleHttp(req);
            CHECK(r.status == 200);
            json::Document d;
            if (!d.parse(r.body))
                return false;
            for (json::Value t : d.root()["result"]["tools"])
                if (t["name"].str() == "conversations_history")
                    return t["inputSchema"]["properties"].has("workspace");
            return false;
        };

        CHECK(hasWorkspaceProp("/mcp"));
        CHECK_FALSE(hasWorkspaceProp("/mcp/acme"));
    }
}

