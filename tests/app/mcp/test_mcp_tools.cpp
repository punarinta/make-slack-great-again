// The MCP tool handlers and the Slack API wrappers they call, against the
// shared fake Slack (support/fake_slack_server.h). Nothing here reaches the
// real Slack: MSGA_SLACK_API_BASE points every call at the fake.
#include "app/mcp/gates.h"
#include "app/mcp/server.h"
#include "app/mcp/slack_api.h"
#include "app/mcp/tools.h"
#include "app/model/store.h"
#include "app/slack/web_api.h"
#include "base/crypto.h"
#include "base/file.h"
#include "base/json.h"
#include "net/net.h"
#include "support/fake_slack_server.h"
#include "support/test.h"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace {

using fakeslack::app;
using fakeslack::ctl;
using fakeslack::pumpUntil;
using fakeslack::server;

bool haveServer() {
    return !server().empty(); // "" when python3 is missing
}

// The requests the fake has seen.
struct Log {
    json::Document doc;
    Log() { doc.parse(ctl("GET", "/_ctl/log").body, nullptr); }
    int count(std::string_view method) const {
        int n = 0;
        for (json::Value r : doc.root())
            n += r["method"].str() == method;
        return n;
    }
    // The n-th request of `method` (an empty Value if there are fewer).
    json::Value get(std::string_view method, int n = 0) const {
        for (json::Value r : doc.root())
            if (r["method"].str() == method && n-- == 0)
                return r;
        return {};
    }
};

// A session workspace pointed at the fake's /api/.
slack::Auth sessionAuth() {
    slack::Auth a;
    a.token  = "xoxc-test";
    a.cookie = "xoxd-test";
    a.base   = server() + "/api/";
    return a;
}

// Collects one call's outcome.
struct Call {
    std::string    body, error;
    bool           done = false;
    slack::ApiDone doneFn() {
        return [this](const json::Document &doc, const std::string &err) {
            body  = json::write(doc.root());
            error = err;
            done  = true;
        };
    }
};

} // namespace

// The shared call path itself (the wrappers sit on top of it).
TEST("mcp_slack_api: slack::apiCall posts to the workspace host") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"saved.list","responses":[{"ok":true,"saved_items":[]}]})");
    net::Client client(app());
    Call        c;
    slack::apiCall(client, sessionAuth(), "saved.list", "limit=5", c.doneFn());
    REQUIRE(pumpUntil([&] { return c.done; }));
    CHECK_STR(c.error, "");
    CHECK(c.body.find("saved_items") != std::string::npos);
}

TEST("mcp_slack_api: saved.list builds the saved form") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    net::Client client(app());
    Call        c;
    mcp::slack_api::savedList(app(), client, sessionAuth(), "saved", 50, "cur1", c.doneFn());
    REQUIRE(pumpUntil([&] { return c.done; }));
    CHECK_STR(c.error, "");
    const json::Value form = Log().get("saved.list")["form"];
    CHECK_STR(form["filter"].str(), "saved");
    CHECK_STR(form["limit"].str(), "50");
    CHECK_STR(form["cursor"].str(), "cur1");
    CHECK_STR(form["include_tombstones"].str(), "true");
}

TEST("mcp_slack_api: saved.update and saved.clearCompleted") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    net::Client client(app());
    Call        c;
    mcp::slack_api::savedUpdate(
        app(), client, sessionAuth(), "C1", "1700000000.000100", "completed", 1900000000, c.doneFn()
    );
    REQUIRE(pumpUntil([&] { return c.done; }));
    CHECK_STR(c.error, "");
    const json::Value up = Log().get("saved.update")["form"];
    CHECK_STR(up["item_type"].str(), "message");
    CHECK_STR(up["item_id"].str(), "C1");
    CHECK_STR(up["ts"].str(), "1700000000.000100");
    CHECK_STR(up["mark"].str(), "completed");
    CHECK_STR(up["date_due"].str(), "1900000000");

    Call plain; // no mark, no due date: both are left out
    mcp::slack_api::savedUpdate(
        app(), client, sessionAuth(), "C1", "1700000000.000100", "", std::nullopt, plain.doneFn()
    );
    REQUIRE(pumpUntil([&] { return plain.done; }));
    const json::Value plainForm = Log().get("saved.update", 1)["form"];
    CHECK_FALSE(plainForm.has("mark"));
    CHECK_FALSE(plainForm.has("date_due"));

    Call clear; // a present 0 is sent: Slack reads it as "clear the reminder"
    mcp::slack_api::savedUpdate(
        app(), client, sessionAuth(), "C1", "1700000000.000100", "", 0, clear.doneFn()
    );
    REQUIRE(pumpUntil([&] { return clear.done; }));
    CHECK_STR(Log().get("saved.update", 2)["form"]["date_due"].str(), "0");

    Call cleared;
    mcp::slack_api::savedClearCompleted(app(), client, sessionAuth(), cleared.doneFn());
    REQUIRE(pumpUntil([&] { return cleared.done; }));
    CHECK_STR(cleared.error, "");
    CHECK(Log().count("saved.clearCompleted") == 1);
}

TEST("mcp_slack_api: the usergroups writes build their forms") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    net::Client client(app());
    Call        c;
    mcp::slack_api::usergroupsCreate(
        app(), client, sessionAuth(), "Design", "design", "Design team", "C1,C2", c.doneFn()
    );
    REQUIRE(pumpUntil([&] { return c.done; }));
    CHECK_STR(c.error, "");
    const json::Value create = Log().get("usergroups.create")["form"];
    CHECK_STR(create["name"].str(), "Design");
    CHECK_STR(create["handle"].str(), "design");
    CHECK_STR(create["description"].str(), "Design team");
    CHECK_STR(create["channels"].str(), "C1,C2");

    Call update;
    mcp::slack_api::usergroupsUpdate(
        app(), client, sessionAuth(), "S1", "Design 2", "", "", "", update.doneFn()
    );
    REQUIRE(pumpUntil([&] { return update.done; }));
    const json::Value up = Log().get("usergroups.update")["form"];
    CHECK_STR(up["usergroup"].str(), "S1");
    CHECK_STR(up["name"].str(), "Design 2");
    CHECK_FALSE(up.has("handle")); // an empty option is omitted
    CHECK_FALSE(up.has("description"));

    Call users;
    mcp::slack_api::usergroupsUsersUpdate(
        app(), client, sessionAuth(), "S1", "U1,U2", users.doneFn()
    );
    REQUIRE(pumpUntil([&] { return users.done; }));
    const json::Value uu = Log().get("usergroups.users.update")["form"];
    CHECK_STR(uu["usergroup"].str(), "S1");
    CHECK_STR(uu["users"].str(), "U1,U2");
}

TEST("mcp_slack_api: counts, prefs and files.info reuse the backend calls") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    net::Client client(app());
    Call        counts;
    mcp::slack_api::clientCounts(app(), client, sessionAuth(), counts.doneFn());
    REQUIRE(pumpUntil([&] { return counts.done; }));
    CHECK_STR(counts.error, "");
    CHECK(Log().count("client.counts") == 1);

    Call prefs;
    mcp::slack_api::usersPrefsGet(app(), client, sessionAuth(), prefs.doneFn());
    REQUIRE(pumpUntil([&] { return prefs.done; }));
    CHECK_STR(prefs.error, "");
    CHECK(Log().count("users.prefs.get") == 1);

    Call info;
    mcp::slack_api::filesInfo(app(), client, sessionAuth(), "F123", info.doneFn());
    REQUIRE(pumpUntil([&] { return info.done; }));
    CHECK_STR(info.error, "");
    CHECK_STR(Log().get("files.info")["form"]["file"].str(), "F123");
}

TEST("mcp_slack_api: a private file downloads with the workspace's auth") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    net::Client client(app());
    std::string body, error;
    bool        done = false;
    mcp::slack_api::downloadFile(
        app(),
        client,
        sessionAuth(),
        server() + "/files-pri/T1-F1/report.bin",
        [&](std::string b, const std::string &e) {
            body  = std::move(b);
            error = e;
            done  = true;
        }
    );
    REQUIRE(pumpUntil([&] { return done; }));
    CHECK_STR(error, "");
    CHECK(body.size() == 1024); // bytes(range(256)) * 4
    const json::Value d = Log().get("download");
    CHECK_STR(d["auth"].str(), "Bearer xoxc-test");
    CHECK_STR(d["cookie"].str(), "d=xoxd-test");
}

TEST("mcp_slack_api: a 429 is retried after Retry-After") {
    if (!haveServer())
        return;
    base::test::setEnv("MSGA_SLACK_TEST_SPEEDUP", "1000"); // don't sleep the real second
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"saved.list","responses":[
            {"ok":false,"error":"ratelimited","__status":429,"__headers":{"Retry-After":"1"}},
            {"ok":true,"saved_items":[]}]})");
    net::Client client(app());
    Call        c;
    mcp::slack_api::savedList(app(), client, sessionAuth(), "saved", 50, "", c.doneFn());
    REQUIRE(pumpUntil([&] { return c.done; }));
    base::test::unsetEnv("MSGA_SLACK_TEST_SPEEDUP");
    CHECK_STR(c.error, "");
    CHECK(Log().count("saved.list") == 2); // the first was throttled
}

// ── The tool table and the read handlers ────────────────────────────────────

