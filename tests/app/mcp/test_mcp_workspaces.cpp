// Workspace listing, selector matching, and the list_workspaces tool.
#include "app/mcp/server.h"
#include "app/mcp/workspaces.h"
#include "support/test.h"

namespace {

mcp::Workspace
mk(const std::string &key,
   const std::string &id,
   const std::string &slug,
   const std::string &name,
   bool               active) {
    mcp::Workspace w;
    w.key    = key;
    w.teamId = id;
    w.slug   = slug;
    w.name   = name;
    w.active = active;
    return w;
}

// A stub Workspaces: the app's real one (shell::Accounts) needs a whole app,
// so the selector contract is pinned here. An empty selector means the active
// workspace (the same fallback Accounts::find implements).
struct Fixed : mcp::Workspaces {
    std::vector<mcp::Workspace> all;
    std::vector<mcp::Workspace> list() const override { return all; }
    const mcp::Workspace       *find(std::string_view s) const override {
        if (s.empty()) {
            for (const mcp::Workspace &w : all)
                if (w.active)
                    return &w;
            return all.empty() ? nullptr : &all.front();
        }
        return mcp::matchWorkspace(all, s);
    }
};

} // namespace

TEST("mcp_workspaces: selector matches key, id, slug, name") {
    Fixed f;
    f.all = {
        mk("slack:T1", "T1", "acme", "Acme Corp", true),
        mk("slack:T2", "T2", "lumen", "Lumen", false)
    };
    CHECK(f.find("slack:T2")->teamId == "T2");
    CHECK(f.find("T1")->slug == "acme");
    CHECK(f.find("lumen")->name == "Lumen");
    CHECK(f.find("ACME CORP")->teamId == "T1"); // case-insensitive
    CHECK(f.find("nope") == nullptr);
    CHECK(f.find("")->teamId == "T1"); // empty selector = the active workspace
}

TEST("mcp_workspaces: an empty selector falls back to the first when none is active") {
    Fixed f;
    f.all = {
        mk("slack:T1", "T1", "acme", "Acme Corp", false),
        mk("slack:T2", "T2", "lumen", "Lumen", false)
    };
    CHECK(f.find("")->teamId == "T1");
}

TEST("mcp_workspaces: slugFromUrl takes the host label") {
    CHECK_STR(mcp::slugFromUrl("https://acme.slack.com/"), "acme");
    CHECK_STR(mcp::slugFromUrl("https://lumen.slack.com"), "lumen");
    CHECK_STR(mcp::slugFromUrl(""), "");               // no scheme: nothing to take
    CHECK_STR(mcp::slugFromUrl("acme.slack.com"), ""); // no scheme either
}

TEST("mcp_workspaces: list_workspaces renders a CSV row per workspace") {
    Fixed f;
    f.all = {
        mk("slack:T1", "T1", "acme", "Acme Corp", true),
        mk("slack:T2", "T2", "lumen", "Lumen", false)
    };
    mcp::Server        s(nullptr, nullptr, f, mcp::ServerOptions{});
    mcp::http::Request req;
    req.body =
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"list_workspaces"}})";
    const std::string out = s.handle(req);
    CHECK(out.find("key,team_id,slug,name,active") != std::string::npos);
    CHECK(out.find("slack:T1,T1,acme,Acme Corp,true") != std::string::npos);
    CHECK(out.find("slack:T2,T2,lumen,Lumen,false") != std::string::npos);
}

TEST("mcp_workspaces: tools/list advertises list_workspaces") {
    Fixed              f;
    mcp::Server        s(nullptr, nullptr, f, mcp::ServerOptions{});
    mcp::http::Request req;
    req.body = R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})";
    CHECK(s.handle(req).find(R"("name":"list_workspaces")") != std::string::npos);
}
