// The app's real signed-in-account path, using only an isolated fake Slack.
#include "app/agent_cli/live.h"
#include "app/agent_cli/request.h"
#include "base/file.h"
#include "base/process.h"
#include "app/model/store.h"
#include "app/slack/slack_backend.h"
#include "prim/fn.h"
#include "support/fake_slack_server.h"
#include "support/test.h"

#ifndef _WIN32
#include <algorithm>
#include <atomic>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <thread>

namespace {

void script(std::string_view method, std::string_view responses) {
    fakeslack::ctl(
        "POST",
        "/_ctl/script",
        std::string(R"({"method":")") + std::string(method) + R"(","responses":)" +
            std::string(responses) + "}"
    );
}
int calls(std::string_view method) {
    json::Document log;
    log.parse(fakeslack::ctl("GET", "/_ctl/log").body);
    int count = 0;
    for (auto row : log.root())
        if (row["method"].str() == method)
            ++count;
    return count;
}

struct Desktop {
    model::Store                         store;
    net::Client                          client{fakeslack::app()};
    std::unique_ptr<slack::SlackBackend> backend;
    agent_cli::Result                    result{};
    json::Document                       output;
    bool                                 done = false;
    Desktop() {
        fakeslack::ctl("POST", "/_ctl/reset");
        store.workspaceId = "T01";
        slack::Credentials fixture;
        fixture.teamId = "T01";
        fixture.token  = "fixture";
        backend = std::make_unique<slack::SlackBackend>(store, fakeslack::app(), client, fixture);
        script(
            "auth.test",
            R"([{"ok":true,"team_id":"T01","user_id":"U01","url":"https://example.slack.com/"}])"
        );
    }
    void start(
        std::string_view                                 args,
        prim::Fn<bool()>                                 active = {},
        std::shared_ptr<const agent_cli::DownloadAccess> files  = {}
    ) {
        json::Document request;
        REQUIRE(request.parse(std::string(R"({"workspace":"T01",)") + std::string(args) + "}"));
        agent_cli::runLive(
            *backend,
            "T01",
            request.root(),
            [&](agent_cli::Result r) {
                result = std::move(r);
                done   = true;
            },
            std::move(active),
            std::move(files)
        );
    }
    bool finish() {
        return fakeslack::pumpUntil([&] { return done; }) && output.parse(result.json);
    }
};
} // namespace

TEST("agent_cli_live: history uses the bound account and returns Slack pagination") {
    REQUIRE(!fakeslack::server().empty());
    Desktop     desktop;
    model::User author;
    author.id       = "U02";
    author.name     = "fixture";
    author.realName = "Fixture Author";
    desktop.store.addUser(std::move(author));
    script(
        "conversations.history",
        R"([{"ok":true,"messages":[{"ts":"1700000000.012345","user":"U02","text":"live"}],"response_metadata":{"next_cursor":"page-2"}}])"
    );
    desktop.start(R"("action":"read","channel":"C01","limit":1)");
    REQUIRE(desktop.finish());
    CHECK(desktop.result.code == 0);
    CHECK_STR(desktop.output.root()["self_id"].str(), "U01");
    CHECK_STR(desktop.output.root()["messages"][0]["text"].str(), "live");
    CHECK_STR(desktop.output.root()["messages"][0]["username"].str(), "fixture");
    CHECK_STR(desktop.output.root()["messages"][0]["real_name"].str(), "Fixture Author");
    CHECK(calls("users.info") == 0);
    CHECK_STR(desktop.output.root()["next_cursor"].str(), "page-2");
    CHECK(calls("conversations.history") == 1);
}

TEST("agent_cli_live: a read names the people its messages mention") {
    REQUIRE(!fakeslack::server().empty());
    Desktop     desktop;
    model::User author;
    author.id       = "U02";
    author.name     = "fixture";
    author.realName = "Fixture Author";
    desktop.store.addUser(std::move(author));
    script(
        "conversations.history",
        R"([{"ok":true,"messages":[{"ts":"1700000000.012345","user":"U01","text":"<@U02> and <@U02|x> and <@U09>"},{"ts":"1700000000.012346","user":"U01","text":"nobody"}]}])"
    );
    desktop.start(R"("action":"read","channel":"C01","limit":2)");
    REQUIRE(desktop.finish());
    const auto messages = desktop.output.root()["messages"];
    CHECK_STR(json::write(messages[0]["mentions"]), R"({"U02":"Fixture Author"})");
    CHECK_STR(messages[0]["text"].str(), "<@U02> and <@U02|x> and <@U09>");
    CHECK(!messages[1].has("mentions"));
}

TEST("agent_cli_live: a read includes what blocks and attachments add to the text") {
    REQUIRE(!fakeslack::server().empty());
    Desktop desktop;
    script(
        "conversations.history",
        R"([{"ok":true,"messages":[
          {"ts":"1700000000.000001","bot_id":"B01","text":"Deploy failed","attachments":[{"title":"api-gateway","text":"exit code 137","fields":[{"title":"Region","value":"eu-west"}],"fallback":"Deploy failed: api-gateway"}]},
          {"ts":"1700000000.000002","user":"U01","text":"see https://example.com/a","attachments":[{"from_url":"https://example.com/a","title":"Example","text":"A page preview"}]},
          {"ts":"1700000000.000003","user":"U01","text":"typed *bold* text","blocks":[{"type":"rich_text","elements":[{"type":"rich_text_section","elements":[{"type":"text","text":"typed "},{"type":"text","text":"bold","style":{"bold":true}},{"type":"text","text":" text"}]}]}]},
          {"ts":"1700000000.000004","bot_id":"B01","text":"Build 12","blocks":[{"type":"section","text":{"type":"mrkdwn","text":"Build 12"}},{"type":"section","text":{"type":"mrkdwn","text":"3 tests failed"}}]}
        ]}])"
    );
    desktop.start(R"("action":"read","channel":"C01","limit":4)");
    REQUIRE(desktop.finish());
    const auto messages = desktop.output.root()["messages"];
    CHECK_STR(
        messages[0]["text"].str(), "Deploy failed\napi-gateway\nexit code 137\nRegion: eu-west"
    );
    CHECK_STR(messages[1]["text"].str(), "see https://example.com/a");
    CHECK_STR(messages[2]["text"].str(), "typed *bold* text");
    CHECK_STR(messages[3]["text"].str(), "Build 12\n3 tests failed");
}