namespace {

// A Store with two users and three conversations (public, private, DM), enough
// to exercise the directory reads without any API call.
void fillStore(model::Store &store) {
    store.workspaceUrl = "https://acme.slack.com/";
    model::User alice;
    alice.id          = "U1";
    alice.name        = "alice";
    alice.realName    = "Alice A";
    alice.profileName = "alice";
    alice.email       = "alice@example.com";
    alice.title       = "Eng";
    store.addUser(alice);
    model::User bob;
    bob.id          = "U2";
    bob.name        = "bob";
    bob.realName    = "Bob B";
    bob.profileName = "bob";
    store.addUser(bob);

    model::Conversation general;
    general.id          = "C1";
    general.name        = "general";
    general.topic       = "deploy";
    general.kind        = model::ConvKind::Channel;
    general.memberCount = 10;
    general.member      = true;
    store.addConversation(std::move(general));

    model::Conversation priv;
    priv.id          = "C2";
    priv.name        = "secret";
    priv.kind        = model::ConvKind::Private;
    priv.memberCount = 2;
    priv.member      = true;
    store.addConversation(std::move(priv));

    model::Conversation dm;
    dm.id     = "D1";
    dm.kind   = model::ConvKind::Dm;
    dm.name   = "alice";
    dm.dmUser = store.findUser("U1");
    dm.member = true;
    store.addConversation(std::move(dm));
}

// Runs a synchronous (Store-backed) handler and returns its result JSON.
std::string runSync(mcp::tools::Ctx &ctx, std::string_view name, std::string_view argsJson) {
    json::Document d;
    d.parse(argsJson, nullptr);
    std::string out;
    ctx.done = [&](std::string s) { out = std::move(s); };
    mcp::tools::call(ctx, name, d.root());
    return out;
}

// The text of a tools/call result envelope, unescaped.
std::string resultText(const std::string &resultJson) {
    json::Document d;
    d.parse(resultJson, nullptr);
    return std::string(d.root()["content"][0]["text"].str());
}

// The local path a file-delivery attachment_get_data returned; "" otherwise.
std::string attachmentPath(const std::string &resultJson) {
    json::Document d;
    if (!d.parse(resultText(resultJson), nullptr))
        return {};
    return std::string(d.root()["path"].str());
}

// Removes a copy attachment_get_data wrote, and the random directory around it.
void removeTempAttachment(const std::string &path) {
    if (path.empty())
        return;
    file::remove(path);
    file::remove(file::dirName(path));
}

// Count entries currently in <Cache>/msga/mcp-downloads (0 when missing).
size_t mcpDownloadCount() {
    const std::string cache = app().standardDir(plat::StandardDir::Cache);
    const std::string root  = file::join(cache, "msga/mcp-downloads");
    std::vector<file::DirEntry> entries;
    if (!file::listDir(root, &entries))
        return 0;
    size_t n = 0;
    for (const file::DirEntry &e : entries)
        if (e.name != "." && e.name != "..")
            ++n;
    return n;
}

// ── Gating fixtures ─────────────────────────────────────────────────────────

// Every gate on: what the server uses with no configured gates.
mcp::Gates allGates() {
    mcp::Gates g;
    g.addMessage        = "true";
    g.reaction          = "true";
    g.mark              = "true";
    g.attachment        = "true";
    g.channelMembership = "true";
    g.usergroupsWrite   = "true";
    g.savedWrite        = "true";
    return g;
}

// A registry with real rows, so /mcp/<workspace> resolves one.
struct GateWorkspaces : mcp::Workspaces {
    std::vector<mcp::Workspace> all;
    std::vector<mcp::Workspace> list() const override { return all; }
    const mcp::Workspace       *find(std::string_view s) const override {
        return mcp::matchWorkspace(all, s);
    }
};

// One workspace named "acme", optionally backed by a live directory.
mcp::Workspace acme(model::Store *store) {
    mcp::Workspace w;
    w.key    = "slack:T1";
    w.teamId = "T1";
    w.slug   = "acme";
    w.name   = "Acme";
    w.store  = store;
    return w;
}

// A POST body for one JSON-RPC call.
std::string gateRpc(std::string_view method, std::string_view params = "") {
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

TEST("mcp_tools: the read tools are all listed") {
    const auto names = mcp::tools::readToolNames();
    for (const char *n :
         {"conversations_history",
          "conversations_replies",
          "conversations_search_messages",
          "conversations_unreads",
          "channels_list",
          "channels_me",
          "users_search",
          "saved_list",
          "usergroups_list"})
        CHECK(std::find(names.begin(), names.end(), n) != names.end());
    // attachment_get_data is gated (the `attachment` gate), not read-only.
    CHECK(std::find(names.begin(), names.end(), "attachment_get_data") == names.end());
}

TEST("mcp_tools: every tool schema is valid JSON with a workspace property") {
    const std::string body = mcp::tools::schemaJson(allGates());
    json::Document    doc;
    std::string       err;
    REQUIRE(doc.parse(body, &err)); // a malformed schema would fail the whole parse
    const json::Value tools = doc.root()["tools"];
    CHECK(tools.isArray());
    CHECK(tools.size() == 23);
    for (json::Value t : tools) {
        CHECK(t["name"].exists());
        CHECK(t["inputSchema"].isObject());
        // list_workspaces ignores the selector every other tool takes.
        if (std::string(t["name"].str()) == "list_workspaces")
            CHECK_FALSE(t["inputSchema"]["properties"].has("workspace"));
        else
            CHECK(t["inputSchema"]["properties"]["workspace"].isObject());
        CHECK(t["annotations"].isObject());
    }
    size_t                 count = 0;
    const mcp::tools::Row *rows  = mcp::tools::table(&count);
    CHECK(count == 23);
    CHECK(rows != nullptr);
    CHECK(mcp::tools::find("conversations_history") != nullptr);
    CHECK(mcp::tools::find("nope") == nullptr);
}

TEST("mcp_tools: compact schemas drop the prose but keep the argument shape") {
    mcp::Gates full            = allGates();
    mcp::Gates tiny            = full;
    tiny.compactSchemas        = true;
    const std::string fullJson = mcp::tools::schemaJson(full);
    const std::string compact  = mcp::tools::schemaJson(tiny);

    json::Document fullDoc, doc;
    REQUIRE(fullDoc.parse(fullJson));
    REQUIRE(doc.parse(compact)); // still valid JSON after dropping keys
    const json::Value fullTools = fullDoc.root()["tools"];
    const json::Value tools     = doc.root()["tools"];
    CHECK(tools.size() == fullTools.size());     // same surface as the full schemas
    CHECK(compact.size() * 2 < fullJson.size()); // dramatically smaller

    bool sawRequired = false, sawWorkspace = false, sawDescriptionProperty = false,
         sawDeliveryEnum = false;
    for (size_t i = 0; i < tools.size(); ++i) {
        const json::Value ft   = fullTools[i];
        const json::Value t    = tools[i];
        const std::string name(t["name"].str());
        CHECK_STR(name, std::string(ft["name"].str()));
        CHECK(t["inputSchema"].isObject());
        CHECK(t["annotations"].isObject());
        CHECK_FALSE(t.has("title")); // prose is gone
        CHECK_FALSE(t.has("description"));

        // Required array matches the full schema per tool.
        CHECK(t["inputSchema"].has("required") == ft["inputSchema"].has("required"));
        if (t["inputSchema"].has("required")) {
            sawRequired = true;
            REQUIRE(t["inputSchema"]["required"].isArray());
            CHECK(t["inputSchema"]["required"].size() == ft["inputSchema"]["required"].size());
            for (size_t r = 0; r < t["inputSchema"]["required"].size(); ++r)
                CHECK_STR(
                    std::string(t["inputSchema"]["required"][r].str()),
                    std::string(ft["inputSchema"]["required"][r].str())
                );
        }

        const json::Value fullProps = ft["inputSchema"]["properties"];
        const json::Value props     = t["inputSchema"]["properties"];
        CHECK(props.size() == fullProps.size());
        for (json::Value p : props) {
            const std::string key(p.key());
            CHECK(fullProps.has(key));
            CHECK_FALSE(p.has("description")); // every property's prose is gone
            if (key == "workspace") {
                sawWorkspace = true;
                CHECK_STR(p["type"].str(), "string");
            }
            if (name == "attachment_get_data" && key == "delivery") {
                sawDeliveryEnum = true;
                REQUIRE(p["enum"].isArray());
                CHECK(p["enum"].size() == 2);
                CHECK_STR(p["enum"][0].str(), "file");
                CHECK_STR(p["enum"][1].str(), "base64");
            }
            // A real argument named "description" (usergroups_create) must
            // survive: only the description annotations are stripped.
            if (name == "usergroups_create" && key == "description") {
                sawDescriptionProperty = true;
                CHECK_STR(p["type"].str(), "string");
            }
        }
        if (name == "list_workspaces")
            CHECK_FALSE(props.has("workspace"));
    }
    CHECK(sawRequired);
    CHECK(sawWorkspace);
    CHECK(sawDescriptionProperty);
    CHECK(sawDeliveryEnum);
    // The full form is untouched: title, tool description and property prose.
    CHECK(fullJson.find(R"("title":"Get Conversation History")") != std::string::npos);
    CHECK(fullJson.find(R"("description":"Get messages from a channel)") != std::string::npos);
    CHECK(compact.find(R"("title")") == std::string::npos);
    CHECK(compact.find(R"("description":")") == std::string::npos);

    // Compact mode still respects write gates and drops disabled tools.
    mcp::Gates gated;
    gated.compactSchemas = true;
    const std::string gatedCompact = mcp::tools::schemaJson(gated);
    CHECK(gatedCompact.find("attachment_get_data") == std::string::npos);
    CHECK(gatedCompact.find("reactions_add") == std::string::npos);
    CHECK(gatedCompact.find("conversations_history") != std::string::npos);
}

TEST("mcp_tools: result envelopes") {
    const std::string ok = mcp::tools::successResult("a,b");
    CHECK(ok.find(R"("type":"text")") != std::string::npos);
    CHECK(ok.find(R"("text":"a,b")") != std::string::npos);
    CHECK(ok.find("isError") == std::string::npos);
    const std::string bad = mcp::tools::errorResult("boom");
    CHECK(bad.find(R"("isError":true)") != std::string::npos);
    CHECK(bad.find("boom") != std::string::npos);
}

TEST("mcp_tools: channels_list reads the live Store") {
    model::Store store;
    fillStore(store);
    mcp::tools::Ctx ctx;
    ctx.workspace.store   = &store;
    const std::string out = runSync(ctx, "channels_list", R"({"channel_types":"public_channel"})");
    CHECK(out.find("id,name,topic,purpose,memberCount,cursor") != std::string::npos);
    CHECK(out.find("C1,#general,deploy,,10,") != std::string::npos);
    CHECK(out.find("C2") == std::string::npos); // private filtered out
}

TEST("mcp_tools: channels_list query filters by name") {
    model::Store store;
    fillStore(store);
    mcp::tools::Ctx ctx;
    ctx.workspace.store   = &store;
    const std::string out = runSync(
        ctx,
        "channels_list",
        R"({"channel_types":"public_channel,private_channel","query":"sec","query_targets":"name"})"
    );
    CHECK(out.find("C2,#secret") != std::string::npos);
    CHECK(out.find("C1") == std::string::npos);
}

TEST("mcp_tools: channels_list rejects an empty channel_types") {
    model::Store store;
    fillStore(store);
    mcp::tools::Ctx ctx;
    ctx.workspace.store   = &store;
    const std::string out = runSync(ctx, "channels_list", R"({"channel_types":""})");
    CHECK(out.find(R"("isError":true)") != std::string::npos);
}

TEST("mcp_tools: channels_me defaults to my channels") {
    model::Store store;
    fillStore(store);
    mcp::tools::Ctx ctx;
    ctx.workspace.store   = &store;
    const std::string out = runSync(ctx, "channels_me", "{}");
    CHECK(out.find("C1,#general") != std::string::npos);
    CHECK(out.find("C2,#secret") != std::string::npos);
    CHECK(out.find("D1") == std::string::npos); // default types are channels only
}

TEST("mcp_tools: users_search ranks and finds the DM channel") {
    model::Store store;
    fillStore(store);
    mcp::tools::Ctx ctx;
    ctx.workspace.store   = &store;
    const std::string out = runSync(ctx, "users_search", R"({"query":"alice"})");
    CHECK(
        out.find("UserID,UserName,RealName,DisplayName,Email,Title,DMChannelID") !=
        std::string::npos
    );
    CHECK(out.find("U1,alice,Alice A,alice,alice@example.com,Eng,D1") != std::string::npos);
}

TEST("mcp_tools: conversations_history builds message CSV") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"conversations.history","responses":[
        {"ok":true,"messages":[{"ts":"1700000000.000100","user":"U1","text":"hi <@U1>",
          "reactions":[{"name":"thumbsup","count":2}]}],
         "response_metadata":{"next_cursor":"n1"}}]})");
    model::Store store;
    fillStore(store);
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app              = &app();
    ctx.client           = &client;
    ctx.workspace.auth   = &auth;
    ctx.workspace.store  = &store;
    ctx.workspace.teamId = "T1";
    std::string out;
    bool        done = false;
    ctx.done         = [&](std::string s) {
        out  = std::move(s);
        done = true;
    };
    json::Document d;
    d.parse(R"({"channel_id":"C1","limit":"50"})");
    mcp::tools::call(ctx, "conversations_history", d.root());
    REQUIRE(pumpUntil([&] { return done; }));
    CHECK(
        out.find(
            "msgID,userID,userUser,realName,channelID,ThreadTs,text,time,permalink,"
            "reactions,botName,fileCount,attachmentIDs,hasMedia,cursor"
        ) != std::string::npos
    );
    CHECK(out.find("1700000000.000100,U1,alice,Alice A,C1,,hi @alice,") != std::string::npos);
    CHECK(out.find(",hi @alice,2023-11-14T22:13:20Z,") != std::string::npos);
    CHECK(out.find("thumbsup:2") != std::string::npos);
    CHECK(out.find(",n1") != std::string::npos);
}

TEST("mcp_tools: an all-activity history page keeps the next cursor") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"conversations.history","responses":[{"ok":true,
        "messages":[{"ts":"1700000000.000100","subtype":"channel_join","text":"joined"}],
        "response_metadata":{"next_cursor":"n2"}}]})");
    model::Store store;
    fillStore(store);
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app              = &app();
    ctx.client           = &client;
    ctx.workspace.auth   = &auth;
    ctx.workspace.store  = &store;
    ctx.workspace.teamId = "T1";
    std::string out;
    bool        done = false;
    ctx.done         = [&](std::string s) {
        out  = std::move(s);
        done = true;
    };
    json::Document d;
    d.parse(R"({"channel_id":"C1","limit":"50"})");
    mcp::tools::call(ctx, "conversations_history", d.root());
    REQUIRE(pumpUntil([&] { return done; }));
    const std::string text = resultText(out);
    CHECK(text.find("msgID,userID") != std::string::npos); // the header is still there
    CHECK(text.find("channel_join") == std::string::npos); // the activity was dropped
    CHECK(text.find(",n2") != std::string::npos);          // the cursor still rides out
}

