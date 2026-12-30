// Mattermost: Markdown posts ↔ the Store's mrkdwn, server addresses, the
// workspace record.
#include "app/cache/workspace_cache.h"
#include "app/mattermost/api.h"
#include "app/mattermost/backend.h"
#include "app/mattermost/convert.h"
#include "app/mattermost/session.h"
#include "app/mattermost/status_poll.h"
#include "app/mrkdwn/mrkdwn.h"
#include "app/model/store.h"
#include "base/file.h"
#include "base/json.h"
#include "base/str.h"
#include "base/time.h"
#include "plat/plat.h"
#include "support/test.h"
#ifdef MSGA_MM_FAKE_SERVER
#include "support/fake_llm_server.h"
#endif

#include <chrono>
#include <cstdio>
#include <memory>

namespace {

// One user (alice = U1) and one channel (off-topic = C1).
mattermost::Names names() {
    mattermost::Names n;
    n.userId  = [](std::string_view u) { return u == "alice" ? std::string("U1") : ""; };
    n.channel = [](std::string_view s) {
        return s == "off-topic" ? std::string("C1|off-topic") : "";
    };
    n.username    = [](std::string_view id) { return id == "U1" ? std::string("alice") : ""; };
    n.channelSlug = [](std::string_view id) { return id == "C1" ? std::string("off-topic") : ""; };
    return n;
}

std::string in(std::string_view md) {
    return mattermost::toMrkdwn(md, names());
}
std::string out(std::string_view mrk) {
    return mattermost::toMarkdown(mrk, names());
}

} // namespace

TEST("toMrkdwn: emphasis, strike, links") {
    CHECK_STR(in("**bold** and _it_"), "*bold* and _it_");
    CHECK_STR(in("~~gone~~"), "~gone~");
    CHECK_STR(in("[site](https://example.com)"), "<https://example.com|site>");
    CHECK_STR(in("a < b & c"), "a &lt; b &amp; c");
}

TEST("toMrkdwn: mentions and channel links") {
    CHECK_STR(in("hi @alice."), "hi <@U1>.");
    CHECK_STR(in("@here @channel @all"), "<!here> <!channel> <!everyone>");
    CHECK_STR(in("see ~off-topic"), "see <#C1|off-topic>");
    CHECK_STR(in("@nobody stays"), "@nobody stays");
    CHECK_STR(in("mail a@alice.com"), "mail a@alice.com"); // not after a word
}

TEST("toMrkdwn: nothing inside code") {
    CHECK_STR(in("`@alice`"), "`@alice`");
    CHECK_STR(in("```\n@alice ~off-topic\n```"), "```\n@alice &#126;off-topic\n```");
}

TEST("toMarkdown: the composer's mrkdwn back to Markdown") {
    CHECK_STR(out("*bold* _it_ ~gone~ `code`"), "**bold** _it_ ~~gone~~ `code`");
    CHECK_STR(out("<https://example.com|site>"), "[site](https://example.com)");
    CHECK_STR(out("https://example.com"), "https://example.com");
    CHECK_STR(out("hey <@U1> in <#C1|off-topic>"), "hey @alice in ~off-topic");
    CHECK_STR(out("<!here> <!channel>"), "@here @channel");
    CHECK_STR(out("a &lt; b &amp; c"), "a < b & c");
    CHECK_STR(out("```\nx = 1\n```"), "```\nx = 1\n```");
}

TEST("toMarkdown: quotes and fences keep their lines") {
    CHECK_STR(out("hello\n&gt; quoted"), "hello\n> quoted");
    CHECK_STR(out("&gt; one\n&gt; two"), "> one\n> two");
    CHECK_STR(out("```x``` more"), "```\nx\n```\n more");
}

TEST("toMrkdwn: a strikethrough is no channel link") {
    CHECK_STR(in("~~off-topic~~"), "~off-topic~");
}

TEST("emoji: Mattermost's skin tones both ways") {
    CHECK_STR(mattermost::emojiToMsga("+1_light_skin_tone"), "+1::skin-tone-2");
    CHECK_STR(mattermost::emojiToMsga("wave_medium_light_skin_tone"), "wave::skin-tone-3");
    CHECK_STR(mattermost::emojiToMsga("wave_medium_skin_tone"), "wave::skin-tone-4");
    CHECK_STR(mattermost::emojiToMsga("wave_medium_dark_skin_tone"), "wave::skin-tone-5");
    CHECK_STR(mattermost::emojiToMsga("ok_hand_dark_skin_tone"), "ok_hand::skin-tone-6");
    CHECK_STR(mattermost::emojiToMsga("smile"), "smile");
    CHECK_STR(mattermost::emojiToMattermost("+1::skin-tone-2"), "+1_light_skin_tone");
    CHECK_STR(mattermost::emojiToMattermost("wave::skin-tone-5"), "wave_medium_dark_skin_tone");
    CHECK_STR(mattermost::emojiToMattermost("smile"), "smile");
    CHECK_STR(in("nice :+1_light_skin_tone:"), "nice :+1::skin-tone-2:");
    CHECK_STR(out("nice :+1::skin-tone-2:"), "nice :+1_light_skin_tone:");
}

TEST("toMrkdwn: Markdown's backslash escapes are literal characters") {
    // What the server posts for "/shrug hello".
    CHECK_STR(
        in("hello \xC2\xAF\\\\\\_(\xE3\x83\x84)\\_/\xC2\xAF"),
        "hello \xC2\xAF&#92;&#95;(\xE3\x83\x84)&#95;/\xC2\xAF"
    );
    CHECK_STR(in("\\*not bold\\*"), "&#42;not bold&#42;");
    CHECK_STR(in("`a\\_b`"), "`a\\_b`"); // code keeps its backslashes
}

TEST("toMarkdown: round trip of what the composer sends") {
    const std::string md = "Sent with **bold** and _italic_ to @alice in ~off-topic";
    CHECK_STR(out(in(md)), md);
}

TEST("status poll: open DMs' peers, the open chat's recent writers, me") {
    model::Store s;
    auto         user = [&](const char *id) {
        model::User u;
        u.id = id;
        return s.addUser(std::move(u));
    };
    const model::UserRef me = user("U1"), ann = user("U2"), bob = user("U3"), cy = user("U4"),
                         dee = user("U5"), nobody = s.addUser({}); // no id: not asked
    s.me      = me;
    auto conv = [&](const char *id, model::ConvKind k, model::UserRef peer, bool open) {
        model::Conversation c;
        c.id     = id;
        c.kind   = k;
        c.dmUser = peer;
        c.member = open;
        return s.addConversation(std::move(c));
    };
    conv("d1", model::ConvKind::Dm, ann, true);
    conv("d2", model::ConvKind::Dm, bob, false); // closed: not in the sidebar
    const model::ConvRef        ch = conv("c1", model::ConvKind::Channel, model::kNoUser, true);
    std::vector<model::Message> page;
    for (auto [ts, u] : {std::pair{1.0, dee}, {2.0, cy}, {3.0, me}, {4.0, ann}, {5.0, nobody}}) {
        model::Message m;
        m.ts   = model::Ts(ts);
        m.user = u;
        page.push_back(std::move(m));
    }
    s.addPage(ch, std::move(page));
    using mattermost::statusPollUsers;
    // Every writer, oldest first, after the DM peers; ann once, me last.
    CHECK((statusPollUsers(s, ch, 30) == std::vector<model::UserRef>{ann, dee, cy, me}));
    // Only the latest few count.
    CHECK((statusPollUsers(s, ch, 3) == std::vector<model::UserRef>{ann, me}));
    CHECK((statusPollUsers(s, ch, 4) == std::vector<model::UserRef>{ann, cy, me}));
    // Nothing open: DMs and me.
    CHECK((statusPollUsers(s, model::kNoConv, 30) == std::vector<model::UserRef>{ann, me}));
}

TEST("normalizeServer: addresses and pasted pages") {
    using mattermost::normalizeServer;
    CHECK_STR(normalizeServer("chat.example.com"), "https://chat.example.com");
    CHECK_STR(normalizeServer("http://127.0.0.1:8065/"), "http://127.0.0.1:8065");
    CHECK_STR(
        normalizeServer("https://chat.example.com/acme/channels/town-square"),
        "https://chat.example.com"
    );
    CHECK_STR(normalizeServer("https://example.com/mm/acme/pl/abc"), "https://example.com/mm");
    CHECK_STR(normalizeServer("https://example.com/mm"), "https://example.com/mm");
    CHECK_STR(normalizeServer("https://chat.example.com/login"), "https://chat.example.com");
    CHECK_STR(normalizeServer("  "), "");
    CHECK_STR(normalizeServer("ftp://x"), "");
}

TEST("credentials: the record round trip") {
    mattermost::Credentials c;
    c.server                      = "https://chat.example.com";
    c.token                       = "tok";
    c.userId                      = "U1";
    c.teamId                      = "T1";
    c.teamName                    = "Acme";
    const auth::WorkspaceRecord r = mattermost::toRecord(c);
    CHECK_STR(r.key(), "mattermost:T1");
    CHECK_STR(r.displayName, "Acme");
    const mattermost::Credentials back = mattermost::fromRecord(r);
    CHECK_STR(back.server, c.server);
    CHECK_STR(back.token, c.token);
    CHECK_STR(back.userId, c.userId);
    CHECK_STR(back.teamId, c.teamId);
}

#ifdef MSGA_MM_FAKE_SERVER
// The backend's connect against the fake server (tests/support/fake_llm.py,
// which answers any scripted path): the whole channel list goes into the
// Store with one Roster emit, not one per channel (each a sidebar rebuild).
namespace {

plat::App &app() {
    static std::unique_ptr<plat::App> a = plat::App::create();
    return *a;
}

template <class F>
bool pumpUntil(F done, int ms = 10000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!done()) {
        if (std::chrono::steady_clock::now() > end)
            return false;
        app().pump(10);
    }
    return true;
}

// One scripted answer for a path: `json` (an object or an array) as the body.
void answer(const std::string &path, const std::string &json) {
    json::Writer w;
    w.beginArray();
    w.beginObject();
    w.key("__raw").value(json);
    w.endObject();
    w.endArray();
    fakellm::script(app(), path.c_str(), w.take().c_str());
}

} // namespace

