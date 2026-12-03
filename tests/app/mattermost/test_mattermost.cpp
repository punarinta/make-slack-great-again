// Mattermost: Markdown posts ↔ the Store's mrkdwn, server addresses, the
// workspace record.
#include "app/mattermost/api.h"
#include "app/mattermost/backend.h"
#include "app/mattermost/convert.h"
#include "app/model/store.h"
#include "base/str.h"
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
    c.dms                         = true;
    const auth::WorkspaceRecord r = mattermost::toRecord(c);
    CHECK_STR(r.key(), "mattermost:T1");
    CHECK_STR(r.displayName, "Acme");
    const mattermost::Credentials back = mattermost::fromRecord(r);
    CHECK_STR(back.server, c.server);
    CHECK_STR(back.token, c.token);
    CHECK_STR(back.userId, c.userId);
    CHECK_STR(back.teamId, c.teamId);
    CHECK(back.dms);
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
#endif