TEST("mcp_tools: saved_list renders the saved CSV") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"saved.list","responses":[
        {"ok":true,"saved_items":[{"item_id":"C1","ts":"1700000000.000100","state":"saved",
          "date_created":1700000000,"date_due":0}],
         "response_metadata":{"next_cursor":""}}]})");
    model::Store store;
    fillStore(store);
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app             = &app();
    ctx.client          = &client;
    ctx.workspace.auth  = &auth;
    ctx.workspace.store = &store;
    std::string out;
    bool        done = false;
    ctx.done         = [&](std::string s) {
        out  = std::move(s);
        done = true;
    };
    json::Document d;
    d.parse("{}");
    mcp::tools::call(ctx, "saved_list", d.root());
    REQUIRE(pumpUntil([&] { return done; }));
    CHECK(
        out.find("ItemID,ChannelID,ChannelName,Ts,DateCreated,DateDue,State") != std::string::npos
    );
    CHECK(
        out.find("C1,C1,#general,1700000000.000100,2023-11-14 22:13,,saved") != std::string::npos
    );
}

TEST("mcp_tools: usergroups_list renders groups") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"usergroups.list","responses":[
        {"ok":true,"usergroups":[{"id":"S1","name":"Design","handle":"design",
          "description":"d","user_count":2,"is_external":false,"users":["U1","U2"]}]}]})");
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app            = &app();
    ctx.client         = &client;
    ctx.workspace.auth = &auth;
    std::string out;
    bool        done = false;
    ctx.done         = [&](std::string s) {
        out  = std::move(s);
        done = true;
    };
    json::Document d;
    d.parse(R"({"include_users":true})");
    mcp::tools::call(ctx, "usergroups_list", d.root());
    REQUIRE(pumpUntil([&] { return done; }));
    CHECK(out.find("id,name,handle,description,user_count,is_external,users") != std::string::npos);
    CHECK(resultText(out).find("S1,Design,design,d,2,false,\"U1,U2\"") != std::string::npos);
}

TEST("mcp_tools: attachment_get_data base64s a file when asked") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app            = &app();
    ctx.client         = &client;
    ctx.workspace.auth = &auth;
    std::string out;
    bool        done = false;
    ctx.done         = [&](std::string s) {
        out  = std::move(s);
        done = true;
    };
    const size_t before = mcpDownloadCount();
    json::Document d;
    d.parse(R"({"file_id":"F1","delivery":"base64"})");
    mcp::tools::call(ctx, "attachment_get_data", d.root());
    REQUIRE(pumpUntil([&] { return done; }));
    CHECK(resultText(out).find(R"("file_id":"F1")") != std::string::npos);
    CHECK(resultText(out).find(R"("size":)") != std::string::npos);
    CHECK(resultText(out).find(R"("data_base64":)") != std::string::npos);
    CHECK(resultText(out).find(R"("path":)") == std::string::npos);
    CHECK(mcpDownloadCount() == before);
}

TEST("mcp_tools: an unknown tool is a tool error") {
    mcp::tools::Ctx ctx;
    std::string     out;
    ctx.done = [&](std::string s) { out = std::move(s); };
    json::Document d;
    d.parse("{}");
    mcp::tools::call(ctx, "no_such_tool", d.root());
    CHECK(out.find(R"("isError":true)") != std::string::npos);
}

TEST("mcp_tools: conversations_search_messages builds message CSV") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"search.messages","responses":[{"ok":true,"messages":{"matches":[
        {"ts":"1700000000.000100","user":"U1","text":"deploy now","channel":{"id":"C1"}}],
        "pagination":{"page":1,"page_count":1}}}]})");
    model::Store store;
    fillStore(store);
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app              = &app();
    ctx.client           = &client;
    ctx.workspace.auth   = &auth;
    ctx.workspace.store  = &store;
    ctx.workspace.teamId = "T1";
    std::string out;
    bool        done = false;
    ctx.done         = [&](std::string s) {
        out  = std::move(s);
        done = true;
    };
    json::Document d;
    d.parse(R"({"search_query":"deploy"})");
    mcp::tools::call(ctx, "conversations_search_messages", d.root());
    REQUIRE(pumpUntil([&] { return done; }));
    CHECK(
        resultText(out).find("1700000000.000100,U1,alice,Alice A,C1,,deploy now,") !=
        std::string::npos
    );
}

TEST("mcp_tools: conversations_search_messages decodes a base64 page cursor") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"search.messages","responses":[{"ok":true,"messages":{"matches":[],
        "pagination":{"page":2,"page_count":2}}}]})");
    model::Store store;
    fillStore(store);
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app              = &app();
    ctx.client           = &client;
    ctx.workspace.auth   = &auth;
    ctx.workspace.store  = &store;
    ctx.workspace.teamId = "T1";
    std::string out;
    bool        done = false;
    ctx.done         = [&](std::string s) {
        out  = std::move(s);
        done = true;
    };
    // The cursor is base64("page:2"); the old dangling string_view read the
    // decoded text after its owner had died, so this pins the fix.
    json::Document d;
    d.parse(
        std::string(R"({"search_query":"deploy","cursor":")") + crypto::base64("page:2") + "\"}"
    );
    mcp::tools::call(ctx, "conversations_search_messages", d.root());
    REQUIRE(pumpUntil([&] { return done; }));
    CHECK_STR(Log().get("search.messages")["form"]["page"].str(), "2");
}

TEST("mcp_tools: conversations_unreads summary respects the mute list") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"client.counts","responses":[{"ok":true,
        "ims":[{"id":"D1","has_unreads":true,"mention_count":1,
                "last_read":"1700000000.000000","latest":"1700000100.000000"}],
        "mpims":[],
        "channels":[{"id":"C1","has_unreads":true,"mention_count":0,
                     "last_read":"","latest":"1700000200.000000"}]}]})");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"users.prefs.get","responses":[{"ok":true,"prefs":
        {"all_notifications_prefs":"{\"channels\":{\"C1\":{\"muted\":true}}}"}}]})");
    model::Store store;
    fillStore(store);
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app              = &app();
    ctx.client           = &client;
    ctx.workspace.auth   = &auth;
    ctx.workspace.store  = &store;
    ctx.workspace.teamId = "T1";
    std::string out;
    bool        done = false;
    ctx.done         = [&](std::string s) {
        out  = std::move(s);
        done = true;
    };
    json::Document d;
    d.parse(R"({"include_messages":false})");
    mcp::tools::call(ctx, "conversations_unreads", d.root());
    REQUIRE(pumpUntil([&] { return done; }));
    const std::string text = resultText(out);
    CHECK(
        text.find(
            "channel_id,channel_name,channel_type,mention_count,has_unreads,last_read,latest"
        ) != std::string::npos
    );
    CHECK(
        text.find("D1,@alice,dm,1,true,1700000000.000000,1700000100.000000") != std::string::npos
    );
    CHECK(text.find("C1") == std::string::npos); // muted, and include_muted is off
}