TEST("agent_cli_live: reads share one sign-in check, changes and status repeat it") {
    REQUIRE(!fakeslack::server().empty());
    Desktop     desktop;
    const char *identity =
        R"({"ok":true,"team_id":"T01","user_id":"U01","url":"https://example.slack.com/"})";
    script("auth.test", std::string("[") + identity + "," + identity + "," + identity + "]");
    script(
        "conversations.history",
        R"([{"ok":true,"messages":[{"ts":"1700000000.012345","user":"U02","text":"one"}]},{"ok":true,"messages":[{"ts":"1700000000.012345","user":"U02","text":"two"}]},{"ok":false,"error":"invalid_auth"},{"ok":true,"messages":[]}])"
    );
    const auto read = [&] {
        desktop.done = false;
        desktop.start(R"("action":"read","channel":"C01","limit":1)");
        REQUIRE(desktop.finish());
    };
    read();
    CHECK(calls("auth.test") == 1);
    read();
    CHECK(desktop.result.code == 0);
    CHECK_STR(desktop.output.root()["self_id"].str(), "U01");
    CHECK_STR(desktop.output.root()["workspace_host"].str(), "example.slack.com");
    CHECK_STR(desktop.output.root()["messages"][0]["text"].str(), "two");
    CHECK(calls("auth.test") == 1);
    CHECK(calls("conversations.history") == 2);

    desktop.done = false;
    desktop.start(R"("action":"status")");
    REQUIRE(desktop.finish());
    CHECK(calls("auth.test") == 2);

    // Slack refusing the read as signed out is reported as such, and the next read checks again.
    read();
    CHECK(desktop.result.code == 12);
    CHECK(calls("auth.test") == 2);
    read();
    CHECK(desktop.result.code == 0);
    CHECK(calls("auth.test") == 3);

    // Another account of the same workspace never inherits the answer.
    Desktop other;
    script("conversations.history", R"([{"ok":true,"messages":[]}])");
    other.start(R"("action":"read","channel":"C01","limit":1)");
    REQUIRE(other.finish());
    CHECK(calls("auth.test") == 1);
}