TEST("backend: connect adds every channel with one Roster emit") {
    const std::string &base = fakellm::server();
    if (base.empty()) {
        std::printf("skip: no python3 for the fake server\n");
        return;
    }
    fakellm::ctl(app(), "POST", "/_ctl/reset");
    constexpr int kChannels = 300;
    std::string   chans = "[", members = "[";
    for (int i = 0; i < kChannels; ++i) {
        const std::string n = str::number(i);
        chans += str::concat(
            {R"({"id":"c)",
             n,
             R"(","type":"O","team_id":"T1","name":"chan-)",
             n,
             R"(","display_name":"Chan )",
             n,
             R"(","delete_at":0,"total_msg_count":5},)"}
        );
        members += str::concat(
            {i ? "," : "",
             R"({"channel_id":"c)",
             n,
             R"(","user_id":"U1","msg_count":3,"mention_count":0,"last_viewed_at":0})"}
        );
    }
    // A channel of another team and a deleted one are left out.
    chans += R"({"id":"x1","type":"O","team_id":"T2","name":"other","delete_at":0},)"
             R"({"id":"x2","type":"O","team_id":"T1","name":"gone","delete_at":5}])";
    members += ']';
    answer("/api/v4/users/me", R"({"id":"U1","username":"me"})");
    answer("/api/v4/teams/T1", R"({"id":"T1","name":"team","display_name":"Team"})");
    answer("/api/v4/users/me/teams/T1/channels", chans);
    answer("/api/v4/users/me/teams/T1/channels/members", members);
    answer("/api/v4/users/me/preferences", "[]");

    model::Store            store;
    net::Client             client(app());
    mattermost::Credentials creds;
    creds.server = base;
    creds.token  = "tok";
    creds.userId = "U1";
    creds.teamId = "T1";
    int rosters  = 0;
    store.observe(model::Store::kAnyConv, [&](const model::Change &c) {
        rosters += c.kind == model::ChangeKind::Roster;
    });
    mattermost::Backend b(store, app(), client, creds);
    bool                done = false, ok = false;
    b.connect([&](bool success, const std::string &) {
        done = true;
        ok   = success;
    });
    REQUIRE(pumpUntil([&] { return done; }));
    CHECK(ok);
    CHECK(store.conversationCount() == size_t(kChannels));
    CHECK(rosters == 1);
    CHECK_STR(store.workspaceName, "Team");
    const model::ConvRef c7 = store.findConversation("c7");
    REQUIRE(c7 != model::kNoConv);
    CHECK_STR(store.conversation(c7).name, "Chan 7");
    CHECK(store.findConversation("x1") == model::kNoConv);
    CHECK(store.findConversation("x2") == model::kNoConv);
}

// The team's picture: its image URL (with the update time) when it has one,
// none when it has not (a removed one's cached copy dropped).
TEST("backend: connect gives the team's picture as the workspace icon") {
    const std::string &base = fakellm::server();
    if (base.empty()) {
        std::printf("skip: no python3 for the fake server\n");
        return;
    }
    for (const bool hasIcon : {true, false}) {
        fakellm::ctl(app(), "POST", "/_ctl/reset");
        answer("/api/v4/users/me", R"({"id":"U1","username":"me"})");
        answer(
            "/api/v4/teams/T1",
            hasIcon
                ? R"({"id":"T1","name":"team","display_name":"Team","last_team_icon_update":1234})"
                : R"({"id":"T1","name":"team","display_name":"Team","last_team_icon_update":0})"
        );
        answer("/api/v4/users/me/teams/T1/channels", "[]");
        answer("/api/v4/users/me/teams/T1/channels/members", "[]");
        answer("/api/v4/users/me/preferences", "[]");

        model::Store            store;
        net::Client             client(app());
        mattermost::Credentials creds;
        creds.server = base;
        creds.token  = "tok";
        creds.userId = "U1";
        creds.teamId = "T1";

        store.workspaceIcon = "/cache/old-picture.img"; // shown before connecting
        mattermost::Backend b(store, app(), client, creds);
        bool                done = false, ok = false;
        b.connect([&](bool success, const std::string &) {
            done = true;
            ok   = success;
        });
        REQUIRE(pumpUntil([&] { return done; }));
        CHECK(ok);
        if (hasIcon) {
            CHECK_STR(store.workspaceIcon, base + "/api/v4/teams/T1/image?_=1234");
            CHECK(b.ownsUrl(store.workspaceIcon)); // fetched with the server's token
        } else {
            CHECK(store.workspaceIcon.empty());
        }
    }
}

// ── The disk cache ──────────────────────────────────────────────────────────
// Roster, users and emoji are kept (app/cache/workspace_cache.h), messages
// not; a /users list under a day old stands in at the next start, as Slack's
// users.list does, and so does the emoji list.
namespace {

constexpr const char *kKey = "mattermost:T1";

// The boot a server answers: two channels (town-square, random), a DM with
// alice, alice and bob, one custom emoji. `channels`: the channel list,
// `emoji`: the custom emoji list.
void scriptBoot(
    const std::string &channels = {},
    const std::string &prefs    = "[]",
    const std::string &emoji    = R"([{"id":"e1","name":"party"}])",
    const std::string &me       = R"({"id":"U1","username":"me"})",
    const std::string &users    = {}
) {
    fakellm::ctl(app(), "POST", "/_ctl/reset");
    answer("/api/v4/users/me", me);
    answer("/api/v4/teams/T1", R"({"id":"T1","name":"team","display_name":"Team"})");
    answer(
        "/api/v4/users/me/teams/T1/channels",
        !channels.empty()
            ? channels
            : R"([{"id":"c1","type":"O","team_id":"T1","name":"town-square","display_name":"Town Square","delete_at":0},
                  {"id":"c2","type":"O","team_id":"T1","name":"random","display_name":"Random","delete_at":0},
                  {"id":"d1","type":"D","team_id":"","name":"U1__U2","delete_at":0}])"
    );
    answer(
        "/api/v4/users/me/teams/T1/channels/members",
        R"([{"channel_id":"c1","user_id":"U1","last_viewed_at":0},
            {"channel_id":"c2","user_id":"U1","last_viewed_at":0},
            {"channel_id":"d1","user_id":"U1","last_viewed_at":0}])"
    );
    answer("/api/v4/users/me/preferences", prefs);
    answer(
        "/api/v4/users",
        !users.empty() ? users
                       : R"([{"id":"U1","username":"me","first_name":"Me","last_name":"Myself"},
            {"id":"U2","username":"alice","first_name":"Alice","last_name":"Doe"},
            {"id":"U3","username":"bob","first_name":"Bob","last_name":"Roe"}])"
    );
    answer("/api/v4/emoji", emoji);
    answer(
        "/api/v4/users/status/ids",
        R"([{"user_id":"U2","status":"online"},{"user_id":"U3","status":"offline"}])"
    );
}

int requests(const char *method, const char *path) {
    json::Document d;
    d.parse(fakellm::ctl(app(), "GET", "/_ctl/log").body, nullptr);
    int n = 0;
    for (json::Value r : d.root())
        n += r["method"].str() == method && r["path"].str() == path;
    return n;
}

struct MmEnv {
    model::Store                         store;
    net::Client                          client{app()};
    std::unique_ptr<mattermost::Backend> be;
    bool                                 warm = false;
    MmEnv() {
        mattermost::Credentials creds;
        creds.server = fakellm::server();
        creds.token  = "tok";
        creds.userId = "U1";
        creds.teamId = "T1";
        be           = std::make_unique<mattermost::Backend>(store, app(), client, creds);
        warm         = be->openCache(cache::WorkspaceCache::dirFor(app(), kKey));
    }
    ~MmEnv() { be.reset(); } // the last write happens here
    bool connect() {
        bool called = false, ok = false;
        be->connect([&](bool o, const std::string &) {
            called = true;
            ok     = o;
        });
        return pumpUntil([&] { return called; }) && ok;
    }
    model::UserRef user(const char *id) const { return store.findUser(id); }
};

// A cold start that connected and got the users, their statuses and the
// emoji, then quit.
void coldStart() {
    cache::WorkspaceCache::remove(app(), kKey);
    scriptBoot();
    MmEnv e;
    REQUIRE(!e.warm);
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] {
        const model::UserRef a = e.user("U2");
        return a != model::kNoUser && !e.store.user(a).placeholder && e.store.user(a).active &&
               !e.store.emojiFor("party").image.empty();
    }));
}

// meta.json's "x" member `key`, set to `secs`: a stamp from long ago.
void ageStamp(const char *key, int64_t secs) {
    const std::string path = file::join(cache::WorkspaceCache::dirFor(app(), kKey), "meta.json");
    std::string       text;
    REQUIRE(file::readAll(path, &text));
    const std::string k  = str::concat({"\"", key, "\":"});
    const size_t      at = text.find(k);
    REQUIRE(at != std::string::npos);
    const size_t from = at + k.size();
    size_t       to   = from;
    while (to < text.size() && (std::isdigit(uint8_t(text[to])) || text[to] == '-'))
        ++to;
    text.replace(from, to - from, str::number(secs));
    REQUIRE(file::writeAtomic(path, text));
}

bool haveMmServer() {
    if (!fakellm::server().empty())
        return true;
    std::printf("skip: no python3 for the fake server\n");
    return false;
}

// The last users/status/ids request's ids.
std::vector<std::string> lastStatusIds() {
    json::Document d;
    d.parse(fakellm::ctl(app(), "GET", "/_ctl/log").body, nullptr);
    std::string body;
    for (json::Value r : d.root())
        if (r["method"].str() == "POST" && r["path"].str() == "/api/v4/users/status/ids")
            body = std::string(r["body"].str());
    json::Document           ids;
    std::vector<std::string> out;
    if (ids.parse(std::move(body), nullptr))
        for (json::Value v : ids.root())
            out.emplace_back(v.str());
    return out;
}

} // namespace

TEST("mattermost statuses: others' come by the minute's poll, not the socket") {
    if (!haveMmServer())
        return;
    cache::WorkspaceCache::remove(app(), kKey);
    scriptBoot();
    MmEnv e;
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.user(e.user("U2")).active; }));
    // alice (the open DM) went away; the poll asks for her and me only
    // (bob: no DM, nothing written).
    answer("/api/v4/users/status/ids", R"([{"user_id":"U2","status":"away"}])");
    int emits = 0;
    e.store.observe(model::Store::kAnyConv, [&](const model::Change &c) {
        emits += c.kind == model::ChangeKind::Users;
    });
    e.be->pollStatusesForTest();
    REQUIRE(pumpUntil([&] { return !e.store.user(e.user("U2")).active; }));
    CHECK((lastStatusIds() == std::vector<std::string>{"U2", "U1"}));
    CHECK(emits == 1);
    // The same answer again: nothing changed, nothing repaints.
    answer("/api/v4/users/status/ids", R"([{"user_id":"U2","status":"away"}])");
    const int before = requests("POST", "/api/v4/users/status/ids");
    e.be->pollStatusesForTest();
    REQUIRE(pumpUntil([&] { return requests("POST", "/api/v4/users/status/ids") == before + 1; }));
    app().pump(50);
    CHECK(emits == 1);
    cache::WorkspaceCache::remove(app(), kKey);
}