TEST("mcp_tools: conversations_unreads hydrates unread messages") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"client.counts","responses":[{"ok":true,
        "ims":[{"id":"D1","has_unreads":true,"mention_count":1,
                "last_read":"1700000000.000000","latest":"1700000100.000000"}],
        "mpims":[],"channels":[]}]})");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"conversations.history","responses":[{"ok":true,
        "messages":[{"ts":"1700000100.000200","user":"U1","text":"ping <@U1>"}]}]})");
    model::Store store;
    fillStore(store);
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app              = &app();
    ctx.client           = &client;
    ctx.workspace.auth   = &auth;
    ctx.workspace.store  = &store;
    ctx.workspace.teamId = "T1";
    std::string out;
    bool        done = false;
    ctx.done         = [&](std::string s) {
        out  = std::move(s);
        done = true;
    };
    json::Document d;
    d.parse(R"({"include_muted":true})");
    mcp::tools::call(ctx, "conversations_unreads", d.root());
    REQUIRE(pumpUntil([&] { return done; }));
    CHECK(
        resultText(out).find("1700000100.000200,U1,alice,Alice A,D1,,ping @alice,") !=
        std::string::npos
    );
}

TEST("mcp_tools: conversations_unreads fails when the mute lookup fails") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"client.counts","responses":[{"ok":true,
        "ims":[{"id":"D1","has_unreads":true,"mention_count":1,
                "last_read":"1700000000.000000","latest":"1700000100.000000"}],
        "mpims":[],"channels":[]}]})");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"users.prefs.get","responses":[{"ok":false,"error":"prefs_unavailable"}]})");
    model::Store store;
    fillStore(store);
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app              = &app();
    ctx.client           = &client;
    ctx.workspace.auth   = &auth;
    ctx.workspace.store  = &store;
    ctx.workspace.teamId = "T1";
    std::string out;
    bool        done = false;
    ctx.done         = [&](std::string s) {
        out  = std::move(s);
        done = true;
    };
    json::Document d;
    d.parse(R"({"include_messages":false})");
    mcp::tools::call(ctx, "conversations_unreads", d.root());
    REQUIRE(pumpUntil([&] { return done; }));
    // "Could not read mutes" must not read as "nothing muted".
    CHECK(out.find(R"("isError":true)") != std::string::npos);
    CHECK(out.find("prefs_unavailable") != std::string::npos);
}

TEST("mcp_tools: channels_list hydrates purpose via conversations.info") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"conversations.info","responses":[
        {"ok":true,"channel":{"id":"C1","purpose":{"value":"deploy pipeline"}}},
        {"ok":true,"channel":{"id":"C2","purpose":{"value":"secret budget"}}}]})");
    model::Store store;
    fillStore(store);
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app             = &app();
    ctx.client          = &client;
    ctx.workspace.auth  = &auth;
    ctx.workspace.store = &store;
    std::string out;
    bool        done = false;
    ctx.done         = [&](std::string s) {
        out  = std::move(s);
        done = true;
    };
    json::Document d;
    d.parse(R"({"channel_types":"public_channel,private_channel"})");
    mcp::tools::call(ctx, "channels_list", d.root());
    REQUIRE(pumpUntil([&] { return done; }));
    const std::string text = resultText(out);
    CHECK(text.find("C1,#general,deploy,deploy pipeline,10,") != std::string::npos);
    CHECK(text.find("C2,#secret,,secret budget,2,") != std::string::npos);
}

TEST("mcp_tools: channels_list query_targets=purpose filters on hydrated purpose") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"conversations.info","responses":[
        {"ok":true,"channel":{"id":"C1","purpose":{"value":"deploy pipeline"}}},
        {"ok":true,"channel":{"id":"C2","purpose":{"value":"secret budget"}}}]})");
    model::Store store;
    fillStore(store);
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app             = &app();
    ctx.client          = &client;
    ctx.workspace.auth  = &auth;
    ctx.workspace.store = &store;
    std::string out;
    bool        done = false;
    ctx.done         = [&](std::string s) {
        out  = std::move(s);
        done = true;
    };
    json::Document d;
    d.parse(
        R"({"channel_types":"public_channel,private_channel","query":"budget","query_targets":"purpose"})"
    );
    mcp::tools::call(ctx, "channels_list", d.root());
    REQUIRE(pumpUntil([&] { return done; }));
    const std::string text = resultText(out);
    CHECK(text.find("C2,#secret,,secret budget,2,") != std::string::npos);
    CHECK(text.find("C1") == std::string::npos); // purpose "deploy pipeline" has no "budget"
}

TEST("mcp_tools: channels_list caps conversations.info hydration") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    model::Store store;
    for (int i = 0; i < 60; ++i) {
        model::Conversation c;
        c.id          = "C" + std::to_string(i);
        c.name        = "chan" + std::to_string(i);
        c.kind        = model::ConvKind::Channel;
        c.memberCount = 1;
        c.member      = true;
        store.addConversation(std::move(c));
    }
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app             = &app();
    ctx.client          = &client;
    ctx.workspace.auth  = &auth;
    ctx.workspace.store = &store;
    std::string out;
    bool        done = false;
    ctx.done         = [&](std::string s) {
        out  = std::move(s);
        done = true;
    };
    json::Document d;
    d.parse(R"({"channel_types":"public_channel","limit":60})");
    mcp::tools::call(ctx, "channels_list", d.root());
    REQUIRE(pumpUntil([&] { return done; }));
    // A 60-row page must not issue 60 serial conversations.info calls.
    CHECK(Log().count("conversations.info") == 50);
}

TEST("mcp_tools: saved_list hydrates messages when include_messages is on") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"saved.list","responses":[
        {"ok":true,"saved_items":[{"item_id":"C1","ts":"1700000000.000100","state":"saved",
          "date_created":1700000000,"date_due":0}],
         "response_metadata":{"next_cursor":""}}]})");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"conversations.history","responses":[{"ok":true,
        "messages":[{"ts":"1700000000.000100","user":"U1","text":"saved msg"}]}]})");
    model::Store store;
    fillStore(store);
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app             = &app();
    ctx.client          = &client;
    ctx.workspace.auth  = &auth;
    ctx.workspace.store = &store;
    std::string out;
    bool        done = false;
    ctx.done         = [&](std::string s) {
        out  = std::move(s);
        done = true;
    };
    json::Document d;
    d.parse("{}"); // include_messages defaults to true
    mcp::tools::call(ctx, "saved_list", d.root());
    REQUIRE(pumpUntil([&] { return done; }));
    const std::string text = resultText(out);
    CHECK(
        text.find("ItemID,ChannelID,ChannelName,Ts,DateCreated,DateDue,State") != std::string::npos
    );
    CHECK(text.find("C1,C1,#general,1700000000.000100,") != std::string::npos);
    CHECK(text.find("\n\n") != std::string::npos); // summary, blank line, messages
    CHECK(text.find("1700000000.000100,U1,alice,Alice A,C1,,saved msg,") != std::string::npos);
}

TEST("mcp_tools: saved_list falls back to the root message when replies are empty") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"saved.list","responses":[
        {"ok":true,"saved_items":[{"item_id":"C1","ts":"1700000000.000100","state":"saved",
          "date_created":1700000000,"date_due":0}],
         "response_metadata":{"next_cursor":""}}]})");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"conversations.history","responses":[{"ok":true,
        "messages":[{"ts":"1700000000.000100","user":"U1","text":"root msg","reply_count":2}]}]})");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"conversations.replies","responses":[{"ok":true,"messages":[]}]})");
    model::Store store;
    fillStore(store);
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app             = &app();
    ctx.client          = &client;
    ctx.workspace.auth  = &auth;
    ctx.workspace.store = &store;
    std::string out;
    bool        done = false;
    ctx.done         = [&](std::string s) {
        out  = std::move(s);
        done = true;
    };
    json::Document d;
    d.parse("{}");
    mcp::tools::call(ctx, "saved_list", d.root());
    REQUIRE(pumpUntil([&] { return done; }));
    const std::string text = resultText(out);
    // The replies call returned nothing, so the root message (owned in a
    // shared Document across the async hop) is the fallback row.
    CHECK(text.find("1700000000.000100,U1,alice,Alice A,C1,,root msg,") != std::string::npos);
}

TEST("mcp_tools: conversations_history flattens blocks into text") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"conversations.history","responses":[{"ok":true,
        "messages":[{"ts":"1700000000.000100","user":"U1","text":"",
          "blocks":[{"type":"section","text":{"type":"mrkdwn","text":"block body"}}]}]}]})");
    model::Store store;
    fillStore(store);
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app              = &app();
    ctx.client           = &client;
    ctx.workspace.auth   = &auth;
    ctx.workspace.store  = &store;
    ctx.workspace.teamId = "T1";
    std::string out;
    bool        done = false;
    ctx.done         = [&](std::string s) {
        out  = std::move(s);
        done = true;
    };
    json::Document d;
    d.parse(R"({"channel_id":"C1","limit":"50"})");
    mcp::tools::call(ctx, "conversations_history", d.root());
    REQUIRE(pumpUntil([&] { return done; }));
    CHECK(resultText(out).find(",block body,") != std::string::npos);
}

TEST("mcp_tools: usergroups_me is advertised and not read-only") {
    json::Document doc;
    REQUIRE(doc.parse(mcp::tools::schemaJson(allGates())));
    bool found = false;
    for (json::Value t : doc.root()["tools"]) {
        if (std::string(t["name"].str()) != "usergroups_me")
            continue;
        found = true;
        CHECK_FALSE(t["annotations"].has("readOnlyHint"));
        CHECK_FALSE(t["annotations"]["destructiveHint"].boolean());
    }
    CHECK(found);
    const mcp::tools::Row *row = mcp::tools::find("usergroups_me");
    REQUIRE(row != nullptr);
    CHECK(std::string(row->gate).empty()); // advertised always
}