TEST("agent_cli_live: a confirmed send is never replayed on a redirect") {
    REQUIRE(!fakeslack::server().empty());
    Desktop desktop;
    script("conversations.info", R"([{"ok":true,"channel":{"id":"C01","is_member":true}}])");
    script(
        "chat.postMessage",
        R"([{"__status":307,"__headers":{"Location":"/api/chat.postMessage"}},{"ok":true}])"
    );
    desktop.start(R"("action":"send","channel":"C01","text":"test","send":true)");
    REQUIRE(desktop.finish());
    CHECK(desktop.result.code == 31);
    CHECK_STR(desktop.output.root()["status"].str(), "unknown");
    CHECK(calls("chat.postMessage") == 1);
}

namespace {
// Channel C01 as the open app holds it: someone's unread message, and me.
model::ConvRef openChannel(Desktop &d) {
    model::User self;
    self.id    = "U01";
    d.store.me = d.store.addUser(std::move(self));
    model::Conversation c;
    c.id                     = "C01";
    c.name                   = "general";
    c.member                 = true;
    const model::ConvRef ref = d.store.addConversation(std::move(c));
    model::Message       m;
    m.ts   = model::parseTs("1700000000.000100");
    m.user = d.store.internUser("U02");
    m.text = "root";
    d.store.addMessage(ref, std::move(m));
    return ref;
}
constexpr const char *kMemberOfC01 =
    R"([{"ok":true,"channel":{"id":"C01","context_team_id":"T01","is_member":true}}])";
std::string posted(std::string_view thread = {}) {
    return std::string(R"({"type":"message","user":"U01","text":"test","ts":"1700000001.000200")") +
           (thread.empty() ? "" : R"(,"thread_ts":")" + std::string(thread) + "\"") +
           R"(,"blocks":[{"type":"rich_text","elements":[{"type":"rich_text_section","elements":[{"type":"text","text":"test"}]}]}]})";
}
} // namespace

TEST("agent_cli_live: a sent message is in the open conversation at once, and once") {
    REQUIRE(!fakeslack::server().empty());
    Desktop         desktop;
    const auto      c  = openChannel(desktop);
    const model::Ts ts = model::parseTs("1700000001.000200");
    script("conversations.info", kMemberOfC01);
    script(
        "chat.postMessage",
        R"([{"ok":true,"channel":"C01","ts":"1700000001.000200","message":)" + posted() + "}]"
    );
    // The read-back fails: Slack has taken the message all the same.
    script("conversations.history", R"([{"ok":false,"error":"internal_error"}])");
    desktop.start(R"("action":"send","channel":"C01","text":"test","send":true)");
    REQUIRE(desktop.finish());
    CHECK(desktop.result.code == 32);
    const model::Message *m = desktop.store.findMessage(c, ts);
    REQUIRE(m != nullptr);
    CHECK_STR(m->text, "test");
    CHECK(!m->pending);
    CHECK(m->user == desktop.store.me);
    CHECK(desktop.store.conversation(c).messages.size() == 2);
    CHECK(desktop.store.conversation(c).unread == 1); // the other message stays unread
    // What the poll brings later is the same message.
    script(
        "conversations.history",
        R"([{"ok":true,"messages":[)" + posted() +
            R"(,{"ts":"1700000000.000100","user":"U02","text":"root"}]}])"
    );
    bool loaded = false;
    desktop.backend->loadHistory(c, 0, [&](bool, const std::string &) { loaded = true; });
    REQUIRE(fakeslack::pumpUntil([&] { return loaded; }));
    CHECK(desktop.store.conversation(c).messages.size() == 2);
}