TEST("mattermost statuses: my own by the poll shows, and whether I set it by hand") {
    if (!haveMmServer())
        return;
    cache::WorkspaceCache::remove(app(), kKey);
    scriptBoot();
    answer("/api/v4/users/me/status", R"({"status":"away","manual":false})");
    MmEnv e;
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.be->selfPresence().loaded; }));
    // Away to offline by hand elsewhere: my dot stays grey, the poll comes
    // before the socket's status_change, and users/me/status says "by hand".
    answer("/api/v4/users/status/ids", R"([{"user_id":"U1","status":"offline"}])");
    answer("/api/v4/users/me/status", R"({"status":"offline","manual":true})");
    int emits = 0;
    e.store.observe(model::Store::kAnyConv, [&](const model::Change &c) {
        emits += c.kind == model::ChangeKind::Users;
    });
    e.be->pollStatusesForTest();
    REQUIRE(pumpUntil([&] { return e.be->selfPresence().manualAway; }));
    CHECK(!e.be->selfPresence().online);
    CHECK(emits >= 1);
    cache::WorkspaceCache::remove(app(), kKey);
}

TEST("mattermost statuses: a connect asks for everyone's in one request") {
    if (!haveMmServer())
        return;
    cache::WorkspaceCache::remove(app(), kKey);
    // More users than a poll's batch (kStatusBatch), in one page.
    std::string users = R"([{"id":"U1","username":"me"})";
    for (int i = 0; i < 250; ++i)
        users += str::concat(
            {R"(,{"id":"X)", str::number(i), R"(","username":"u)", str::number(i), "\"}"}
        );
    scriptBoot(
        {}, "[]", R"([{"id":"e1","name":"party"}])", R"({"id":"U1","username":"me"})", users + "]"
    );
    MmEnv e;
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return requests("POST", "/api/v4/users/status/ids") >= 1; }));
    app().pump(100);
    CHECK(requests("POST", "/api/v4/users/status/ids") == 1);
    CHECK(lastStatusIds().size() == 252); // and alice, the DM's peer
    cache::WorkspaceCache::remove(app(), kKey);
}

TEST("mattermost statuses: none polled where the server turned them off") {
    if (!haveMmServer())
        return;
    cache::WorkspaceCache::remove(app(), kKey);
    scriptBoot();
    answer("/api/v4/config/client", R"({"EnableUserStatuses":"false"})");
    MmEnv e;
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return requests("POST", "/api/v4/users/status/ids") == 1; }));
    e.be->pollStatusesForTest();
    app().pump(100);
    CHECK(requests("POST", "/api/v4/users/status/ids") == 1);
    cache::WorkspaceCache::remove(app(), kKey);
}

namespace {

// Two teams of one account on the fake server, the way Accounts runs them:
// each its own Store and backend, one Session (Session::forAccount).
struct TwoTeams {
    std::vector<std::weak_ptr<mattermost::Session>> pool;
    net::Client                                     client{app()};
    model::Store                                    s1, s2;
    std::unique_ptr<mattermost::Backend>            b1, b2;
    TwoTeams() {
        b1 = make(s1, "T1");
        b2 = make(s2, "T2");
    }
    ~TwoTeams() {
        b2.reset();
        b1.reset();
    }
    std::unique_ptr<mattermost::Backend> make(model::Store &st, const char *team) {
        mattermost::Credentials c;
        c.server = fakellm::server();
        c.token  = "tok";
        c.userId = "U1";
        c.teamId = team;
        return std::make_unique<mattermost::Backend>(
            st, app(), client, c, mattermost::Session::forAccount(pool, app(), client, c)
        );
    }
    static bool connect(mattermost::Backend &be) {
        bool called = false, ok = false;
        be.connect([&](bool o, const std::string &) {
            called = true;
            ok     = o;
        });
        return pumpUntil([&] { return called; }) && ok;
    }
    // Team 1 (scriptBoot's), then team 2: its own channel and the same DM.
    bool connectBoth() {
        scriptBoot();
        if (!connect(*b1) || !pumpUntil([&] { return requests("GET", "/api/v4/emoji") >= 1; }))
            return false;
        app().pump(50);
        answer("/api/v4/users/me", R"({"id":"U1","username":"me"})");
        answer("/api/v4/teams/T2", R"({"id":"T2","name":"two","display_name":"Two"})");
        answer(
            "/api/v4/users/me/teams/T2/channels",
            R"([{"id":"c9","type":"O","team_id":"T2","name":"lobby","display_name":"Lobby","delete_at":0},
                {"id":"d1","type":"D","team_id":"","name":"U1__U2","delete_at":0}])"
        );
        answer(
            "/api/v4/users/me/teams/T2/channels/members",
            R"([{"channel_id":"c9","user_id":"U1","last_viewed_at":0},
                {"channel_id":"d1","user_id":"U1","last_viewed_at":0}])"
        );
        answer("/api/v4/users/me/preferences", "[]");
        answer(
            "/api/v4/users",
            R"([{"id":"U1","username":"me"},{"id":"U2","username":"alice","first_name":"Alice"}])"
        );
        answer("/api/v4/emoji", "[]");
        answer("/api/v4/users/status/ids", R"([{"user_id":"U2","status":"online"}])");
        return connect(*b2) && pumpUntil([&] { return s2.user(s2.findUser("U2")).active; });
    }
};

std::string posted(const char *id, const char *channel, const char *type, const char *text) {
    json::Writer p;
    p.beginObject();
    p.key("id").value(id);
    p.key("channel_id").value(channel);
    p.key("user_id").value("U2");
    p.key("message").value(text);
    p.key("create_at").value(int64_t(base::nowMicros() / 1000));
    p.endObject();
    json::Writer w;
    w.beginObject();
    w.key("event").value("posted");
    w.key("data")
        .beginObject()
        .key("channel_type")
        .value(type)
        .key("post")
        .value(p.str())
        .endObject();
    w.key("broadcast").beginObject().key("channel_id").value(channel).endObject();
    w.endObject();
    return w.take();
}

bool has(const model::Store &st, const char *conv, const char *text) {
    const model::ConvRef c = st.findConversation(conv);
    if (c == model::kNoConv)
        return false;
    for (const model::Message &m : st.conversation(c).messages)
        if (m.text.find(text) != std::string::npos)
            return true;
    return false;
}

} // namespace

TEST("mattermost teams: one session per account; every team lists the DMs, one frame reaches all") {
    if (!haveMmServer())
        return;
    TwoTeams t;
    CHECK(t.pool.size() == 1);             // one socket for both teams
    CHECK_FALSE(t.s1.directScope.empty()); // their DMs list and sort as one
    CHECK_STR(t.s1.directScope, t.s2.directScope);
    REQUIRE(t.connectBoth());
    // The DM in both teams, each team's channels in its own.
    for (model::Store *st : {&t.s1, &t.s2}) {
        const model::ConvRef d1 = st->findConversation("d1");
        REQUIRE(d1 != model::kNoConv);
        CHECK(st->conversation(d1).member);
    }
    CHECK(t.s1.findConversation("c9") == model::kNoConv);
    CHECK(t.s2.findConversation("c1") == model::kNoConv);
    // A DM arrives once on the one socket: both teams show it.
    t.b2->socketFrameForTest(posted("p1", "d1", "D", "hello in a DM"));
    REQUIRE(pumpUntil([&] {
        return has(t.s1, "d1", "hello in a DM") && has(t.s2, "d1", "hello in a DM");
    }));
    // A team's channel: only that team.
    t.b1->socketFrameForTest(posted("p2", "c9", "O", "team two only"));
    REQUIRE(pumpUntil([&] { return has(t.s2, "c9", "team two only"); }));
    CHECK(t.s1.findConversation("c9") == model::kNoConv);
}

TEST("mattermost teams: the team shown last announces the DMs; the role passes on") {
    if (!haveMmServer())
        return;
    TwoTeams t;
    REQUIRE(t.connectBoth());
    // The first team until another is shown.
    CHECK_FALSE(t.s1.directElsewhere());
    CHECK(t.s2.directElsewhere());
    t.b2->setActiveConversation(t.s2.findConversation("c9"), 0);
    CHECK(t.s1.directElsewhere());
    CHECK_FALSE(t.s2.directElsewhere());
    // Leaving it shows nothing: it keeps the role.
    t.b2->setActiveConversation(model::kNoConv, 0);
    CHECK_FALSE(t.s2.directElsewhere());
    // Signed out: the other team takes it over.
    t.b2.reset();
    CHECK_FALSE(t.s1.directElsewhere());
}

TEST("mattermost teams: one status poll for both, its answer in both") {
    if (!haveMmServer())
        return;
    TwoTeams t;
    REQUIRE(t.connectBoth());
    REQUIRE(t.s1.user(t.s1.findUser("U2")).active);
    answer("/api/v4/users/status/ids", R"([{"user_id":"U2","status":"away"}])");
    const int before = requests("POST", "/api/v4/users/status/ids");
    t.b1->pollStatusesForTest();
    REQUIRE(pumpUntil([&] {
        return !t.s1.user(t.s1.findUser("U2")).active && !t.s2.user(t.s2.findUser("U2")).active;
    }));
    app().pump(50);
    CHECK(requests("POST", "/api/v4/users/status/ids") == before + 1);
    // Both teams show alice's DM and me: each asked for once.
    CHECK((lastStatusIds() == std::vector<std::string>{"U2", "U1"}));
}

TEST("mattermost teams: a token the status poll finds refused signs every team out") {
    if (!haveMmServer())
        return;
    TwoTeams t;
    REQUIRE(t.connectBoth());
    int lost = 0;
    for (mattermost::Backend *be : {t.b1.get(), t.b2.get()})
        be->onAuthLost = [&lost](const std::string &) { ++lost; };
    fakellm::script(app(), "/api/v4/users/status/ids", R"([{"__status":401,"__raw":"{}"}])");
    t.b1->pollStatusesForTest();
    REQUIRE(pumpUntil([&] { return lost == 2; }));
}

TEST("mattermost cache: a cold start writes it, a warm start shows it before the network") {
    if (!haveMmServer())
        return;
    coldStart();
    fakellm::ctl(app(), "POST", "/_ctl/reset"); // nothing answers now
    MmEnv e;
    CHECK(e.warm);
    const model::ConvRef c1 = e.store.findConversation("c1"), d1 = e.store.findConversation("d1");
    REQUIRE(c1 != model::kNoConv);
    REQUIRE(d1 != model::kNoConv);
    CHECK_STR(e.store.conversation(c1).name, "Town Square");
    const model::UserRef alice = e.store.conversation(d1).dmUser;
    REQUIRE(alice != model::kNoUser);
    CHECK_STR(e.store.user(alice).realName, "Alice Doe");
    CHECK_STR(e.store.displayName(d1), "Alice Doe");
    CHECK(!e.store.emojiFor("party").image.empty());
    CHECK(e.store.me == e.user("U1"));
    cache::WorkspaceCache::remove(app(), kKey);
}