TEST("mcp_tools: users_search keeps a deleted user matched by @id") {
    model::Store store;
    fillStore(store);
    model::User gone;
    gone.id      = "U3";
    gone.name    = "gone";
    gone.deleted = true;
    store.addUser(gone);
    mcp::tools::Ctx ctx;
    ctx.workspace.store   = &store;
    const std::string out = resultText(runSync(ctx, "users_search", R"({"query":"@U3"})"));
    CHECK(out.find("U3,gone") != std::string::npos);
}

TEST("mcp_tools: resources/list has channels and users per workspace") {
    const std::string body = mcp::tools::resourcesJson(/*workspaces=*/{"acme", "lumen"});
    CHECK(body.find("slack://acme/channels") != std::string::npos);
    CHECK(body.find("slack://lumen/users") != std::string::npos);
    CHECK(body.find("text/csv") != std::string::npos);
}

TEST("mcp_tools: resources/read channels lists every type") {
    model::Store store;
    fillStore(store);
    mcp::tools::Ctx ctx;
    ctx.workspace.store = &store;
    std::string csv, err;
    bool        done = false;
    mcp::tools::resourceRead(ctx, "channels", [&](std::string c, std::string e) {
        csv  = std::move(c);
        err  = std::move(e);
        done = true;
    });
    REQUIRE(done);
    CHECK_STR(err, "");
    CHECK(csv.find("id,name,topic,purpose,memberCount,cursor") != std::string::npos);
    CHECK(csv.find("C1,#general") != std::string::npos);
    CHECK(csv.find("C2,#secret") != std::string::npos);
    CHECK(csv.find("D1,@alice") != std::string::npos);
}

TEST("mcp_tools: resources/read users lists every user") {
    model::Store store;
    fillStore(store);
    mcp::tools::Ctx ctx;
    ctx.workspace.store = &store;
    std::string csv, err;
    bool        done = false;
    mcp::tools::resourceRead(ctx, "users", [&](std::string c, std::string e) {
        csv  = std::move(c);
        err  = std::move(e);
        done = true;
    });
    REQUIRE(done);
    CHECK_STR(err, "");
    CHECK(
        csv.find("UserID,UserName,RealName,DisplayName,Email,Title,DMChannelID") !=
        std::string::npos
    );
    CHECK(csv.find("U1,alice,Alice A,alice,alice@example.com,Eng,D1") != std::string::npos);
    CHECK(csv.find("U2,bob,Bob B,bob,,,") != std::string::npos);
}

TEST("mcp_tools: resources/read needs the live directory") {
    mcp::tools::Ctx ctx; // no store
    std::string     csv, err;
    bool            done = false;
    mcp::tools::resourceRead(ctx, "users", [&](std::string c, std::string e) {
        csv  = std::move(c);
        err  = std::move(e);
        done = true;
    });
    REQUIRE(done);
    CHECK_FALSE(err.empty());
    CHECK(csv.empty());
}

// ── Gating ──────────────────────────────────────────────────────────────────

TEST("mcp_gates: true/false and allow/deny") {
    mcp::Gates g;
    g.addMessage = "true";
    g.reaction   = "C1,C2";
    g.mark       = "!C9";
    CHECK(g.toolEnabled("conversations_add_message"));
    CHECK(g.toolEnabled("reactions_add"));
    CHECK_FALSE(g.toolEnabled("conversations_mark") == false); // mark IS enabled
    CHECK(g.channelAllowed("reaction", "C1"));
    CHECK_FALSE(g.channelAllowed("reaction", "C3"));
    CHECK(g.channelAllowed("mark", "C1"));
    CHECK_FALSE(g.channelAllowed("mark", "C9"));
    CHECK_FALSE(g.toolEnabled("usergroups_create")); // empty = off
}

TEST("mcp_gates: enabled-tools allowlist pins the surface") {
    mcp::Gates g;
    g.addMessage   = "true";
    g.enabledTools = "conversations_history,conversations_add_message";
    CHECK(g.toolEnabled("conversations_history"));
    CHECK(g.toolEnabled("conversations_add_message"));
    CHECK_FALSE(g.toolEnabled("channels_list"));
}

TEST("mcp_gates: a group with no policy allows no channel") {
    mcp::Gates g; // every gate off
    CHECK_FALSE(g.channelAllowed("reaction", "C1"));
    CHECK_FALSE(g.channelAllowed("mark", "C9"));
    CHECK_FALSE(g.channelAllowed("", "C1"));
    // An on-everywhere group allows every channel.
    g.reaction = "true";
    CHECK(g.channelAllowed("reaction", "C1"));
    CHECK(g.channelAllowed("reaction", "C9"));
}

TEST("mcp_gates: attachment_get_data follows the attachment gate") {
    mcp::Gates off; // attachment off by default
    CHECK_FALSE(off.toolEnabled("attachment_get_data"));
    CHECK(mcp::tools::schemaJson(off).find("attachment_get_data") == std::string::npos);

    mcp::Gates on;
    on.attachment = "true";
    CHECK(on.toolEnabled("attachment_get_data"));
    const std::string shown = mcp::tools::schemaJson(on);
    CHECK(shown.find("attachment_get_data") != std::string::npos);
    // Gated, but still advertised with read-only annotations.
    json::Document doc;
    REQUIRE(doc.parse(shown));
    for (json::Value t : doc.root()["tools"])
        if (std::string(t["name"].str()) == "attachment_get_data")
            CHECK(t["annotations"]["readOnlyHint"].boolean());
}

TEST("mcp_gates: schemaJson drops disabled tools") {
    mcp::Gates g;
    g.addMessage           = "true";
    const std::string body = mcp::tools::schemaJson(g);
    CHECK(body.find("conversations_add_message") != std::string::npos);
    CHECK(body.find("conversations_history") != std::string::npos);
    CHECK(body.find("usergroups_me") != std::string::npos);       // always advertised
    CHECK(body.find("reactions_add") == std::string::npos);       // reaction off
    CHECK(body.find("attachment_get_data") == std::string::npos); // attachment off
    CHECK(body.find("usergroups_create") == std::string::npos);
}

TEST("mcp_gates: schemaJson with every gate on lists all 23 tools") {
    json::Document doc;
    REQUIRE(doc.parse(mcp::tools::schemaJson(allGates())));
    CHECK(doc.root()["tools"].size() == 23);
}

TEST("mcp_gates: tools/list through the server hides disabled tools") {
    GateWorkspaces ws;
    ws.all.push_back(acme(nullptr));
    mcp::Gates g;
    g.addMessage = "true";
    mcp::ServerOptions opt;
    opt.gates = &g;
    mcp::Server        s(nullptr, nullptr, ws, opt);
    mcp::http::Request req;
    req.method                  = "POST";
    req.path                    = "/mcp";
    req.body                    = gateRpc("tools/list");
    const mcp::http::Response r = s.handleHttp(req);
    CHECK(r.status == 200);
    CHECK(r.body.find("conversations_add_message") != std::string::npos);
    CHECK(r.body.find("conversations_history") != std::string::npos);
    CHECK(r.body.find("reactions_add") == std::string::npos);
}

TEST("mcp_gates: the server refuses a disabled tool") {
    GateWorkspaces ws;
    ws.all.push_back(acme(nullptr));
    mcp::Gates         g; // every gate off
    mcp::ServerOptions opt;
    opt.gates = &g;
    mcp::Server        s(nullptr, nullptr, ws, opt);
    mcp::http::Request req;
    req.method = "POST";
    req.path   = "/mcp";
    req.body   = gateRpc(
        "tools/call", R"({"name":"conversations_add_message","arguments":{"channel_id":"C1"}})"
    );
    const mcp::http::Response r = s.handleHttp(req);
    CHECK(r.status == 200);
    CHECK(r.body.find(R"("isError":true)") != std::string::npos);
    CHECK(r.body.find("disabled") != std::string::npos);
}

// ── Write tools ─────────────────────────────────────────────────────────────

namespace {

// A Ctx aimed at the fake with a live directory, an auth pointed at the fake
// and gates (all on by default). The gates must outlive any pending call.
struct WriteCtx {
    model::Store    store;
    net::Client     client{app()};
    slack::Auth     auth = sessionAuth();
    mcp::Gates      gates;
    mcp::tools::Ctx ctx;
    std::string     out;
    bool            done = false;

    explicit WriteCtx(bool allOn = true) : gates(allGates()) {
        fillStore(store);
        if (!allOn)
            gates = mcp::Gates{};
        ctx.app              = &app();
        ctx.client           = &client;
        ctx.gates            = &gates;
        ctx.workspace.auth   = &auth;
        ctx.workspace.store  = &store;
        ctx.workspace.teamId = "T1";
        ctx.done             = [this](std::string s) {
            out  = std::move(s);
            done = true;
        };
    }

    void run(std::string_view name, std::string_view argsJson) {
        json::Document d;
        d.parse(argsJson, nullptr);
        mcp::tools::call(ctx, name, d.root());
    }
};

} // namespace

TEST("mcp_tools: conversations_add_message posts markdown as mrkdwn") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    WriteCtx w;
    w.run("conversations_add_message", R"({"channel_id":"C1","text":"# Hi"})");
    REQUIRE(pumpUntil([&] { return w.done; }));
    const json::Value form = Log().get("chat.postMessage")["form"];
    CHECK_STR(form["channel"].str(), "C1");
    CHECK_STR(form["text"].str(), "*Hi*"); // a markdown heading becomes bold mrkdwn
    CHECK_STR(form["unfurl_links"].str(), "false");
    CHECK_STR(form["unfurl_media"].str(), "false");
    CHECK(resultText(w.out).find("msgID,userID") != std::string::npos);
    CHECK(resultText(w.out).find(",*Hi*,") != std::string::npos);
}

TEST("mcp_tools: conversations_add_message leaves code spans and fences alone") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    WriteCtx w;
    w.run(
        "conversations_add_message",
        R"({"channel_id":"C1","text":"run `a**b**` now\n```\n# not a heading\n```\n# Done"})"
    );
    REQUIRE(pumpUntil([&] { return w.done; }));
    const json::Value form = Log().get("chat.postMessage")["form"];
    CHECK_STR(form["text"].str(), "run `a**b**` now\n```\n# not a heading\n```\n*Done*");
}