TEST("agent_cli_live: a sent reply is in the open thread at once") {
    REQUIRE(!fakeslack::server().empty());
    Desktop         desktop;
    const auto      c    = openChannel(desktop);
    const model::Ts root = model::parseTs("1700000000.000100");
    model::Message  first;
    first.ts       = model::parseTs("1700000000.000150");
    first.threadTs = root;
    first.user     = desktop.store.internUser("U02");
    first.text     = "first";
    desktop.store.addMessage(c, std::move(first));
    script("conversations.info", kMemberOfC01);
    // The CLI looks the thread's root up before it posts.
    script(
        "conversations.history",
        R"([{"ok":true,"messages":[{"ts":"1700000000.000100","user":"U02","text":"root"}]}])"
    );
    script(
        "conversations.replies",
        R"([{"ok":true,"messages":[{"ts":"1700000000.000100","thread_ts":"1700000000.000100","user":"U02","text":"root"},)" +
            posted("1700000000.000100") + "]}]"
    );
    script(
        "chat.postMessage",
        R"([{"ok":true,"channel":"C01","ts":"1700000001.000200","message":)" +
            posted("1700000000.000100") + "}]"
    );
    desktop.start(
        R"("action":"send","channel":"C01","thread":"1700000000.000100","text":"test","send":true)"
    );
    REQUIRE(desktop.finish());
    CHECK(calls("chat.postMessage") == 1);
    const auto *replies = desktop.store.replies(c, root);
    REQUIRE(replies != nullptr);
    REQUIRE(replies->size() == 2);
    CHECK_STR(replies->back().text, "test");
    CHECK(desktop.store.conversation(c).messages.size() == 1); // not in the channel
    CHECK(desktop.store.findMessage(c, root)->replyCount == 2);
}

TEST("agent_cli_live: a refused or uncertain send shows nothing") {
    REQUIRE(!fakeslack::server().empty());
    for (const char *answer :
         {R"([{"ok":false,"error":"restricted_action"}])",
          R"([{"__status":307,"__headers":{"Location":"/api/chat.postMessage"}}])"}) {
        Desktop    desktop;
        const auto c = openChannel(desktop);
        script("conversations.info", kMemberOfC01);
        script("chat.postMessage", answer);
        desktop.start(R"("action":"send","channel":"C01","text":"test","send":true)");
        REQUIRE(desktop.finish());
        CHECK(desktop.result.code != 0);
        CHECK(calls("chat.postMessage") == 1);
        CHECK(desktop.store.conversation(c).messages.size() == 1);
    }
}

TEST("agent_cli_live: an edit changes the message on screen at once") {
    REQUIRE(!fakeslack::server().empty());
    Desktop        desktop;
    const auto     c = openChannel(desktop);
    model::Message mine;
    mine.ts   = model::parseTs("1700000001.000200");
    mine.user = desktop.store.me;
    mine.text = "tset";
    desktop.store.addMessage(c, std::move(mine));
    script("conversations.info", kMemberOfC01);
    script(
        "conversations.history",
        R"([{"ok":true,"messages":[{"ts":"1700000001.000200","user":"U01","text":"tset"}]}])"
    );
    script(
        "chat.update",
        R"([{"ok":true,"channel":"C01","ts":"1700000001.000200","message":)" + posted() + "}]"
    );
    desktop.start(
        R"("action":"edit","channel":"C01","ts":"1700000001.000200","text":"test","apply":true)"
    );
    REQUIRE(desktop.finish());
    CHECK(calls("chat.update") == 1);
    const model::Message *m = desktop.store.findMessage(c, model::parseTs("1700000001.000200"));
    REQUIRE(m != nullptr);
    CHECK_STR(m->text, "test");
    CHECK(m->edited);
}