TEST("mattermost cache: users and emoji under a day old stand in; statuses still come") {
    if (!haveMmServer())
        return;
    coldStart();
    scriptBoot();
    // A post naming alice: her username resolves from the cached users.
    answer(
        "/api/v4/channels/c1/posts",
        R"({"order":["p1"],"posts":{"p1":{"id":"p1","channel_id":"c1","user_id":"U3",
            "message":"hi @alice","create_at":1700000000000}}})"
    );
    MmEnv e;
    REQUIRE(e.warm);
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.user(e.user("U2")).active; }));
    CHECK(requests("GET", "/api/v4/users") == 0);
    CHECK(requests("GET", "/api/v4/emoji") == 0);
    CHECK(requests("POST", "/api/v4/users/status/ids") == 1);
    const model::ConvRef c1   = e.store.findConversation("c1");
    bool                 done = false;
    e.be->loadHistory(c1, 0, [&](bool, const std::string &) { done = true; });
    REQUIRE(pumpUntil([&] { return done; }));
    REQUIRE(!e.store.conversation(c1).messages.empty());
    CHECK_STR(e.store.conversation(c1).messages.back().text, "hi <@U2>");
    cache::WorkspaceCache::remove(app(), kKey);
}

// ── Threads ─────────────────────────────────────────────────────────────────
// The sidebar's Threads page: the server's followed threads (one in a
// channel this team doesn't list is left out), each with its last replies,
// its read mark and counts; the entry's unread total.
namespace {

constexpr const char *kThreads = "/api/v4/users/me/teams/T1/threads";

// The thread r1 in c1: alice's root, three replies, read up to the first.
void scriptThreads() {
    answer(
        kThreads,
        R"({"threads":[
              {"id":"r1","reply_count":3,"last_reply_at":1700000300000,
               "last_viewed_at":1700000100000,"participants":["U2","U3"],"unread_replies":2,
               "post":{"id":"r1","channel_id":"c1","user_id":"U2","message":"root",
                       "create_at":1700000000000}},
              {"id":"x1","reply_count":1,"last_reply_at":1700000000000,
               "post":{"id":"x1","channel_id":"elsewhere","user_id":"U2","message":"other",
                       "create_at":1700000000000}}]})"
    );
    // The whole thread (a server that ignores the paging): the card keeps
    // the last two replies.
    answer(
        "/api/v4/posts/r1/thread",
        R"({"order":["p3","p2","p1","r1"],"posts":{
              "r1":{"id":"r1","channel_id":"c1","user_id":"U2","message":"root","create_at":1700000000000,
                    "metadata":{"embeds":[{"type":"opengraph","url":"https://example.com/a",
                                           "data":{"title":"Example A","description":"About A"}}]}},
              "p1":{"id":"p1","channel_id":"c1","user_id":"U3","root_id":"r1","message":"one","create_at":1700000100000},
              "p2":{"id":"p2","channel_id":"c1","user_id":"U2","root_id":"r1","message":"two","create_at":1700000200000},
              "p3":{"id":"p3","channel_id":"c1","user_id":"U3","root_id":"r1","message":"three","create_at":1700000300000}}})"
    );
    answer(kThreads, R"({"total_unread_threads":1})");
}

model::Backend::ThreadsView loadThreads(MmEnv &e) {
    bool                        done = false, ok = false;
    model::Backend::ThreadsView page;
    e.be->loadThreadsView("", [&](bool o, model::Backend::ThreadsView p) {
        done = true;
        ok   = o;
        page = std::move(p);
    });
    if (!pumpUntil([&] { return done; }) || !ok)
        return {};
    return page;
}

} // namespace

TEST("mattermost threads: the Threads page lists followed threads with their last replies") {
    if (!haveMmServer())
        return;
    cache::WorkspaceCache::remove(app(), kKey);
    scriptBoot();
    scriptThreads();
    MmEnv e;
    REQUIRE(e.connect());
    CHECK(e.be->capabilities().threadsView);
    const model::Backend::ThreadsView page = loadThreads(e);
    REQUIRE(page.threads.size() == 1);
    const model::Backend::FollowedThread &t = page.threads[0];
    CHECK(t.conv == e.store.findConversation("c1"));
    CHECK_STR(t.root.text, "root");
    CHECK(t.root.replyCount == 3);
    CHECK(t.root.latestReply == 1700000300000000);
    CHECK(t.root.replyUsers.size() == 2);
    // The thread call's root, with its metadata (the threads list sends the
    // post without it): the link preview, as in the conversation.
    REQUIRE(t.root.attachments().size() == 1);
    CHECK(t.root.attachments()[0].linkPreview);
    CHECK_STR(t.root.attachments()[0].title, "Example A");
    CHECK(t.lastRead == 1700000100000999);
    CHECK(page.totalUnreadReplies == 2);
    CHECK(!page.hasMore);
    REQUIRE(t.latestReplies.size() == 2);
    CHECK_STR(t.latestReplies[0].text, "two");
    CHECK_STR(t.latestReplies[1].text, "three");
    CHECK(t.latestReplies[0].threadTs == t.root.ts);
    // The feed says I follow it: replies notify, "Mark unread" is offered.
    CHECK(e.be->threadFollowed(t.conv, t.root.ts));
    CHECK(e.be->canMarkThreadUnread(t.conv, t.root.ts));
    // The Threads entry's unread state, from the server's total.
    CHECK(pumpUntil([&] { return e.store.unreadThreads() == 1; }));
    cache::WorkspaceCache::remove(app(), kKey);
}

TEST("mattermost: my mention keys and first name mention me without an @") {
    if (!haveMmServer())
        return;
    cache::WorkspaceCache::remove(app(), kKey);
    // Mattermost's defaults: my username (and its @ form, a real mention
    // already), plus my first name where turned on, and a word of my own.
    scriptBoot(
        {},
        "[]",
        R"([{"id":"e1","name":"party"}])",
        R"({"id":"U1","username":"me","first_name":"Andrew",
            "notify_props":{"mention_keys":"me,@me, deploy ","first_name":"true","channel":"true"}})"
    );
    MmEnv e;
    REQUIRE(e.connect());
    CHECK(e.store.hasMentionKeywords());
    CHECK(e.store.mentionsMe("lead them back to me"));
    CHECK(e.store.mentionsMe("Deploy is done"));
    CHECK(e.store.mentionsMe("thanks Andrew"));
    CHECK_FALSE(e.store.mentionsMe("thanks andrew")); // the first name as written
    CHECK_FALSE(e.store.mentionsMe("meeting at 3"));
    cache::WorkspaceCache::remove(app(), kKey);
}

TEST("mattermost threads: read marks and following go to the server") {
    if (!haveMmServer())
        return;
    cache::WorkspaceCache::remove(app(), kKey);
    scriptBoot();
    scriptThreads();
    answer("/api/v4/users/me/teams/T1/threads/r1/read/1700000300001", "{}");
    answer("/api/v4/users/me/teams/T1/threads/r1/following", "{}");
    answer("/api/v4/users/me/teams/T1/threads/r1/set_unread/p2", "{}");
    MmEnv e;
    REQUIRE(e.connect());
    const model::Backend::ThreadsView page = loadThreads(e);
    REQUIRE(page.threads.size() == 1);
    const model::ConvRef c    = page.threads[0].conv;
    const model::Ts      root = page.threads[0].root.ts;
    const model::Ts      last = page.threads[0].latestReplies.back().ts;

    // Read up to the last reply: one mark, in ms, just past it (the server
    // counts a mention at the mark itself as unread); the same mark again is
    // not sent.
    e.be->markThreadRead(c, root, last);
    e.be->markThreadRead(c, root, last);
    CHECK(pumpUntil([&] {
        return requests("PUT", "/api/v4/users/me/teams/T1/threads/r1/read/1700000300001") == 1;
    }));

    // Mark unread from a reply: POST (a PUT is the server's 404), and the
    // Threads entry lit at once.
    const model::Ts second = page.threads[0].latestReplies.front().ts; // "two" (p2)
    e.store.setUnreadThreads(0);
    e.be->markThreadUnread(c, root, second);
    CHECK(e.store.unreadThreads() == 1);
    CHECK(pumpUntil([&] {
        return requests("POST", "/api/v4/users/me/teams/T1/threads/r1/set_unread/p2") == 1;
    }));
    CHECK(requests("PUT", "/api/v4/users/me/teams/T1/threads/r1/set_unread/p2") == 0);

    // Unfollowed at once here, then on the server.
    e.be->setThreadFollowed(c, root, false);
    CHECK(!e.be->threadFollowed(c, root));
    CHECK(!e.be->canMarkThreadUnread(c, root));
    CHECK(pumpUntil([&] {
        return requests("DELETE", "/api/v4/users/me/teams/T1/threads/r1/following") == 1;
    }));
    CHECK(!e.be->threadFollowed(c, root));
    CHECK(requests("PUT", "/api/v4/users/me/teams/T1/threads/r1/read/1700000300001") == 1);
    cache::WorkspaceCache::remove(app(), kKey);
}

// Collapsed threads on or off for me, as Mattermost's clients decide it:
// the server's mode, and my "Threaded Discussions" preference where the
// mode leaves it to me. Off, no Threads entry and no threads API at all.
TEST("mattermost threads: the server's mode and my preference turn the Threads view on or off") {
    if (!haveMmServer())
        return;
    struct Case {
        const char *mode, *pref; // pref "" = unset
        bool        on;
    };
    const Case cases[] = {
        {"always_on", "off", true},
        {"default_on", "", true},
        {"default_on", "off", false},
        {"default_off", "", false},
        {"default_off", "on", true},
        {"disabled", "on", false},
        {"", "", true}, // a server that doesn't say
    };
    for (const Case &k : cases) {
        cache::WorkspaceCache::remove(app(), kKey);
        const std::string prefs = *k.pref
                                      ? str::concat(
                                            {R"([{"user_id":"U1","category":"display_settings",)"
                                             R"("name":"collapsed_reply_threads","value":")",
                                             k.pref,
                                             R"("}])"}
                                        )
                                      : std::string("[]");
        scriptBoot({}, prefs);
        answer(
            "/api/v4/config/client",
            *k.mode ? str::concat({R"({"CollapsedThreads":")", k.mode, R"("})"}) : "{}"
        );
        answer(kThreads, R"({"total_unread_threads":1,"total_unread_mentions":2})");
        answer(str::concat({kThreads, "/read"}), R"({"status":"OK"})");
        // A root the server says I follow.
        answer(
            "/api/v4/channels/c1/posts",
            R"({"order":["r1"],"posts":{"r1":{"id":"r1","channel_id":"c1","user_id":"U2",
                "message":"root","create_at":1700000000000,"reply_count":1,"is_following":true}}})"
        );
        MmEnv e;
        REQUIRE(e.connect());
        CHECK(e.be->capabilities().threadsView == k.on);
        const model::ConvRef c1   = e.store.findConversation("c1");
        bool                 hist = false;
        e.be->loadHistory(c1, 0, [&](bool, const std::string &) { hist = true; });
        REQUIRE(pumpUntil([&] { return hist; }));
        REQUIRE(!e.store.conversation(c1).messages.empty());
        const model::Ts root = e.store.conversation(c1).messages.back().ts;
        // Followed (its replies notify) and followable only while on.
        CHECK(e.be->threadFollowed(c1, root) == k.on);
        CHECK(e.be->canFollowThread(c1, root) == k.on);
        CHECK(e.be->canMarkThreadUnread(c1, root) == k.on);
        if (k.on) {
            CHECK(pumpUntil([&] { return e.store.unreadThreads() == 1; }));
            CHECK(e.store.unreadThreadMentions() == 2); // not in the channels' counts
            // "Mark all as read": dark at once, one call for every thread.
            bool done = false, ok = false;
            e.be->markAllThreadsRead([&](bool o) {
                done = true;
                ok   = o;
            });
            CHECK(e.store.unreadThreads() == 0);
            CHECK(e.store.unreadThreadMentions() == 0);
            REQUIRE(pumpUntil([&] { return done; }));
            CHECK(ok);
            CHECK(requests("PUT", str::concat({kThreads, "/read"}).c_str()) == 1);
            continue;
        }
        // Off: the page gets nothing and the server's threads are never
        // asked for.
        bool done = false, ok = true;
        e.be->loadThreadsView("", [&](bool o, model::Backend::ThreadsView) {
            done = true;
            ok   = o;
        });
        REQUIRE(pumpUntil([&] { return done; }));
        CHECK(!ok);
        app().pump(700); // past the unread total's gathering delay
        CHECK(requests("GET", kThreads) == 0);
        CHECK(e.store.unreadThreads() == 0);
        CHECK(e.store.unreadThreadMentions() == 0);
    }
    cache::WorkspaceCache::remove(app(), kKey);
}