TEST("mcp_tools: conversations_add_message passes raw blocks and thread_ts") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    WriteCtx w;
    w.run(
        "conversations_add_message",
        R"({"channel_id":"C1","thread_ts":"1.2","blocks":"[{\"type\":\"section\"}]"})"
    );
    REQUIRE(pumpUntil([&] { return w.done; }));
    const json::Value form = Log().get("chat.postMessage")["form"];
    CHECK_STR(form["blocks"].str(), R"([{"type":"section"}])");
    CHECK_STR(form["thread_ts"].str(), "1.2");
    CHECK_FALSE(form.has("text")); // no text argument: omitted
}

TEST("mcp_tools: conversations_add_message rejects an empty body") {
    WriteCtx w; // no fake call happens: the handler fails first
    w.run("conversations_add_message", R"({"channel_id":"C1"})");
    CHECK(w.done);
    CHECK(w.out.find(R"("isError":true)") != std::string::npos);
    CHECK(w.out.find("text or blocks") != std::string::npos);
}

TEST("mcp_tools: a write handler refuses a disallowed channel") {
    WriteCtx w;
    w.gates.reaction = "C1"; // allowlist: C2 is not allowed
    w.run("reactions_add", R"({"channel_id":"C2","timestamp":"1.1","emoji":"x"})");
    CHECK(w.done);
    CHECK(w.out.find(R"("isError":true)") != std::string::npos);
    CHECK(w.out.find("not allowed") != std::string::npos);
    CHECK(Log().count("reactions.add") == 0); // refused before any call
}

TEST("mcp_tools: reactions_add and remove post their forms") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    WriteCtx w;
    w.run("reactions_add", R"({"channel_id":"C1","timestamp":"1.2","emoji":":rocket:"})");
    REQUIRE(pumpUntil([&] { return w.done; }));
    const json::Value form = Log().get("reactions.add")["form"];
    CHECK_STR(form["channel"].str(), "C1");
    CHECK_STR(form["timestamp"].str(), "1.2");
    CHECK_STR(form["name"].str(), "rocket"); // colons stripped
    CHECK(resultText(w.out).find(R"("action":"added")") != std::string::npos);

    WriteCtx r;
    r.run("reactions_remove", R"({"channel_id":"C1","timestamp":"1.2","emoji":"rocket"})");
    REQUIRE(pumpUntil([&] { return r.done; }));
    CHECK_STR(Log().get("reactions.remove")["form"]["name"].str(), "rocket");
    CHECK(resultText(r.out).find(R"("action":"removed")") != std::string::npos);
}

TEST("mcp_tools: conversations_mark uses the latest message when ts is omitted") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"conversations.history","responses":[{"ok":true,
        "messages":[{"ts":"1700000000.000100","text":"hi"}]}]})");
    WriteCtx w;
    w.run("conversations_mark", R"({"channel_id":"C1"})");
    REQUIRE(pumpUntil([&] { return w.done; }));
    const json::Value form = Log().get("conversations.mark")["form"];
    CHECK_STR(form["channel"].str(), "C1");
    CHECK_STR(form["ts"].str(), "1700000000.000100");
    CHECK(resultText(w.out).find(R"("ts":"1700000000.000100")") != std::string::npos);
}

TEST("mcp_tools: conversations_join and leave round-trip") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"conversations.join","responses":[
        {"ok":true,"channel":{"id":"C1","name":"general"}}]})");
    WriteCtx j;
    j.run("conversations_join", R"({"channel_id":"C1"})");
    REQUIRE(pumpUntil([&] { return j.done; }));
    CHECK(resultText(j.out).find(R"("name":"general")") != std::string::npos);
    CHECK(resultText(j.out).find(R"("action":"joined")") != std::string::npos);

    WriteCtx l;
    l.run("conversations_leave", R"({"channel_id":"C1"})");
    REQUIRE(pumpUntil([&] { return l.done; }));
    CHECK(l.out.find(R"("isError":true)") == std::string::npos);
    CHECK(resultText(l.out).find(R"("action":"left")") != std::string::npos);
}

TEST("mcp_tools: conversations_leave falls back from the enterprise form") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"conversations.leave","responses":[
        {"ok":false,"error":"method_not_supported"},
        {"ok":true,"not_in_channel":false}]})");
    WriteCtx w;
    w.auth.orgToken = "xoxp-org"; // an Enterprise Grid session
    w.run("conversations_leave", R"({"channel_id":"C1"})");
    REQUIRE(pumpUntil([&] { return w.done; }));
    CHECK(Log().count("conversations.leave") == 2); // webclient shape, then plain
    CHECK_STR(Log().get("conversations.leave", 0)["form"]["_x_reason"].str(), "channel-leave");
    CHECK(resultText(w.out).find(R"("action":"left")") != std::string::npos);
}

TEST("mcp_tools: saved_update and saved_clear_completed round-trip") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    WriteCtx w;
    w.run("saved_update", R"({"item_id":"C1","ts":"1700000000.000100","mark":"completed"})");
    REQUIRE(pumpUntil([&] { return w.done; }));
    const json::Value up = Log().get("saved.update")["form"];
    CHECK_STR(up["item_id"].str(), "C1");
    CHECK_STR(up["mark"].str(), "completed");
    CHECK(resultText(w.out).find(R"("item_id":"C1")") != std::string::npos);

    WriteCtx c;
    c.run("saved_clear_completed", "{}");
    REQUIRE(pumpUntil([&] { return c.done; }));
    CHECK(Log().count("saved.clearCompleted") == 1);
    CHECK(resultText(c.out).find(R"("action":"cleared_completed")") != std::string::npos);
}

TEST("mcp_tools: saved_update sends date_due=0 to clear a reminder") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    WriteCtx w;
    w.run("saved_update", R"({"item_id":"C1","ts":"1700000000.000100","date_due":0})");
    REQUIRE(pumpUntil([&] { return w.done; }));
    const json::Value form = Log().get("saved.update")["form"];
    CHECK_STR(form["date_due"].str(), "0"); // present 0 is sent, not dropped
    CHECK_FALSE(form.has("mark"));
    CHECK(resultText(w.out).find(R"("item_id":"C1")") != std::string::npos);
}

TEST("mcp_tools: usergroups_create returns the new group row") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    WriteCtx w;
    w.run("usergroups_create", R"({"name":"Design","handle":"design"})");
    REQUIRE(pumpUntil([&] { return w.done; }));
    CHECK(
        resultText(w.out).find("id,name,handle,description,user_count,is_external,users") !=
        std::string::npos
    );
    CHECK(resultText(w.out).find("S1,Design,design,") != std::string::npos);
}

TEST("mcp_tools: usergroups_update and users_update build their rows") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    WriteCtx w;
    w.run("usergroups_update", R"({"usergroup_id":"S1","name":"New"})");
    REQUIRE(pumpUntil([&] { return w.done; }));
    CHECK_STR(Log().get("usergroups.update")["form"]["usergroup"].str(), "S1");
    CHECK(resultText(w.out).find("S1,New,") != std::string::npos);

    WriteCtx u;
    u.run("usergroups_users_update", R"({"usergroup_id":"S1","users":"@alice,U2"})");
    REQUIRE(pumpUntil([&] { return u.done; }));
    CHECK_STR(Log().get("usergroups.users.update")["form"]["users"].str(), "U1,U2");
    CHECK(resultText(u.out).find("U1,U2") != std::string::npos);
}

TEST("mcp_tools: usergroups_me list filters to my groups") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"usergroups.list","responses":[{"ok":true,"usergroups":[
        {"id":"S1","name":"mine","users":["U1","U2"]},
        {"id":"S2","name":"other","users":["U2"]}]}]})");
    WriteCtx w;
    w.store.me = w.store.findUser("U1");
    w.run("usergroups_me", R"({"action":"list"})");
    REQUIRE(pumpUntil([&] { return w.done; }));
    CHECK(resultText(w.out).find("S1,mine") != std::string::npos);
    CHECK(resultText(w.out).find("S2") == std::string::npos);
}

TEST("mcp_tools: usergroups_me join adds me to the group") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"usergroups.users.list","responses":[{"ok":true,"users":["U2"]}]})");
    WriteCtx w;
    w.store.me = w.store.findUser("U1");
    w.run("usergroups_me", R"({"action":"join","usergroup_id":"S1"})");
    REQUIRE(pumpUntil([&] { return w.done; }));
    CHECK_STR(Log().get("usergroups.users.update")["form"]["users"].str(), "U2,U1");
    CHECK(resultText(w.out).find("U2,U1") != std::string::npos);
}

TEST("mcp_tools: usergroups_me join is refused when the write gate is off") {
    WriteCtx w(/*allOn=*/false);
    w.store.me = w.store.findUser("U1");
    w.run("usergroups_me", R"({"action":"join","usergroup_id":"S1"})");
    CHECK(w.done);
    CHECK(w.out.find(R"("isError":true)") != std::string::npos);
}

// ── Hardening: channel resolution, gates, liveness and attachment safety ────

TEST("mcp_tools: a capitalized channel name resolves through the directory") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    WriteCtx w; // the store's channel is "general" ("C1")
    w.run("conversations_history", R"({"channel_id":"General","limit":"50"})");
    REQUIRE(pumpUntil([&] { return w.done; }));
    // "General" starts with G and is otherwise alphanumeric, which used to pass
    // as a raw Slack id and go out verbatim instead of resolving to C1.
    CHECK(w.out.find(R"("isError":true)") == std::string::npos);
    CHECK_STR(Log().get("conversations.history")["form"]["channel"].str(), "C1");
}

TEST("mcp_tools: saved_update enforces the saved-write channel policy") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    WriteCtx allow;
    allow.gates.savedWrite = "C1"; // allowlist
    allow.run("saved_update", R"({"item_id":"C1","ts":"1700000000.000100","mark":"completed"})");
    REQUIRE(pumpUntil([&] { return allow.done; }));
    CHECK(allow.out.find(R"("isError":true)") == std::string::npos);

    WriteCtx outside;
    outside.gates.savedWrite = "C1";
    outside.run("saved_update", R"({"item_id":"C2","ts":"1700000000.000100","mark":"completed"})");
    CHECK(outside.done);
    CHECK(outside.out.find("not allowed") != std::string::npos);
    CHECK(Log().count("saved.update") == 1); // only the allowed one went out

    WriteCtx blocked;
    blocked.gates.savedWrite = "!C2"; // denylist
    blocked.run("saved_update", R"({"item_id":"C2","ts":"1700000000.000100","mark":"completed"})");
    CHECK(blocked.done);
    CHECK(blocked.out.find("not allowed") != std::string::npos);
    blocked.done = false;
    blocked.out.clear();
    blocked.run("saved_update", R"({"item_id":"C1","ts":"1700000000.000100","mark":"completed"})");
    REQUIRE(pumpUntil([&] { return blocked.done; }));
    CHECK(blocked.out.find(R"("isError":true)") == std::string::npos);
    CHECK(Log().count("saved.update") == 2);
}