TEST("agent_cli_live: a synced draft is changed once and verified") {
    REQUIRE(!fakeslack::server().empty());
    Desktop desktop;
    script(
        "conversations.info",
        R"([{"ok":true,"channel":{"id":"C01","context_team_id":"T01","is_member":true}}])"
    );
    script(
        "drafts.list",
        R"([{"ok":true,"drafts":[]},{"ok":true,"drafts":[{"id":"Dr01","last_updated_ts":"1700000000.999000","destinations":[{"channel_id":"C01"}],"blocks":[{"type":"rich_text","elements":[{"type":"rich_text_section","elements":[{"type":"text","text":"test"}]}]}]}]}])"
    );
    script("drafts.create", R"([{"ok":true,"draft":{"id":"Dr01"}}])");
    desktop.start(R"("action":"draft create","channel":"C01","text":"test","apply":true)");
    REQUIRE(desktop.finish());
    CHECK(desktop.result.code == 0);
    CHECK_STR(desktop.output.root()["drafts"][0]["id"].str(), "Dr01");
    CHECK(desktop.output.root()["text_matches"].boolean());
    CHECK(calls("drafts.create") == 1);
}

TEST("agent_cli_live: cancellation and sign-out before dispatch prevent a change") {
    REQUIRE(!fakeslack::server().empty());
    for (const bool signOut : {false, true}) {
        Desktop d;
        bool    active = true;
        d.start(R"("action":"draft create","channel":"C01","text":"test","apply":true)", [&] {
            return active;
        });
        if (signOut)
            d.backend.reset();
        else
            active = false;
        REQUIRE(d.finish());
        CHECK(d.result.code == (signOut ? 12 : 30));
        CHECK(calls("auth.test") == 0);
        CHECK(calls("drafts.create") == 0);
    }
}