// A link to an image (Mattermost's "image" embed, its size in
// metadata.images): the image shown under the post, as Slack's unfurl of one.
TEST("backend: a linked image is shown under the post") {
    if (!haveMmServer())
        return;
    coldStart();
    scriptBoot();
    answer(
        "/api/v4/channels/c1/posts",
        R"({"order":["p1"],"posts":{"p1":{"id":"p1","channel_id":"c1","user_id":"U3",
            "message":"https://example.com/g/x.gif","create_at":1700000000000,
            "metadata":{"embeds":[{"type":"image","url":"https://example.com/g/x.gif"}],
                        "images":{"https://example.com/g/x.gif":
                                  {"width":320,"height":240,"format":"gif","frame_count":12}}}}}})"
    );
    MmEnv e;
    REQUIRE(e.connect());
    const model::ConvRef c1   = e.store.findConversation("c1");
    bool                 done = false;
    e.be->loadHistory(c1, 0, [&](bool, const std::string &) { done = true; });
    REQUIRE(pumpUntil([&] { return done; }));
    REQUIRE(!e.store.conversation(c1).messages.empty());
    const auto &atts = e.store.conversation(c1).messages.back().attachments();
    REQUIRE(atts.size() == 1);
    CHECK(atts[0].linkPreview);
    CHECK_STR(atts[0].image, "https://example.com/g/x.gif");
    CHECK_STR(atts[0].link, "https://example.com/g/x.gif");
    CHECK(atts[0].imageWidth == 320);
    CHECK(atts[0].imageHeight == 240);
    cache::WorkspaceCache::remove(app(), kKey);
}

// "Mark unread" right after reading: the read still waiting to go out
// (kReadDelayMs) is dropped, or the server would read it all again.
TEST("backend: mark unread goes to the server, and drops a read not sent yet") {
    if (!haveMmServer())
        return;
    coldStart();
    scriptBoot();
    answer(
        "/api/v4/channels/c1/posts",
        R"({"order":["p2","p1"],"posts":{
            "p1":{"id":"p1","channel_id":"c1","user_id":"U3","message":"one","create_at":1700000000000},
            "p2":{"id":"p2","channel_id":"c1","user_id":"U3","message":"two","create_at":1700000001000}}})"
    );
    answer("/api/v4/users/U1/posts/p1/set_unread", "{}");
    MmEnv e;
    REQUIRE(e.connect());
    const model::ConvRef c1   = e.store.findConversation("c1");
    bool                 done = false;
    e.be->loadHistory(c1, 0, [&](bool, const std::string &) { done = true; });
    REQUIRE(pumpUntil([&] { return done; }));
    const auto &msgs = e.store.conversation(c1).messages;
    REQUIRE(msgs.size() == 2);
    e.be->markRead(c1, msgs.back().ts);
    e.be->markUnread(c1, msgs.front().ts);
    CHECK(e.store.conversation(c1).unread == 2);
    CHECK(pumpUntil([&] { return requests("POST", "/api/v4/users/U1/posts/p1/set_unread") == 1; }));
    // Past the read delay: no view went out.
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(1200);
    while (std::chrono::steady_clock::now() < end)
        app().pump(10);
    CHECK(requests("POST", "/api/v4/channels/members/me/view") == 0);
    CHECK(e.store.conversation(c1).unread == 2);
    cache::WorkspaceCache::remove(app(), kKey);
}

TEST("mattermost cache: a day-old user or emoji list is fetched again") {
    if (!haveMmServer())
        return;
    coldStart();
    ageStamp("users", 1000);
    ageStamp("emoji", 1000);
    // An emoji the cache doesn't have: once it shows, the list's answer was
    // handled and stamped (a sent request alone may still be in flight).
    scriptBoot({}, "[]", R"([{"id":"e2","name":"fresh_party"}])");
    {
        MmEnv e;
        REQUIRE(e.warm);
        REQUIRE(e.connect());
        REQUIRE(pumpUntil([&] {
            return requests("GET", "/api/v4/users") == 1 &&
                   !e.store.emojiFor("fresh_party").image.empty();
        }));
        CHECK(requests("GET", "/api/v4/emoji") == 1);
        REQUIRE(pumpUntil([&] { return e.store.user(e.user("U2")).active; }));
    }
    // That load stamped them again: the next start skips both.
    scriptBoot();
    MmEnv e;
    REQUIRE(e.warm);
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.user(e.user("U2")).active; }));
    CHECK(requests("GET", "/api/v4/users") == 0);
    CHECK(requests("GET", "/api/v4/emoji") == 0);
    cache::WorkspaceCache::remove(app(), kKey);
}

TEST("mattermost cache: a channel left while msga was closed leaves the sidebar") {
    if (!haveMmServer())
        return;
    coldStart();
    // random is gone from my list (left from the web app meanwhile).
    scriptBoot(
        R"([{"id":"c1","type":"O","team_id":"T1","name":"town-square","display_name":"Town Square","delete_at":0},
            {"id":"d1","type":"D","team_id":"","name":"U1__U2","delete_at":0}])"
    );
    MmEnv e;
    REQUIRE(e.warm);
    const model::ConvRef c2 = e.store.findConversation("c2");
    REQUIRE(c2 != model::kNoConv);
    CHECK(e.store.conversation(c2).member);
    REQUIRE(e.connect());
    CHECK(!e.store.conversation(c2).member);
    CHECK(e.store.conversation(e.store.findConversation("c1")).member);
    CHECK(e.store.conversation(e.store.findConversation("d1")).member);
    cache::WorkspaceCache::remove(app(), kKey);
}
// ── Ephemeral posts and their buttons ───────────────────────────────────────
// A plugin's command answer: attachments and buttons, no text (a GIF
// picker). Shown with its buttons; a press posts the action with the
// button's cookie; the plugin's edit and delete of it reach it by its id.
namespace {

std::string frame(const char *event, const std::string &post) {
    json::Writer w;
    w.beginObject();
    w.key("event").value(event);
    w.key("data").beginObject().key("post").value(post).endObject();
    w.key("broadcast").beginObject().key("user_id").value("U1").endObject();
    w.endObject();
    return w.take();
}

} // namespace

TEST("mattermost: an ephemeral post with only attachments shows, with its buttons") {
    if (!haveMmServer())
        return;
    scriptBoot();
    MmEnv e;
    REQUIRE(e.connect());
    const model::ConvRef c1 = e.store.findConversation("c1");
    REQUIRE(c1 != model::kNoConv);
    const size_t before = e.store.conversation(c1).messages.size();
    e.be->socketFrameForTest(frame(
        "ephemeral_message",
        R"({"id":"e1","channel_id":"c1","user_id":"U1","type":"system_ephemeral",
            "message":"","create_at":1700000000000,"props":{"attachments":[
              {"text":"Showing 1-1 of 1 GIF(s) for 'cats'"},
              {"image_url":"https://gifs.example/a.gif","actions":[
                {"id":"gif0","name":"cats","type":"button","cookie":"CK0"}]},
              {"actions":[
                {"id":"next","name":"Next","type":"button","style":"primary"},
                {"id":"close","name":"Close","type":"button","style":"danger"},
                {"id":"pick","name":"Pick","type":"select"},
                {"id":"../../users/me","name":"Path","type":"button"}]}]}})"
    ));
    const auto &msgs = e.store.conversation(c1).messages;
    REQUIRE(msgs.size() == before + 1);
    const model::Message &m  = msgs.back();
    const model::Ts       ts = m.ts;
    REQUIRE(m.extra != nullptr);
    CHECK(m.user == model::kNoUser);
    CHECK_STR(m.extra->botName, "Mattermost");
    CHECK(m.extra->attachments.size() == 3);
    CHECK_STR(m.extra->attachments[1].image, "https://gifs.example/a.gif");
    REQUIRE(m.extra->buttons.size() == 3); // the menu and the unroutable id are left out
    CHECK_STR(m.extra->buttons[0].id, "gif0");
    CHECK_STR(m.extra->buttons[0].label, "cats");
    CHECK_STR(m.extra->buttons[0].value, "CK0");
    CHECK(m.extra->buttons[0].attachment == 2);
    CHECK(m.extra->buttons[1].attachment == 3);
    CHECK(m.extra->buttons[1].style == model::Button::Style::Primary);
    CHECK(m.extra->buttons[2].style == model::Button::Style::Danger);
    CHECK(e.store.conversation(c1).lastRead >= m.ts); // no unread badge for it

    // Pressed: the action, with the button's cookie.
    answer("/api/v4/posts/e1/actions/gif0", R"({"status":"OK"})");
    bool pressed = false, ok = false;
    e.be->pressButton(c1, ts, "gif0", [&](bool o, const std::string &) {
        pressed = true;
        ok      = o;
    });
    REQUIRE(pumpUntil([&] { return pressed; }));
    CHECK(ok);
    json::Document log;
    log.parse(fakellm::ctl(app(), "GET", "/_ctl/log").body, nullptr);
    std::string body;
    for (json::Value r : log.root())
        if (r["path"].str() == "/api/v4/posts/e1/actions/gif0" && r["method"].str() == "POST")
            body = r["body"].str();
    json::Document sent;
    REQUIRE(sent.parse(body, nullptr));
    CHECK_STR(sent.root()["cookie"].str(), "CK0");

    // The plugin's edit (UpdateEphemeralPost): the new page, in its place.
    e.be->socketFrameForTest(frame(
        "post_edited",
        R"({"id":"e1","channel_id":"c1","user_id":"","type":"system_ephemeral",
            "message":"Search dismissed.","create_at":1700000000000,"props":{}})"
    ));
    {
        const model::Message *x = e.store.findMessage(c1, ts);
        REQUIRE(x != nullptr);
        CHECK_STR(x->text, "Search dismissed.");
        CHECK(!x->edited);
        CHECK(x->extra == nullptr || x->extra->buttons.empty());
    }

    // Its deletion (DeleteEphemeralPost) names no channel.
    e.be->socketFrameForTest(frame("post_deleted", R"({"id":"e1","type":"system_ephemeral"})"));
    CHECK(e.store.findMessage(c1, ts) == nullptr);
    CHECK(e.store.conversation(c1).messages.size() == before);
}