TEST("mcp_tools: saved_clear_completed needs saved-write on everywhere") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    // Slack's saved.clearCompleted names no channel, so an allowlist cannot
    // scope it: it would clear every completed item workspace-wide.
    WriteCtx allow;
    allow.gates.savedWrite = "C1";
    allow.run("saved_clear_completed", "{}");
    CHECK(allow.done);
    CHECK(allow.out.find(R"("isError":true)") != std::string::npos);
    CHECK(allow.out.find("saved-write policy on everywhere") != std::string::npos);

    WriteCtx deny; // a denylist is just as unscoped
    deny.gates.savedWrite = "!C3";
    deny.run("saved_clear_completed", "{}");
    CHECK(deny.done);
    CHECK(deny.out.find("saved-write policy on everywhere") != std::string::npos);
    CHECK(Log().count("saved.clearCompleted") == 0); // nothing went out
}

TEST("mcp_tools: conversations_search_messages rejects a bad cursor") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    WriteCtx w;
    w.run("conversations_search_messages", R"({"search_query":"deploy","cursor":"notbase64!"})");
    CHECK(w.done);
    CHECK(w.out.find(R"("isError":true)") != std::string::npos);
    CHECK(w.out.find("invalid cursor: notbase64!") != std::string::npos);
    CHECK(Log().count("search.messages") == 0); // nothing went out
}

TEST("mcp_tools: attachment_get_data writes to a private cache path by default") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    const std::string url = server() + "/files-pri/T1-F1/file.txt";
    ctl("POST",
        "/_ctl/script",
        R"({"method":"files.info","responses":[{"ok":true,"file":{"id":"F1",
        "name":"../../evil.txt","mimetype":"text/plain","filetype":"txt",
        "url_private":")" +
            url + R"("}}]})");
    WriteCtx w; // delivery omitted: file is the default
    w.run("attachment_get_data", R"({"file_id":"F1"})");
    REQUIRE(pumpUntil([&] { return w.done; }));
    CHECK(w.out.find(R"("isError":true)") == std::string::npos);
    const std::string text = resultText(w.out);
    CHECK(text.find(R"("data_base64":)") == std::string::npos);
    CHECK(text.find(R"("path":)") != std::string::npos);
    CHECK(text.find(R"("name":"../../evil.txt")") != std::string::npos);
    CHECK(text.find(R"("mimetype":"text/plain")") != std::string::npos);

    json::Document d;
    REQUIRE(d.parse(text));
    const std::string path(d.root()["path"].str());
    CHECK(path.find("/msga/mcp-downloads/") != std::string::npos);
    CHECK_STR(std::string(file::baseName(path)), "evil.txt"); // traversal stripped
    CHECK(path.find("..") == std::string::npos);

#ifndef _WIN32
    struct stat st{};
    REQUIRE(::lstat(path.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);
    const std::string dir(file::dirName(path));
    REQUIRE(::lstat(dir.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0700);
    const std::string root(file::dirName(dir));
    REQUIRE(::lstat(root.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0700);
#endif

    std::string bytes;
    REQUIRE(file::readAll(path, &bytes));
    CHECK_STR(bytes, "bytes of file.txt"); // the fake's plain-file body
    removeTempAttachment(path);
}

TEST("mcp_tools: attachment_get_data sanitizes edge-case filenames and sweeps old files") {
    if (!haveServer())
        return;
    const std::string url = server() + "/files-pri/T1-F1/file.txt";
    auto downloadNamed    = [&](const std::string &jsonName) -> std::string {
        ctl("POST", "/_ctl/reset");
        ctl("POST",
            "/_ctl/script",
            R"({"method":"files.info","responses":[{"ok":true,"file":{"id":"F1",
            "name":)" +
                jsonName + R"(,"mimetype":"text/plain","filetype":"txt",
            "url_private":")" +
                url + R"("}}]})");
        WriteCtx w;
        w.run("attachment_get_data", R"({"file_id":"F1"})");
        const bool ok = pumpUntil([&] { return w.done; });
        CHECK(ok);
        if (!ok)
            return {};
        CHECK(w.out.find(R"("isError":true)") == std::string::npos);
        return attachmentPath(w.out);
    };

    for (const char *bad : {R"("")", R"(".")", R"("..")"}) {
        const std::string p = downloadNamed(bad);
        CHECK_STR(std::string(file::baseName(p)), "file");
        removeTempAttachment(p);
    }

    {
        const std::string p = downloadNamed(R"("a\u0000b:stream.txt.")");
        CHECK_STR(std::string(file::baseName(p)), "a_b_stream.txt");
        removeTempAttachment(p);
    }
    {
        const std::string p = downloadNamed(R"("CON.txt")");
        CHECK_STR(std::string(file::baseName(p)), "_CON.txt");
        removeTempAttachment(p);
    }
    {
        const std::string longName = "\"" + std::string(240, 'x') + ".txt\"";
        const std::string p        = downloadNamed(longName);
        const std::string base(file::baseName(p));
        CHECK(base.size() <= 180);
        CHECK(base.size() >= 4 && base.substr(base.size() - 4) == ".txt");
        removeTempAttachment(p);
    }

    // sweepAttachmentDownloads with maxAgeSecs=0 drops existing entries.
    const std::string kept = downloadNamed(R"("sweep.txt")");
    CHECK(mcpDownloadCount() >= 1);
    mcp::tools::sweepAttachmentDownloads(app(), 0);
    CHECK(mcpDownloadCount() == 0);
    CHECK_FALSE(file::exists(kept));
}

TEST("mcp_tools: attachment_get_data rejects unknown or non-string delivery") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    WriteCtx w;
    w.run("attachment_get_data", R"({"file_id":"F1","delivery":"inline"})");
    CHECK(w.done); // refused before any API call
    CHECK(w.out.find(R"("isError":true)") != std::string::npos);
    CHECK(w.out.find("invalid delivery 'inline'") != std::string::npos);
    CHECK(Log().count("files.info") == 0);

    for (const char *nonStr : {R"({"file_id":"F1","delivery":1})",
                               R"({"file_id":"F1","delivery":true})"}) {
        WriteCtx bad;
        bad.run("attachment_get_data", nonStr);
        CHECK(bad.done);
        CHECK(bad.out.find(R"("isError":true)") != std::string::npos);
        CHECK(bad.out.find("delivery must be a string") != std::string::npos);
    }
    CHECK(Log().count("files.info") == 0);
}

TEST("mcp_tools: attachment_get_data cleans up temp dir on failure or cancellation") {
    if (!haveServer())
        return;
    mcp::tools::sweepAttachmentDownloads(app(), 0);
    CHECK(mcpDownloadCount() == 0);

    // Download HTTP error leaves no temp directory.
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"files.info","responses":[{"ok":true,"file":{"id":"FE","name":"err.txt",
        "url_private":")" +
            server() + R"(/_ctl/status/404"}}]})");
    WriteCtx failDl;
    failDl.run("attachment_get_data", R"({"file_id":"FE"})");
    REQUIRE(pumpUntil([&] { return failDl.done; }));
    CHECK(failDl.out.find(R"("isError":true)") != std::string::npos);
    CHECK(mcpDownloadCount() == 0);

    // Cancelled / dead ctx during download leaves no temp directory.
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"files.info","responses":[{"ok":true,"file":{"id":"FC","name":"cancel.txt",
        "url_private":")" +
            server() + R"(/files-pri/T1-F1/file.txt?delay=0.25"}}]})");
    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    model::Store store;
    fillStore(store);
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::Gates      gates = allGates();
    mcp::tools::Ctx ctx;
    ctx.app             = &app();
    ctx.client          = &client;
    ctx.workspace.auth  = &auth;
    ctx.workspace.store = &store;
    ctx.gates           = &gates;
    ctx.cancelled       = cancelled;
    bool called         = false;
    ctx.done            = [&](std::string) { called = true; };
    json::Document d;
    d.parse(R"({"file_id":"FC"})");
    mcp::tools::call(ctx, "attachment_get_data", d.root());
    // Wait until the download request has reached fake_slack (while its 250ms
    // delay holds the response open and the pre-allocated temp dir exists).
    REQUIRE(pumpUntil([&] { return Log().count("download") == 1; }));
    CHECK(mcpDownloadCount() == 1);
    cancelled->store(true, std::memory_order_release);
    REQUIRE(pumpUntil([&] { return mcpDownloadCount() == 0; }));
    CHECK_FALSE(called);
}

TEST("mcp_tools: attachment_get_data enforces the attachment channel policy") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    const std::string url = server() + "/files-pri/T1-F1/file.txt";
    const std::string fileIn =
        R"({"ok":true,"file":{"id":"F1","name":"in.txt","channels":["C1"],"url_private":")" + url +
        R"("}})";
    const std::string fileOut =
        R"({"ok":true,"file":{"id":"F2","name":"out.txt","channels":["C2"],"url_private":")" + url +
        R"("}})";
    auto scriptFiles = [&](const std::string &first, const std::string &second) {
        ctl("POST",
            "/_ctl/script",
            R"({"method":"files.info","responses":[)" + first + "," + second + "]}");
    };

    scriptFiles(fileIn, fileOut);
    WriteCtx allow;
    allow.gates.attachment = "C1"; // allowlist: a file in C1 passes, one in C2 does not
    allow.run("attachment_get_data", R"({"file_id":"F1"})");
    REQUIRE(pumpUntil([&] { return allow.done; }));
    CHECK(allow.out.find(R"("isError":true)") == std::string::npos);
    CHECK(resultText(allow.out).find(R"("file_id":"F1")") != std::string::npos);
    removeTempAttachment(attachmentPath(allow.out));

    WriteCtx outside;
    outside.gates.attachment = "C1";
    outside.run("attachment_get_data", R"({"file_id":"F2"})");
    REQUIRE(pumpUntil([&] { return outside.done; }));
    CHECK(outside.out.find(R"("isError":true)") != std::string::npos);
    CHECK(outside.out.find("not in an allowed channel") != std::string::npos);

    scriptFiles(fileOut, fileIn);
    WriteCtx blocked;
    blocked.gates.attachment = "!C2"; // denylist: C2 is refused even though C1 passes
    blocked.run("attachment_get_data", R"({"file_id":"F2"})");
    REQUIRE(pumpUntil([&] { return blocked.done; }));
    CHECK(blocked.out.find("not in an allowed channel") != std::string::npos);
    blocked.done = false;
    blocked.out.clear();
    blocked.run("attachment_get_data", R"({"file_id":"F1"})");
    REQUIRE(pumpUntil([&] { return blocked.done; }));
    CHECK(blocked.out.find(R"("isError":true)") == std::string::npos);
    removeTempAttachment(attachmentPath(blocked.out));
}