#if defined(MSGA_SLACK_CLI) && defined(__linux__)
TEST("agent_cli_live: the command line reads history and writes one verified draft") {
    REQUIRE(!fakeslack::server().empty());
    Desktop    desktop;
    const auto dir = base::test::makeTempDir("msga-cli-smoke-");
    REQUIRE(!dir.empty());
    // The running desktop's end of the instance channel.
    sockaddr_un address{.sun_family = AF_UNIX, .sun_path = {}};
    file::join(dir, "plat-msga.sock").copy(address.sun_path, sizeof address.sun_path - 1);
    const int listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
    REQUIRE(::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof address) == 0);
    REQUIRE(::listen(listener, 4) == 0);
    ::fcntl(listener, F_SETFL, O_NONBLOCK);
    script(
        "auth.test",
        R"([{"ok":true,"team_id":"T01","user_id":"U01"},{"ok":true,"team_id":"T01","user_id":"U01"},{"ok":true,"team_id":"T01","user_id":"U01"}])"
    );
    script(
        "conversations.history",
        R"([{"ok":true,"messages":[{"ts":"1700000000.012345","user":"U02","text":"from history"}]}])"
    );
    script("conversations.info", R"([{"ok":true,"channel":{"id":"C01","is_member":true}}])");
    script(
        "drafts.list",
        R"([{"ok":true,"drafts":[]},{"ok":true,"drafts":[{"id":"Dr01","last_updated_ts":"1700000000.999000","destinations":[{"channel_id":"C01"}],"blocks":[{"type":"rich_text","elements":[{"type":"rich_text_section","elements":[{"type":"text","text":"local fixture"}]}]}]}]}])"
    );
    script("drafts.create", R"([{"ok":true,"draft":{"id":"Dr01"}}])");
    script(
        "conversations.list", R"([{"ok":true,"channels":[{"id":"C01","name":"fixture-channel"}]}])"
    );
    const auto run = [&](std::vector<std::string> arguments, std::string input = {}) {
        base::RunOptions options;
        options.input     = std::move(input);
        options.timeoutMs = 10000;
        options.env = {"MSGA_CACHE_DIR=" + dir, "XDG_RUNTIME_DIR=" + dir, "XDG_CONFIG_HOME=" + dir};
        std::atomic<bool> exited = false;
        base::RunResult   result;
        std::thread       child([&] {
            result = base::run(MSGA_SLACK_CLI, arguments, options);
            exited.store(true);
        });
        const bool        completed = fakeslack::pumpUntil(
            [&] {
                if (const int peer = ::accept(listener, nullptr, nullptr); peer >= 0) {
                    char       launch[4096];
                    const auto size = ::read(peer, launch, sizeof launch);
                    CHECK(::write(peer, "A", 1) == 1);
                    ::close(peer);
                    std::string_view id(launch, size_t(std::max<ssize_t>(size, 0)));
                    id.remove_prefix(id.size() - std::min<size_t>(id.size(), 32));
                    auto req = agent_cli::takeRequest(dir, id);
                    if (CHECK(req != nullptr)) {
                        agent_cli::runLive(
                            *desktop.backend,
                            "T01",
                            req->document.root()["args"],
                            [req](agent_cli::Result response) { req->finish(response); },
                            [req] { return req->active(); }
                        );
                    }
                }
                return exited.load();
            },
            12000
        );
        child.join();
        CHECK(completed);
        CHECK(result.code == 0);
        json::Document response;
        CHECK(response.parse(std::move(result.output)));
        return response;
    };
    const auto history = run(
        {"read",
         "C01",
         "--workspace",
         "T01",
         "--live",
         "--since",
         "2023-11-14",
         "--limit",
         "1",
         "--json"}
    );
    CHECK_STR(history.root()["source"].str(), "live");
    CHECK_STR(history.root()["messages"][0]["text"].str(), "from history");
    CHECK_STR(history.root()["messages"][0]["user_id"].str(), "U02");
    const auto draft =
        run({"draft", "create", "--workspace", "T01", "--to", "C01", "--file", "-", "--apply"},
            "local fixture");
    CHECK_STR(draft.root()["status"].str(), "done");
    CHECK_STR(draft.root()["drafts"][0]["id"].str(), "Dr01");
    CHECK(draft.root()["text_matches"].boolean());
    CHECK(calls("drafts.create") == 1);
    const auto channels = run({"channels", "list", "--workspace", "T01", "--limit", "1", "--json"});
    CHECK_STR(channels.root()["channels"][0]["id"].str(), "C01");
    CHECK_STR(channels.root()["channels"][0]["name"].str(), "fixture-channel");
    ::close(listener);
}
#endif
#endif

TEST("agent_cli_live: a file download checks real files.info before any byte request") {
    REQUIRE(!fakeslack::server().empty());
    Desktop desktop;
    script(
        "files.info",
        R"([{"ok":true,"file":{"id":"F1","size":6,"channels":["COTHER"],"url_private_download":"https://files.slack.com/files-pri/T01-F1/download/hello.txt"}}])"
    );
    bool checked   = false;
    auto files     = std::make_shared<agent_cli::DownloadAccess>();
    files->allowed = [&](json::Value file) {
        checked = true;
        CHECK(file["id"].str() == "F1" && file["channels"][0].str() == "COTHER");
        return false;
    };
    desktop.start(R"("action":"files download","file":"F1")", {}, std::move(files));
    REQUIRE(desktop.finish());
    CHECK(checked && calls("files.info") == 1);
    CHECK(desktop.result.code == 30);
}