TEST("mattermost: an ephemeral post from a bot shows as the bot; an empty one doesn't show") {
    if (!haveMmServer())
        return;
    scriptBoot();
    MmEnv e;
    REQUIRE(e.connect());
    const model::ConvRef c1 = e.store.findConversation("c1");
    REQUIRE(c1 != model::kNoConv);
    const size_t before = e.store.conversation(c1).messages.size();
    e.be->socketFrameForTest(frame(
        "ephemeral_message",
        R"({"id":"e2","channel_id":"c1","user_id":"U1","type":"system_ephemeral",
            "message":"","props":{}})"
    ));
    CHECK(e.store.conversation(c1).messages.size() == before);
    e.be->socketFrameForTest(frame(
        "ephemeral_message",
        R"({"id":"e3","channel_id":"c1","user_id":"U3","type":"system_ephemeral",
            "message":"You are now **away**","props":{"from_bot":"true"}})"
    ));
    const auto &msgs = e.store.conversation(c1).messages;
    REQUIRE(msgs.size() == before + 1);
    REQUIRE(msgs.back().user != model::kNoUser);
    CHECK_STR(e.store.user(msgs.back().user).id, "U3");
    CHECK_STR(msgs.back().text, "You are now *away*");
}

// ── A command's dialog ──────────────────────────────────────────────────────
namespace {

// A dialog with a text field and a checkbox, as a scripted commands/execute
// answer naming `triggerId` would produce via actions/dialogs/open.
std::string dialogJson() {
    json::Writer dw;
    dw.beginObject();
    dw.key("callback_id").value("cb1");
    dw.key("title").value("Create a poll");
    dw.key("introduction_text").value("Ask your team something");
    dw.key("submit_label").value("Create");
    dw.key("state").value("s1");
    dw.key("notify_on_cancel").value(true);
    dw.key("elements").beginArray();
    dw.beginObject()
        .key("display_name")
        .value("Question")
        .key("name")
        .value("question")
        .key("type")
        .value("text")
        .endObject();
    dw.beginObject()
        .key("display_name")
        .value("Anonymous?")
        .key("name")
        .value("anon")
        .key("type")
        .value("bool")
        .endObject();
    dw.beginObject()
        .key("display_name")
        .value("Votes each")
        .key("name")
        .value("votes")
        .key("type")
        .value("text")
        .key("subtype")
        .value("number")
        .endObject();
    dw.endArray();
    dw.endObject();
    return dw.take();
}

// Its open_dialog socket frame.
std::string openDialogFrame(const std::string &triggerId, const std::string &dialog) {
    json::Writer fw;
    fw.beginObject().key("event").value("open_dialog");
    fw.key("data")
        .beginObject()
        .key("trigger_id")
        .value(triggerId)
        .key("url")
        .value("https://plugins.example/dialog")
        .key("dialog")
        .value(dialog)
        .endObject();
    fw.key("broadcast").beginObject().key("user_id").value("U1").endObject();
    fw.endObject();
    return fw.take();
}

// Starts "/poll" in c1 and waits for its dialog to arrive as a Form.
model::Form startPoll(MmEnv &e, model::ConvRef c1) {
    answer("/api/v4/commands/execute", R"({"trigger_id":"tid1"})");
    model::Form form;
    std::string error;
    bool        called = false;
    e.be->runLocalCommand(c1, 0, "poll", "", [&](model::Form f, std::string err) {
        called = true;
        form   = std::move(f);
        error  = std::move(err);
    });
    if (!pumpUntil([&] { return requests("POST", "/api/v4/commands/execute") >= 1; }))
        return {};
    CHECK_FALSE(called); // its dialog hasn't come yet
    e.be->socketFrameForTest(openDialogFrame("tid1", dialogJson()));
    if (!pumpUntil([&] { return called; }))
        return {};
    CHECK(error.empty());
    return form;
}

} // namespace

TEST("mattermost: a command's dialog opens as a Form, mapped field by field") {
    if (!haveMmServer())
        return;
    scriptBoot();
    MmEnv e;
    REQUIRE(e.connect());
    const model::ConvRef c1 = e.store.findConversation("c1");
    REQUIRE(c1 != model::kNoConv);

    const model::Form form = startPoll(e, c1);
    REQUIRE(!form.id.empty());
    CHECK_STR(form.title, "Create a poll");
    CHECK_STR(form.submit, "Create");
    REQUIRE(form.fields.size() == 4); // the intro note, then the three elements
    CHECK(form.fields[0].kind == model::FormField::Kind::Note);
    REQUIRE(form.fields[1].kind == model::FormField::Kind::Text);
    CHECK_STR(form.fields[1].actionId, "question");
    REQUIRE(form.fields[2].kind == model::FormField::Kind::Checkboxes);
    CHECK_STR(form.fields[2].actionId, "anon");
    CHECK(form.fields[3].kind == model::FormField::Kind::Number);
}

TEST("mattermost: a dialog's submit posts actions/dialogs/submit") {
    if (!haveMmServer())
        return;
    scriptBoot();
    MmEnv e;
    REQUIRE(e.connect());
    const model::ConvRef c1 = e.store.findConversation("c1");
    REQUIRE(c1 != model::kNoConv);
    const model::Form form = startPoll(e, c1);
    REQUIRE(!form.id.empty());

    answer("/api/v4/actions/dialogs/submit", "{}");
    std::vector<model::FormAnswer> answers(form.fields.size());
    answers[1].text                      = "What's for lunch?";
    answers[2].chosen                    = {0};
    answers[3].text                      = "2.5";
    bool                       submitted = false;
    model::Backend::FormResult result;
    e.be->submitForm(form, answers, [&](model::Backend::FormResult r) {
        submitted = true;
        result    = std::move(r);
    });
    REQUIRE(pumpUntil([&] { return submitted; }));
    CHECK(result.error.empty());
    CHECK(result.fieldErrors.empty());

    json::Document log;
    log.parse(fakellm::ctl(app(), "GET", "/_ctl/log").body, nullptr);
    std::string body;
    for (json::Value r : log.root())
        if (r["path"].str() == "/api/v4/actions/dialogs/submit" && r["method"].str() == "POST")
            body = r["body"].str();
    json::Document sent;
    REQUIRE(sent.parse(body, nullptr));
    CHECK_STR(sent.root()["callback_id"].str(), "cb1");
    CHECK_STR(sent.root()["state"].str(), "s1");
    CHECK_STR(sent.root()["submission"]["question"].str(), "What's for lunch?");
    CHECK(sent.root()["submission"]["anon"].boolean());
    // A number field goes as a JSON number, as Mattermost's web app sends it.
    CHECK(sent.root()["submission"]["votes"].isNumber());
    CHECK(sent.root()["submission"]["votes"].number() == 2.5);
}

TEST("mattermost: closeForm with notify_on_cancel posts cancelled:true") {
    if (!haveMmServer())
        return;
    scriptBoot();
    MmEnv e;
    REQUIRE(e.connect());
    const model::ConvRef c1 = e.store.findConversation("c1");
    REQUIRE(c1 != model::kNoConv);
    const model::Form form = startPoll(e, c1);
    REQUIRE(!form.id.empty());

    answer("/api/v4/actions/dialogs/submit", "{}");
    e.be->closeForm(form);
    REQUIRE(pumpUntil([&] { return requests("POST", "/api/v4/actions/dialogs/submit") >= 1; }));
    json::Document log;
    log.parse(fakellm::ctl(app(), "GET", "/_ctl/log").body, nullptr);
    std::string body;
    for (json::Value r : log.root())
        if (r["path"].str() == "/api/v4/actions/dialogs/submit" && r["method"].str() == "POST")
            body = r["body"].str();
    json::Document sent;
    REQUIRE(sent.parse(body, nullptr));
    CHECK(sent.root()["cancelled"].boolean());
}