TEST("mcp_tools: attachment_get_data refuses a non-Slack download host") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"files.info","responses":[{"ok":true,"file":{"id":"F9","name":"x.txt",
        "url_private":"https://evil.example.com/file.txt"}}]})");
    WriteCtx w; // every gate on
    w.run("attachment_get_data", R"({"file_id":"F9"})");
    REQUIRE(pumpUntil([&] { return w.done; }));
    CHECK(w.out.find(R"("isError":true)") != std::string::npos);
    CHECK(w.out.find("untrusted attachment URL") != std::string::npos);
    CHECK(Log().count("download") == 0); // the credentials never left
}

TEST("mcp_tools: attachment_get_data caps the bytes it actually downloaded") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    // Inflate the fake's request log past the 5 MB cap so /_ctl/log serves a
    // body over it; the metadata below omits size, so only the real byte count
    // can trip the cap.
    {
        net::Client  client(app());
        net::Request req;
        req.method = "POST";
        req.url    = server() + "/api/users.prefs.get";
        req.headers.push_back({"Content-Type", "application/x-www-form-urlencoded"});
        req.body  = "x=" + std::string(5 * 1024 * 1024 + 4096, 'a');
        bool sent = false;
        client.send(std::move(req), [&](net::Response) { sent = true; });
        REQUIRE(pumpUntil([&] { return sent; }));
    }
    const std::string bigFile =
        R"({"ok":true,"file":{"id":"FB","name":"big.bin","url_private":")" + server() +
        R"(/_ctl/log"}})";
    auto scriptBig = [&] {
        ctl("POST", "/_ctl/script", R"({"method":"files.info","responses":[)" + bigFile + "]}");
    };

    mcp::tools::sweepAttachmentDownloads(app(), 0);
    scriptBig();
    WriteCtx fileMode; // the default delivery
    fileMode.run("attachment_get_data", R"({"file_id":"FB"})");
    REQUIRE(pumpUntil([&] { return fileMode.done; }));
    CHECK(fileMode.out.find(R"("isError":true)") != std::string::npos);
    CHECK(fileMode.out.find("byte cap") != std::string::npos);
    CHECK(mcpDownloadCount() == 0); // temp dir cleaned up on cap trip

    scriptBig();
    WriteCtx inlineMode;
    inlineMode.run("attachment_get_data", R"({"file_id":"FB","delivery":"base64"})");
    REQUIRE(pumpUntil([&] { return inlineMode.done; }));
    CHECK(inlineMode.out.find(R"("isError":true)") != std::string::npos);
    CHECK(inlineMode.out.find("byte cap") != std::string::npos);
    ctl("POST", "/_ctl/reset"); // drop the inflated log for the tests after this
}

TEST("mcp_tools: conversations_search_messages rejects an unknown user filter") {
    WriteCtx w; // alice and bob are the only users; no API call should happen
    w.run(
        "conversations_search_messages", R"({"search_query":"deploy","filter_users_from":"nobody"})"
    );
    CHECK(w.done);
    CHECK(w.out.find(R"("isError":true)") != std::string::npos);
    CHECK(w.out.find("unknown user: nobody") != std::string::npos);

    WriteCtx v;
    v.run(
        "conversations_search_messages", R"({"search_query":"deploy","filter_users_with":"@ghost"})"
    );
    CHECK(v.done);
    CHECK(v.out.find(R"("isError":true)") != std::string::npos);
    CHECK(v.out.find("unknown user: @ghost") != std::string::npos);
}

TEST("mcp_tools: API tools fail cleanly when the ctx has no app") {
    model::Store store;
    fillStore(store);
    net::Client client(app());
    slack::Auth auth;
    auth.token  = "xoxc-test";
    auth.cookie = "xoxd-test";
    auth.base   = "http://127.0.0.1:1/api/";
    mcp::tools::Ctx ctx; // no app: the retry timer has nothing to run on
    ctx.client          = &client;
    ctx.workspace.auth  = &auth;
    ctx.workspace.store = &store;
    std::string out;
    bool        done = false;
    ctx.done         = [&](std::string s) {
        out  = std::move(s);
        done = true;
    };
    struct Case {
        const char *name, *args;
    };
    for (const Case &c :
         {Case{"conversations_unreads", "{}"},
          Case{"saved_list", "{}"},
          Case{"attachment_get_data", R"({"file_id":"F1"})"}}) {
        out.clear();
        done = false;
        json::Document d;
        d.parse(c.args);
        mcp::tools::call(ctx, c.name, d.root());
        CHECK(done);
        CHECK(out.find(R"("isError":true)") != std::string::npos);
        CHECK(out.find("live Slack session") != std::string::npos);
    }
}

TEST("mcp_tools: message tools support fields projection and compact preset") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    ctl("POST",
        "/_ctl/script",
        R"({"method":"conversations.history","responses":[
        {"ok":true,"messages":[{"ts":"1700000000.000100","user":"U1","text":"hi <@U1>",
          "reactions":[{"name":"thumbsup","count":2}]}],
         "response_metadata":{"next_cursor":"n1"}},
        {"ok":true,"messages":[{"ts":"1700000000.000200","user":"U1","text":"second"}],
         "response_metadata":{"next_cursor":"n2"}},
        {"ok":true,"messages":[{"ts":"1700000000.000300","subtype":"channel_join","text":"joined"}],
         "response_metadata":{"next_cursor":"n3"}}]})");

    model::Store store;
    fillStore(store);
    store.workspaceUrl = "https://acme.slack.com";
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app              = &app();
    ctx.client           = &client;
    ctx.workspace.auth   = &auth;
    ctx.workspace.store  = &store;
    ctx.workspace.teamId = "T1";

    auto callAsync = [&](const char *tool, const char *args) -> std::string {
        std::string out;
        bool        done = false;
        ctx.done         = [&](std::string s) {
            out  = std::move(s);
            done = true;
        };
        json::Document d;
        d.parse(args);
        mcp::tools::call(ctx, tool, d.root());
        const bool ok = pumpUntil([&] { return done; });
        CHECK(ok);
        return ok ? out : std::string();
    };

    // 1. fields="compact" omits permalink and duplicate columns, keeps cursor.
    const std::string compactOut =
        resultText(callAsync("conversations_history", R"({"channel_id":"C1","fields":"compact"})"));
    CHECK(compactOut.find(
              "msgID,userID,userUser,ThreadTs,text,time,reactions,botName,attachmentIDs,cursor"
          ) == 0);
    CHECK(compactOut.find("https://acme.slack.com") == std::string::npos);
    CHECK(compactOut.find("Alice A") == std::string::npos);
    CHECK(compactOut.find("thumbsup:2") != std::string::npos);
    CHECK(compactOut.find(",n1") != std::string::npos);

    // 2. Custom field subset automatically appends cursor when next_cursor is present.
    const std::string customOut = resultText(
        callAsync("conversations_history", R"({"channel_id":"C1","fields":"msgID,userUser,text"})")
    );
    CHECK(customOut.find("msgID,userUser,text,cursor\n") == 0);
    CHECK(customOut.find("1700000000.000200,alice,second,n2") != std::string::npos);

    // 3. All-activity page with fields + next_cursor still delivers the cursor.
    const std::string activityOut = resultText(
        callAsync("conversations_history", R"({"channel_id":"C1","fields":"msgID,text"})")
    );
    CHECK(activityOut.find("msgID,text,cursor\n,,n3") != std::string::npos);

    // 4. conversations_search_messages rejects bad fields before any Slack call.
    const std::string badOut = callAsync(
        "conversations_search_messages", R"({"search_query":"hi","fields":"msgID,bogus"})"
    );
    CHECK(badOut.find(R"("isError":true)") != std::string::npos);
    CHECK(badOut.find("invalid field 'bogus'") != std::string::npos);
    CHECK(Log().count("search.messages") == 0);
}

TEST("mcp_tools: channels_list and channels_me respect include_purpose=false") {
    if (!haveServer())
        return;
    ctl("POST", "/_ctl/reset");
    model::Store store;
    fillStore(store);
    net::Client     client(app());
    slack::Auth     auth = sessionAuth();
    mcp::tools::Ctx ctx;
    ctx.app             = &app();
    ctx.client          = &client;
    ctx.workspace.auth  = &auth;
    ctx.workspace.store = &store;

    auto callSync = [&](const char *tool, const char *args) {
        std::string out;
        bool        done = false;
        ctx.done         = [&](std::string s) {
            out  = std::move(s);
            done = true;
        };
        json::Document d;
        d.parse(args);
        mcp::tools::call(ctx, tool, d.root());
        CHECK(done); // include_purpose=false completes synchronously
        return out;
    };

    const std::string listCsv = resultText(
        callSync("channels_list", R"({"channel_types":"public_channel","include_purpose":false})")
    );
    CHECK(listCsv.find("C1,#general,deploy,,10,") != std::string::npos);
    CHECK(Log().count("conversations.info") == 0);

    const std::string meCsv =
        resultText(callSync("channels_me", R"({"include_purpose":false})"));
    CHECK(meCsv.find("C1,#general,deploy,,10,") != std::string::npos);
    CHECK(Log().count("conversations.info") == 0);

    const std::string conflict = callSync(
        "channels_list",
        R"({"channel_types":"public_channel","query":"x","query_targets":"purpose","include_purpose":false})"
    );
    CHECK(conflict.find(R"("isError":true)") != std::string::npos);
    CHECK(conflict.find("include_purpose cannot be false") != std::string::npos);

    const std::string nonBool = callSync(
        "channels_list", R"({"channel_types":"public_channel","include_purpose":"false"})"
    );
    CHECK(nonBool.find(R"("isError":true)") != std::string::npos);
    CHECK(nonBool.find("include_purpose must be a boolean") != std::string::npos);
}