TEST("mattermost: this team's links open in msga; Copy link gives Mattermost's own") {
    // Mattermost ids are 26 letters and digits.
    const std::string chan(26, 'c'), post = std::string(25, 'p') + "1",
                                     reply = std::string(25, 'p') + "2",
                                     root  = std::string(25, 'r') + "1";
    scriptBoot(
        str::concat(
            {R"([{"id":")",
             chan,
             R"(","type":"O","team_id":"T1","name":"general","display_name":"General","delete_at":0}])"}
        )
    );
    answer(
        "/api/v4/posts/" + post,
        str::concat(
            {R"({"id":")",
             post,
             R"(","channel_id":")",
             chan,
             R"(","create_at":1700000000000,"root_id":""})"}
        )
    );
    answer(
        "/api/v4/posts/" + reply,
        str::concat(
            {R"({"id":")",
             reply,
             R"(","channel_id":")",
             chan,
             R"(","create_at":1700000005000,"root_id":")",
             root,
             R"("})"}
        )
    );
    answer(
        "/api/v4/posts/" + root,
        str::concat(
            {R"({"id":")",
             root,
             R"(","channel_id":")",
             chan,
             R"(","create_at":1699999990000,"root_id":""})"}
        )
    );
    answer("/api/v4/teams/T1/channels/name/general", str::concat({R"({"id":")", chan, R"("})"}));
    MmEnv e;
    REQUIRE(e.connect());
    const model::ConvRef c = e.store.findConversation(chan);
    REQUIRE(c != model::kNoConv);
    const std::string base = fakellm::server() + "/team/";
    struct Got {
        bool                       called = false;
        model::Backend::LinkTarget t;
        std::string                err;
    };
    auto resolve = [&](const std::string &url, Got &g) {
        const bool mine =
            e.be->resolveLink(url, [&g](model::Backend::LinkTarget t, const std::string &err) {
                g.called = true;
                g.t      = t;
                g.err    = err;
            });
        if (mine)
            CHECK(pumpUntil([&] { return g.called; }));
        return mine;
    };
    // A post: its channel and time.
    Got a;
    REQUIRE(resolve(base + "pl/" + post, a));
    CHECK(a.err.empty());
    CHECK(a.t.conv == c);
    CHECK(a.t.ts == model::Ts(1700000000000) * 1000);
    CHECK(a.t.thread == 0);
    // A reply: its thread's root too, fetched when not seen yet.
    Got b;
    REQUIRE(resolve(base + "pl/" + reply, b));
    CHECK(b.t.ts == model::Ts(1700000005000) * 1000);
    CHECK(b.t.thread == model::Ts(1699999990000) * 1000);
    // A channel by its URL name.
    Got ch;
    REQUIRE(resolve(base + "channels/general", ch));
    CHECK(ch.err.empty());
    CHECK(ch.t.conv == c);
    CHECK(ch.t.ts == 0);
    // msga's older, Slack-shaped links to the same server: a post whose id
    // msga knows (resolved above), fetched for its thread.
    answer(
        "/api/v4/posts/" + post,
        str::concat(
            {R"({"id":")",
             post,
             R"(","channel_id":")",
             chan,
             R"(","create_at":1700000000000,"root_id":""})"}
        )
    );
    Got old;
    REQUIRE(resolve(base + "archives/" + chan + "/p1700000000000000", old));
    CHECK(old.t.conv == c);
    CHECK(old.t.ts == model::Ts(1700000000000000));
    // A post that isn't there: taken, with an error.
    Got gone;
    REQUIRE(resolve(base + "pl/" + std::string(26, 'z'), gone));
    CHECK(!gone.err.empty());
    // Another team, another server, or a page that isn't a message or channel:
    // not this workspace's to open.
    Got none;
    CHECK_FALSE(resolve(fakellm::server() + "/otherteam/pl/" + post, none));
    CHECK_FALSE(resolve("https://chat.example.com/team/pl/" + post, none));
    CHECK_FALSE(resolve(base + "emoji", none));
    CHECK_FALSE(resolve(base + "channels/..", none)); // not a channel name
    CHECK_FALSE(none.called);
    // Copy link: Mattermost's own permalink for a post it knows.
    CHECK_STR(e.be->messageLink(c, a.t.ts, 0), base + "pl/" + post);
    CHECK_STR(e.be->messageLink(c, b.t.ts, b.t.thread), base + "pl/" + reply);

    // A public channel of the team I'm not in: added as not joined (opening
    // the message joins it first), by a post's link and by the channel's.
    const std::string lounge(26, 'l'), inLounge = std::string(25, 'q') + "1";
    answer(
        "/api/v4/posts/" + inLounge,
        str::concat(
            {R"({"id":")",
             inLounge,
             R"(","channel_id":")",
             lounge,
             R"(","create_at":1700000300000,"root_id":""})"}
        )
    );
    const std::string loungeJson = str::concat(
        {R"({"id":")",
         lounge,
         R"(","type":"O","team_id":"T1","name":"lounge","display_name":"Lounge","delete_at":0})"}
    );
    answer("/api/v4/channels/" + lounge, loungeJson);
    Got un;
    REQUIRE(resolve(base + "pl/" + inLounge, un));
    CHECK(un.err.empty());
    REQUIRE(un.t.conv != model::kNoConv);
    CHECK_STR(e.store.conversation(un.t.conv).id, lounge);
    CHECK_FALSE(e.store.conversation(un.t.conv).member);
    CHECK(un.t.ts == model::Ts(1700000300000) * 1000);
    answer("/api/v4/teams/T1/channels/name/lounge", loungeJson);
    Got byName;
    REQUIRE(resolve(base + "channels/lounge", byName));
    CHECK(byName.t.conv == un.t.conv);
    // A private one I'm not in is not opened (the server doesn't let me
    // read it; one it lists as private is refused here too).
    const std::string secret(26, 's'), inSecret = std::string(25, 'q') + "2";
    answer(
        "/api/v4/posts/" + inSecret,
        str::concat(
            {R"({"id":")",
             inSecret,
             R"(","channel_id":")",
             secret,
             R"(","create_at":1700000400000,"root_id":""})"}
        )
    );
    answer(
        "/api/v4/channels/" + secret,
        str::concat(
            {R"({"id":")", secret, R"(","type":"P","team_id":"T1","name":"s","delete_at":0})"}
        )
    );
    Got priv;
    REQUIRE(resolve(base + "pl/" + inSecret, priv));
    CHECK(!priv.err.empty());
    CHECK(priv.t.conv == model::kNoConv);
    CHECK(e.store.findConversation(secret) == model::kNoConv);

    // An older msga link to a post never loaded: the channel's posts read
    // back from the newest, a page at a time, to the one of its time; a
    // reply opens in its thread.
    const std::string oldReply = std::string(25, 'o') + "1", oldRoot = std::string(25, 'o') + "2";
    answer(
        "/api/v4/channels/" + chan + "/posts",
        str::concat(
            {R"({"order":["n1"],"posts":{"n1":{"id":"n1","channel_id":")",
             chan,
             R"(","create_at":1690000900000}}})"}
        )
    );
    answer(
        "/api/v4/channels/" + chan + "/posts",
        str::concat(
            {R"({"order":[")",
             oldReply,
             R"(","n2"],"posts":{")",
             oldReply,
             R"(":{"id":")",
             oldReply,
             R"(","channel_id":")",
             chan,
             R"(","create_at":1690000000000},"n2":{"id":"n2","channel_id":")",
             chan,
             R"(","create_at":1680000000000}}})"}
        )
    );
    answer(
        "/api/v4/posts/" + oldReply,
        str::concat(
            {R"({"id":")",
             oldReply,
             R"(","channel_id":")",
             chan,
             R"(","create_at":1690000000000,"root_id":")",
             oldRoot,
             R"("})"}
        )
    );
    answer(
        "/api/v4/posts/" + oldRoot,
        str::concat(
            {R"({"id":")", oldRoot, R"(","channel_id":")", chan, R"(","create_at":1689999000000})"}
        )
    );
    Got older;
    REQUIRE(resolve(base + "archives/" + chan + "/p1690000000000000", older));
    CHECK(older.err.empty());
    CHECK(older.t.conv == c);
    CHECK(older.t.ts == model::Ts(1690000000000000));
    CHECK(older.t.thread == model::Ts(1689999000000000));
    CHECK_STR(e.be->messageLink(c, older.t.ts, older.t.thread), base + "pl/" + oldReply);
    // One the channel doesn't have (read back past its time): not found.
    answer(
        "/api/v4/channels/" + chan + "/posts",
        str::concat(
            {R"({"order":["n3"],"posts":{"n3":{"id":"n3","channel_id":")",
             chan,
             R"(","create_at":1600000000000}}})"}
        )
    );
    Got missing;
    REQUIRE(resolve(base + "archives/" + chan + "/p1650000000000000", missing));
    CHECK(!missing.err.empty());
}

TEST("mattermost: a link to a post of this team shows it quoted, as Slack's shared-message card") {
    scriptBoot();
    // Mattermost's permalink embed: the linked post, quoted by the server.
    answer(
        "/api/v4/channels/c1/posts",
        R"json({"order":["p1","p2"],"posts":{"p1":{"id":"p1","channel_id":"c1","user_id":"U3",
            "message":"see `https://chat.example.com/team/pl/q1` or https://chat.example.com/team/pl/q1.","create_at":1700000100000,
            "metadata":{"embeds":[{"type":"permalink","url":"","data":{"post_id":"q1",
              "team_name":"team","channel_id":"c2","channel_display_name":"Random",
              "channel_type":"O","post":{"id":"q1","channel_id":"c2","user_id":"U2",
              "message":"the **quoted** one","create_at":1700000000000}}}]}},
            "p2":{"id":"p2","channel_id":"c1","user_id":"U3",
            "message":"and [that one](https://httpgw.example.com/other/pl/q2)","create_at":1700000200000,
            "metadata":{"embeds":[{"type":"permalink","url":"","data":{"post_id":"q2",
              "team_name":"other","channel_id":"x9","channel_display_name":"Off-topic",
              "channel_type":"O","post":{"id":"q2","channel_id":"x9","user_id":"U2",
              "message":"from another team","create_at":1700000050000}}}]}}}})json"
    );
    MmEnv e;
    REQUIRE(e.connect());
    // The users first: the card names its author.
    REQUIRE(pumpUntil([&] {
        const model::UserRef a = e.user("U2");
        return a != model::kNoUser && !e.store.user(a).placeholder;
    }));
    const model::ConvRef c1   = e.store.findConversation("c1");
    bool                 hist = false;
    e.be->loadHistory(c1, 0, [&](bool, const std::string &) { hist = true; });
    REQUIRE(pumpUntil([&] { return hist; }));
    const auto &msgs = e.store.conversation(c1).messages;
    REQUIRE(msgs.size() == 2);
    REQUIRE(msgs[0].attachments().size() == 1);
    const model::Attachment &a     = msgs[0].attachments()[0];
    const model::User       &alice = e.store.user(e.user("U2"));
    CHECK(a.msgUnfurl);
    CHECK(a.linkPreview);
    CHECK_STR(a.author, alice.displayName.empty() ? alice.name : alice.displayName);
    CHECK_STR(a.authorIcon, alice.avatar);
    CHECK_STR(a.channel, "c2"); // "Posted in ~Random"
    CHECK(a.ts == model::Ts(1700000000000) * 1000);
    CHECK(a.text.find("quoted") != std::string::npos);
    CHECK_STR(a.link, fakellm::server() + "/team/pl/q1");
    // The link in the text: one message-link chip, as a Slack permalink's,
    // naming the quoted post and opening it by Mattermost's own link.
    const mrkdwn::Rich rich  = mrkdwn::parse(msgs[0].text);
    int                chips = 0;
    for (const mrkdwn::Entity &en : rich.entities) {
        if (en.kind != mrkdwn::Kind::MessageLink)
            continue;
        ++chips;
        const mrkdwn::MessageRef ref = mrkdwn::refFromToken(en.data);
        CHECK(!ref.host.empty()); // a chip, not a plain link
        CHECK_STR(ref.conv, "c2");
        CHECK(model::parseTs(ref.ts) == a.ts);
        CHECK_STR(ref.url, a.link);
        CHECK_STR(mrkdwn::messagePermalink(ref), a.link);
    }
    CHECK(chips == 1);
    CHECK(rich.text.find("https://chat.example.com/team/pl/q1") != std::string::npos);
    // The one in `code` stays as it is; the chip ends at the post's id.
    CHECK(msgs[0].text.starts_with("see `https://chat.example.com/team/pl/q1` or <msga://"));
    CHECK(rich.text.ends_with("/team/pl/q1."));
    for (const mrkdwn::Entity &en : rich.entities)
        if (en.kind == mrkdwn::Kind::MessageLink)
            CHECK_STR(rich.text.substr(en.start, en.length), "https://chat.example.com/team/pl/q1");
    // A post of another team on the same server: its channel isn't this
    // team's, so the card and the chip name it as the server did.
    REQUIRE(msgs[1].attachments().size() == 1);
    const model::Attachment &other = msgs[1].attachments()[0];
    CHECK(e.store.findConversation("x9") == model::kNoConv);
    CHECK_STR(other.place, "#Off-topic");
    CHECK_STR(other.link, fakellm::server() + "/other/pl/q2");
    // A labelled link keeps its label, also on a host with "http" in it.
    const mrkdwn::Rich otherRich = mrkdwn::parse(msgs[1].text);
    CHECK_STR(otherRich.text, "and that one");
    int named = 0;
    for (const mrkdwn::Entity &en : otherRich.entities)
        if (en.kind == mrkdwn::Kind::MessageLink) {
            ++named;
            CHECK_STR(mrkdwn::refFromToken(en.data).place, "#Off-topic");
        }
    CHECK(named == 1);
}

TEST("mattermost: a custom emoji is uploaded where the server allows them") {
    // Turned off on the server: offered, greyed out with the reason.
    scriptBoot();
    answer("/api/v4/config/client", "{}");
    {
        MmEnv e;
        REQUIRE(e.connect());
        CHECK(e.be->emojiUpload().shown);
        CHECK_FALSE(e.be->emojiUpload().blocked.empty());
    }
    // From no cache: the boot reads the emoji list (the path the upload posts to).
    cache::WorkspaceCache::remove(app(), kKey);
    scriptBoot();
    answer("/api/v4/config/client", R"({"EnableCustomEmoji":"true"})");
    MmEnv e;
    REQUIRE(e.connect());
    CHECK(e.be->emojiUpload().blocked.empty());
    // The boot's emoji list first.
    REQUIRE(pumpUntil([&] { return !e.store.emojiFor("party").image.empty(); }));
    const std::string pic = file::join(base::test::makeTempDir("mm-emoji"), "party_cat.gif");
    REQUIRE(file::writeAtomic(pic, "GIF89a not really"));
    answer("/api/v4/emoji", R"({"id":"e9","name":"party_cat","creator_id":"U1"})");
    bool        called = false, ok = false;
    std::string err;
    e.be->addEmoji("party_cat", pic, [&](bool o, const std::string &x) {
        called = true;
        ok     = o;
        err    = x;
    });
    REQUIRE(pumpUntil([&] { return called; }));
    CHECK(ok);
    CHECK(err.empty());
    // In the Store at once, by its image URL.
    CHECK_STR(e.store.emojiFor("party_cat").image, fakellm::server() + "/api/v4/emoji/e9/image");
    // One multipart POST: the picture as "image", {name, creator_id} as "emoji".
    CHECK(requests("POST", "/api/v4/emoji") == 1);
    json::Document log;
    log.parse(fakellm::ctl(app(), "GET", "/_ctl/log").body, nullptr);
    std::string body, type;
    for (json::Value r : log.root())
        if (r["path"].str() == "/api/v4/emoji" && r["method"].str() == "POST") {
            body = r["body"].str();
            type = r["headers"]["content-type"].str();
        }
    CHECK(type.rfind("multipart/form-data", 0) == 0);
    CHECK(body.find(R"(name="image"; filename="party_cat.gif")") != std::string::npos);
    CHECK(body.find(R"("name":"party_cat")") != std::string::npos);
    CHECK(body.find(R"("creator_id":"U1")") != std::string::npos);
}

#endif

// ── What a gap in the socket hid ────────────────────────────────────────────
namespace {

constexpr const char *kPosts1 = "/api/v4/channels/c1/posts", *kPosts2 = "/api/v4/channels/c2/posts";
constexpr const char *kView = "/api/v4/channels/members/me/view";

// A page of posts "<channel>-<n>", numbers from..to, newest first; post n was
// written at second 1700000000 + n and says "msg n".
std::string postsPage(const char *channel, int from, int to) {
    json::Writer w;
    w.beginObject().key("order").beginArray();
    for (int n = to; n >= from; --n)
        w.value(str::concat({channel, "-", str::number(n)}));
    w.endArray().key("posts").beginObject();
    for (int n = from; n <= to; ++n) {
        const std::string id = str::concat({channel, "-", str::number(n)});
        w.key(id).beginObject();
        w.key("id").value(id).key("channel_id").value(channel).key("user_id").value("U2");
        w.key("message").value("msg " + str::number(n));
        w.key("create_at").value(int64_t(1700000000 + n) * 1000);
        w.endObject();
    }
    w.endObject().endObject();
    return w.take();
}

struct GapEnv : MmEnv {
    int  count(model::ConvRef conv) const { return int(store.conversation(conv).messages.size()); }
    // Opened, as the shell does it: the list loads one with nothing yet.
    void open(model::ConvRef conv, const char *path, const std::string &page) {
        answer(path, page);
        be->setActiveConversation(conv, 0);
        bool done = false;
        be->loadHistory(conv, 0, [&](bool, const std::string &) { done = true; });
        REQUIRE(pumpUntil([&] { return done; }));
    }
    void hello() { be->socketFrameForTest(R"({"event":"hello"})"); }
    // The socket gone and back, as after a sleep.
    void gap() {
        be->reconnectForTest();
        hello();
    }
};

} // namespace

TEST("mattermost gap: messages missed while asleep come, in the open channel and the others") {
    if (!haveMmServer())
        return;
    cache::WorkspaceCache::remove(app(), kKey);
    scriptBoot();
    GapEnv e;
    REQUIRE(e.connect());
    const model::ConvRef c1 = e.store.findConversation("c1"), c2 = e.store.findConversation("c2");
    e.hello();
    e.open(c2, kPosts2, postsPage("c2", 1, 3));
    e.open(c1, kPosts1, postsPage("c1", 1, 3));
    // No gap: going back asks for nothing.
    e.be->setActiveConversation(c2, 0);
    e.be->setActiveConversation(c1, 0);
    app().pump(50);
    CHECK(requests("GET", kPosts2) == 1);

    answer(kPosts1, postsPage("c1", 1, 5));
    answer(
        "/api/v4/users/me/teams/T1/channels",
        R"([{"id":"c1","type":"O","team_id":"T1","name":"town-square","delete_at":0},
            {"id":"c2","type":"O","team_id":"T1","name":"random","total_msg_count":4,"delete_at":0}])"
    );
    answer(
        "/api/v4/users/me/teams/T1/channels/members",
        R"([{"channel_id":"c1","user_id":"U1"},{"channel_id":"c2","user_id":"U1","msg_count":3}])"
    );
    e.gap();
    REQUIRE(pumpUntil([&] { return has(e.store, "c1", "msg 5"); }));
    CHECK(e.count(c1) == 5);
    // The other one when it is shown: its badge comes alone.
    REQUIRE(pumpUntil([&] { return e.store.conversation(c2).unread == 1; }));
    CHECK(requests("GET", kPosts2) == 1);
    answer(kPosts2, postsPage("c2", 1, 4));
    e.be->setActiveConversation(c2, 0);
    REQUIRE(pumpUntil([&] { return has(e.store, "c2", "msg 4"); }));
    // Once.
    e.be->setActiveConversation(c1, 0);
    e.be->setActiveConversation(c2, 0);
    app().pump(50);
    CHECK(requests("GET", kPosts2) == 2);
    e.be.reset();
    cache::WorkspaceCache::remove(app(), kKey);
}

TEST("mattermost gap: what a short wake couldn't get is asked for again; no read before it") {
    if (!haveMmServer())
        return;
    cache::WorkspaceCache::remove(app(), kKey);
    scriptBoot();
    GapEnv e;
    REQUIRE(e.connect());
    const model::ConvRef c1 = e.store.findConversation("c1");
    e.hello();
    e.open(c1, kPosts1, postsPage("c1", 1, 3));
    const int members = requests("GET", "/api/v4/users/me/teams/T1/channels/members");
    // The socket is up, the rest of the network isn't (nothing answers).
    e.gap();
    REQUIRE(pumpUntil([&] { return requests("GET", kPosts1) == 2; }));
    app().pump(100);
    // The list has it on screen and says it is read: the server would take
    // the missing ones for read too.
    e.be->markRead(c1, e.store.conversation(c1).messages.back().ts);
    app().pump(1000);
    CHECK(requests("POST", kView) == 0);
    answer(kPosts1, postsPage("c1", 1, 4));
    answer(
        "/api/v4/users/me/teams/T1/channels",
        R"([{"id":"c1","type":"O","team_id":"T1","name":"town-square","display_name":"Back","delete_at":0}])"
    );
    answer(
        "/api/v4/users/me/teams/T1/channels/members",
        R"([{"channel_id":"c1","user_id":"U1","last_viewed_at":0}])"
    );
    REQUIRE(pumpUntil([&] { return has(e.store, "c1", "msg 4"); }));
    REQUIRE(pumpUntil([&] { return e.store.conversation(c1).name == "Back"; })); // and the counts
    CHECK(requests("GET", "/api/v4/users/me/teams/T1/channels/members") > members);
    app().pump(1000);
    CHECK(requests("POST", kView) == 0); // the new one is marked as it is seen
    // Nothing new after a gap: the read that waited goes out.
    answer(kPosts1, postsPage("c1", 1, 4));
    e.gap();
    e.be->markRead(c1, e.store.conversation(c1).messages.back().ts);
    REQUIRE(pumpUntil([&] { return requests("POST", kView) == 1; }));
    e.be.reset();
    cache::WorkspaceCache::remove(app(), kKey);
}

TEST("mattermost gap: a long one leaves no hole between the old messages and the new") {
    if (!haveMmServer())
        return;
    cache::WorkspaceCache::remove(app(), kKey);
    scriptBoot();
    GapEnv e;
    REQUIRE(e.connect());
    const model::ConvRef c1 = e.store.findConversation("c1");
    e.hello();
    e.open(c1, kPosts1, postsPage("c1", 1, 3));
    // 130 more: three pages, back to the ones held.
    answer(kPosts1, postsPage("c1", 74, 133));
    answer(kPosts1, postsPage("c1", 14, 73));
    answer(kPosts1, postsPage("c1", 1, 13));
    e.gap();
    REQUIRE(pumpUntil([&] { return e.count(c1) == 133; }));
    app().pump(50);
    CHECK(requests("GET", kPosts1) == 4); // the first, and these
    const auto &list = e.store.conversation(c1).messages;
    for (size_t n = 0; n < list.size(); ++n)
        CHECK_STR(list[n].text, "msg " + str::number(n + 1));
    e.be.reset();
    cache::WorkspaceCache::remove(app(), kKey);
}

TEST("mattermost socket: silent for a whole round it is replaced; an answer keeps it") {
    if (!haveMmServer())
        return;
    cache::WorkspaceCache::remove(app(), kKey);
    scriptBoot();
    TwoTeams t;
    REQUIRE(t.connectBoth());
    const auto session = t.pool.front().lock();
    REQUIRE(session);
    t.b1->socketFrameForTest(R"({"event":"hello"})");
    REQUIRE(session->live());
    t.b1->checkAliveForTest(); // it said hello since
    CHECK(session->live());
    t.b1->socketFrameForTest(R"({"status":"OK","data":{"text":"pong"},"seq_reply":1})");
    t.b1->checkAliveForTest();
    CHECK(session->live());
    session->networkChanged(true); // a burst of them costs nothing
    session->networkChanged(true);
    CHECK(session->live());
    t.b1->checkAliveForTest(); // not a word since
    CHECK_FALSE(session->live());
}
