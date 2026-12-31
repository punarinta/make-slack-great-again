// SlackBackend's read side against the local fake Slack (tests/support/fake_slack.py
// via fake_slack_server.h): connect (roster, users, unread, stars, emoji,
// user groups), history pages, threads, the poll that delivers new
// messages, rate limits, auth errors, the Enterprise Grid fallback, and the
// JSON mappers. Nothing here talks to the real Slack. Delays are compressed
// (MSGA_SLACK_TEST_SPEEDUP) so the 5 s poll runs every 50 ms.
#include "app/slack/slack_backend.h"
#include "app/slack/session.h"
#include "app/slack/slack_json.h"
#include "support/fake_slack_server.h"
#include "base/json.h"
#include "support/test.h"

#include <cstdlib>
#include <memory>
#include <string>

#ifndef _WIN32

namespace {

using fakeslack::app;
using fakeslack::ctl;
using fakeslack::pumpUntil;
using model::ConvRef;
using model::kNoConv;
using model::Ts;

// Standing answers ({key: answer-or-list}), see fake_slack.py /_ctl/set.
void set(const std::string &json) {
    ctl("POST", "/_ctl/set", json);
}
void script(const char *method, const std::string &responses) {
    ctl("POST",
        "/_ctl/script",
        std::string("{\"method\":\"") + method + "\",\"responses\":" + responses + "}");
}

struct Log {
    json::Document doc;
    Log() { doc.parse(ctl("GET", "/_ctl/log").body, nullptr); }
    int count(std::string_view method) const {
        int n = 0;
        for (json::Value r : doc.root())
            n += r["method"].str() == method;
        return n;
    }
    // Calls of `method` whose form has field == value.
    int count(std::string_view method, std::string_view field, std::string_view value) const {
        int n = 0;
        for (json::Value r : doc.root())
            n += r["method"].str() == method && r["form"][field].str() == value;
        return n;
    }
    json::Value get(std::string_view method, int n = 0) const {
        for (json::Value r : doc.root())
            if (r["method"].str() == method && n-- == 0)
                return r;
        return {};
    }
};

// The workspace every connect test starts from: two pages of users, two of
// conversations (a channel, a muted channel, DMs incl. a Slack Connect peer
// users.list never lists, a group DM known only by its mpdm- name).
const char *kWorkspace = R"({
 "auth.test": {"ok": true, "user_id": "UME", "team_id": "T1", "team": "Lumen",
               "url": "https://lumen.slack.com/"},
 "users.list": {"ok": true, "members": [
     {"id": "UME", "name": "me", "profile": {"real_name": "Me Myself"}},
     {"id": "UMIRA", "name": "mira", "tz_offset": 3600,
      "profile": {"real_name": "Mira Okafor", "image_72": "https://a/mira72.png",
                  "status_emoji": ":palm_tree:", "status_text": "away"}},
     {"id": "UJONAS", "name": "jonas", "profile": {"display_name": "Jonas"}}],
   "response_metadata": {"next_cursor": "p2"}},
 "users.list?cursor=p2": {"ok": true, "members": [
     {"id": "UBOT", "name": "deploybot", "is_bot": true, "profile": {}}],
   "response_metadata": {"next_cursor": ""}},
 "users.conversations": {"ok": true, "channels": [
     {"id": "C1", "name": "general", "is_channel": true, "is_member": true,
      "topic": {"value": "Company news"}, "num_members": 12},
     {"id": "D1", "is_im": true, "user": "UMIRA"}],
   "response_metadata": {"next_cursor": "c2"}},
 "users.conversations?cursor=c2": {"ok": true, "channels": [
     {"id": "D2", "is_im": true, "user": "UEXT"},
     {"id": "G1", "is_mpim": true, "name": "mpdm-me--mira--jonas-1"},
     {"id": "C2", "name": "random", "is_channel": true, "is_member": true, "is_muted": true,
      "is_ext_shared": true}],
   "response_metadata": {"next_cursor": ""}},
 "users.info?user=UEXT": {"ok": true, "user": {"id": "UEXT", "name": "ext",
     "profile": {"real_name": "Ext Partner"}, "is_stranger": true}},
 "client.counts": {"ok": true,
   "channels": [{"id": "C1", "latest": "1700000100.000000", "last_read": "1700000000.000000",
                 "mention_count": 1, "has_unreads": true}],
   "ims": [{"id": "D1", "latest": "1700000050.000000", "last_read": "1700000000.000000",
            "dm_count": 2, "has_unreads": true}],
   "mpims": []},
 "stars.list": {"ok": true, "items": [{"type": "channel", "channel": "C2"},
                                      {"type": "message", "channel": "C1", "message": {}}]},
 "emoji.list": {"ok": true, "emoji": {"party": "https://e/party.png", "yay": "alias:party"}},
 "usergroups.list": {"ok": true, "usergroups": [{"id": "S1", "users": ["UJONAS", "UME"]},
                                                {"id": "S2", "users": ["UMIRA"]}]},
 "users.getPresence": {"ok": true, "presence": "active", "online": true},
 "conversations.history": {"ok": true, "messages": [], "has_more": false}
})";

// One test's world: the fake reset to `table`, a Store and a backend.
struct Env {
    model::Store                         store;
    net::Client                          client{app()};
    std::unique_ptr<slack::SlackBackend> be;
    std::string                          lostAuth;

    explicit Env(const char *table = kWorkspace, bool session = true) {
        base::test::setEnv("MSGA_SLACK_TEST_SPEEDUP", "100");
        ctl("POST", "/_ctl/reset");
        if (table)
            set(table);
        slack::Credentials cr;
        cr.token       = session ? "xoxc-test" : "xoxp-test";
        cr.cookie      = session ? "xoxd-test" : "";
        cr.teamId      = "T1";
        be             = std::make_unique<slack::SlackBackend>(store, app(), client, cr);
        be->onAuthLost = [this](const std::string &e) { lostAuth = e; };
    }
    ~Env() {
        be.reset(); // no callback or timer of it runs afterwards
        base::test::unsetEnv("MSGA_SLACK_TEST_SPEEDUP");
    }
    bool connect(std::string *err = nullptr) {
        bool called = false, ok = false;
        be->connect([&](bool o, const std::string &e) {
            called = true;
            ok     = o;
            if (err)
                *err = e;
        });
        // done(true) comes with the conversations; these tests read the
        // users too, so wait for the whole load.
        return pumpUntil([&] { return called && !be->connecting(); }) && ok;
    }
    bool history(ConvRef c, Ts before) {
        bool called = false, ok = false;
        be->loadHistory(c, before, [&](bool o, const std::string &) {
            called = true;
            ok     = o;
        });
        return pumpUntil([&] { return called; }) && ok;
    }
    ConvRef            conv(const char *id) const { return store.findConversation(id); }
    const model::User &user(const char *id) const { return store.user(store.findUser(id)); }
    // A conversation by hand (the history/thread tests skip connect: no polls).
    ConvRef            addChannel(const char *id) {
        model::User me;
        me.id    = "UME";
        store.me = store.addUser(me);
        model::Conversation c;
        c.id   = id;
        c.name = "general";
        return store.addConversation(std::move(c));
    }
};

bool haveServer() {
    if (!fakeslack::server().empty())
        return true;
    std::fprintf(stderr, "  skip: no fake Slack (python3 missing)\n");
    return false;
}

} // namespace

TEST("slack read: connect fills users, conversations, unread, stars, emoji, groups") {
    if (!haveServer())
        return;
    Env e;
    e.store.setCustomEmoji("gone", "https://e/gone.png"); // cached, since removed
    REQUIRE(e.connect());
    CHECK_STR(e.store.workspaceName, "Lumen");
    CHECK_STR(e.store.user(e.store.me).id, "UME");
    // Both pages of users, mapped.
    const model::User &mira = e.user("UMIRA");
    CHECK_STR(mira.displayName, "Mira Okafor");
    CHECK_STR(mira.avatar, "https://a/mira72.png");
    CHECK_STR(mira.statusEmoji, "palm_tree");
    CHECK(mira.hasTz && mira.tzOffset == 3600);
    CHECK(e.user("UBOT").bot);
    // Both pages of conversations.
    REQUIRE(e.conv("C1") != kNoConv && e.conv("C2") != kNoConv && e.conv("G1") != kNoConv);
    const model::Conversation &general = e.store.conversation(e.conv("C1"));
    CHECK_STR(general.topic, "Company news");
    CHECK(general.memberCount == 12);
    CHECK(e.store.conversation(e.conv("C2")).muted);
    CHECK(e.store.conversation(e.conv("C2")).extShared);
    const model::Conversation &dm = e.store.conversation(e.conv("D1"));
    CHECK(dm.kind == model::ConvKind::Dm && dm.dmUser == e.store.findUser("UMIRA"));
    CHECK_STR(e.store.displayName(e.conv("D1")), "Mira Okafor");
    // The group DM's members come from its mpdm- name.
    CHECK(e.store.conversation(e.conv("G1")).members.size() == 3);
    CHECK_STR(e.store.displayName(e.conv("G1")), "Mira Okafor, Jonas");
    // client.counts seeds the badges: a DM's unread are all red badges.
    REQUIRE(pumpUntil([&] { return e.store.conversation(e.conv("D1")).unread == 2; }, 3000));
    CHECK(e.store.conversation(e.conv("D1")).mentions == 2);
    CHECK(general.unread == 1 && general.mentions == 1);
    CHECK(general.lastRead == model::parseTs("1700000000.000000"));
    CHECK(general.latest == model::parseTs("1700000100.000000"));
    // The DM peer users.list omits is resolved through users.info.
    REQUIRE(pumpUntil([&] { return !e.user("UEXT").placeholder; }, 3000));
    CHECK_STR(e.store.displayName(e.conv("D2")), "Ext Partner");
    CHECK(e.user("UEXT").stranger);
    // Stars (conversation stars only), custom emoji with aliases, my groups,
    // my presence.
    REQUIRE(pumpUntil([&] { return e.store.conversation(e.conv("C2")).starred; }, 3000));
    CHECK(!e.store.conversation(e.conv("C1")).starred);
    REQUIRE(pumpUntil([&] { return !e.store.emojiFor("yay").image.empty(); }, 3000));
    CHECK_STR(e.store.emojiFor("yay").image, "https://e/party.png");
    CHECK_FALSE(e.store.emojiFor("gone").resolved()); // emoji.list is the whole set
    REQUIRE(e.store.customEmojiNames().size() == 2);
    CHECK(e.store.customEmojiNames()[0] == "party" && e.store.customEmojiNames()[1] == "yay");
    REQUIRE(e.store.customEmojiImages().size() == 1);
    CHECK(e.store.customEmojiImages()[0].name == "party");
    REQUIRE(pumpUntil([&] { return e.store.myGroups.size() == 1; }, 3000));
    CHECK_STR(e.store.myGroups[0], "S1");
    REQUIRE(pumpUntil([&] { return e.be->selfPresence().loaded; }, 3000));
    CHECK(e.be->selfPresence().active && e.be->selfPresence().online);
    CHECK(e.store.user(e.store.me).active);
    // The listing parameters sent.
    Log               l;
    const json::Value list = l.get("users.conversations");
    CHECK_STR(list["form"]["types"].str(), "public_channel,private_channel,im,mpim");
    CHECK_STR(list["form"]["limit"].str(), "1000");
    CHECK_STR(list["form"]["exclude_archived"].str(), "true");
    CHECK_STR(list["form"]["team_id"].str(), "T1");
    CHECK_STR(l.get("users.conversations", 1)["form"]["cursor"].str(), "c2");
    CHECK_STR(l.get("users.list", 1)["form"]["cursor"].str(), "p2");
    CHECK_STR(l.get("usergroups.list")["form"]["include_users"].str(), "1");
    CHECK_STR(l.get("auth.test")["auth"].str(), "Bearer xoxc-test");
    CHECK_STR(l.get("auth.test")["cookie"].str(), "d=xoxd-test");
    const slack::SlackBackend::Capabilities caps = e.be->capabilities();
    CHECK(caps.threadsView && caps.messageReminders && caps.huddles && caps.memberList);
}

TEST("slack read: a users.list snapshot merges, never drops or blanks users") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return !e.user("UEXT").placeholder; }, 3000));
    // The next snapshot lacks Jonas and the external peer, and Mira's avatar.
    set(R"({"users.list": {"ok": true, "members": [
              {"id": "UME", "name": "me", "profile": {}},
              {"id": "UMIRA", "name": "mira", "profile": {"real_name": "Mira O."}}],
            "response_metadata": {"next_cursor": ""}}})");
    // A new backend on the same Store: this run's list doesn't stand in.
    slack::Credentials cr;
    cr.token  = "xoxc-test";
    cr.cookie = "xoxd-test";
    cr.teamId = "T1";
    e.be      = std::make_unique<slack::SlackBackend>(e.store, app(), e.client, cr);
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return !e.be->connecting(); }, 3000));
    CHECK_STR(e.user("UMIRA").displayName, "Mira O.");
    CHECK_STR(e.user("UMIRA").avatar, "https://a/mira72.png"); // kept
    CHECK(!e.user("UJONAS").placeholder);
    CHECK_STR(e.user("UJONAS").displayName, "Jonas");
    CHECK_STR(e.user("UEXT").displayName, "Ext Partner");
}

TEST("slack read: history pages arrive oldest first, hasMoreBefore follows has_more") {
    if (!haveServer())
        return;
    Env           e(nullptr);
    const ConvRef c = e.addChannel("C1");
    script("conversations.history", R"([
      {"ok": true, "has_more": true, "messages": [
        {"type": "message", "ts": "1700000300.000300", "bot_id": "B1", "username": "Deploys",
         "text": "fallback", "subtype": "bot_message",
         "bot_profile": {"name": "deploy", "icons": {"image_48": "https://b/48.png"}},
         "blocks": [{"type": "header", "text": {"type": "plain_text", "text": "Deployed <3"}},
                    {"type": "section", "text": {"type": "mrkdwn", "text": "build *42*"}}]},
        {"type": "message", "ts": "1700000200.000200", "user": "UMIRA", "text": "pic",
         "edited": {"user": "UMIRA"}, "thread_ts": "1700000200.000200", "reply_count": 2,
         "latest_reply": "1700000250.000000", "reply_users": ["UJONAS"],
         "reactions": [{"name": "tada", "count": 3, "users": ["UME", "UJONAS"]}],
         "files": [{"id": "F1", "name": "cat.png", "mimetype": "image/png", "pretty_type": "PNG",
                    "url_private": "https://files/cat.png", "thumb_360": "https://files/cat360.png",
                    "thumb_720": "https://files/cat720.png", "original_w": 1600, "original_h": 900,
                    "size": 12345},
                   {"id": "F2", "name": "Terms", "mimetype": "application/vnd.google-apps.document",
                    "pretty_type": "Google Docs", "is_external": true, "external_type": "gdrive",
                    "external_url": "https://docs.google.com/document/d/X/edit",
                    "url_private": "https://docs.google.com/document/d/X/edit",
                    "permalink": "https://t.slack.com/files/UMIRA/F2/terms", "size": 273}],
         "attachments": [{"from_url": "https://news/x", "title": "News", "service_name": "News",
                          "color": "3FCB8E", "text": "story", "thumb_url": "https://news/t.png",
                          "thumb_width": 80, "thumb_height": 60}]}]},
      {"ok": true, "has_more": false, "messages": [
        {"type": "message", "ts": "1700000100.000100", "user": "UME", "text": "first"}]}
    ])");
    REQUIRE(e.history(c, 0));
    const model::Conversation &conv = e.store.conversation(c);
    REQUIRE(conv.messages.size() == 2);
    CHECK(conv.hasMoreBefore);
    const model::Message &pic = conv.messages[0];
    CHECK(pic.ts == model::parseTs("1700000200.000200"));
    CHECK(pic.edited && pic.replyCount == 2 && !pic.isReply());
    CHECK(pic.latestReply == model::parseTs("1700000250.000000"));
    CHECK(pic.replyUsers.size() == 1 && pic.replyUsers[0] == e.store.findUser("UJONAS"));
    REQUIRE(pic.reactions.size() == 1);
    CHECK(pic.reactions[0].count == 3 && pic.reactions[0].users.size() == 2);
    REQUIRE(pic.files().size() == 2);
    CHECK_STR(pic.files()[0].path, "https://files/cat720.png");
    CHECK(pic.files()[0].isImage() && pic.files()[0].width == 1600);
    CHECK(pic.files()[0].external.empty());
    CHECK_STR(pic.files()[0].webUrl(), "https://files/cat720.png"); // no permalink: the file
    // A Google Doc opens in Google Docs, not on its Slack page.
    CHECK_STR(pic.files()[1].external, "https://docs.google.com/document/d/X/edit");
    CHECK_STR(pic.files()[1].webUrl(), "https://docs.google.com/document/d/X/edit");
    CHECK_STR(pic.files()[1].permalink, "https://t.slack.com/files/UMIRA/F2/terms");
    REQUIRE(pic.attachments().size() == 1);
    CHECK(pic.attachments()[0].linkPreview);
    CHECK_STR(pic.attachments()[0].color, "#3FCB8E");
    CHECK_STR(pic.attachments()[0].link, "https://news/x");
    CHECK_STR(pic.attachments()[0].image, "https://news/t.png");
    const model::Message &bot = conv.messages[1];
    CHECK_STR(bot.extra->botName, "Deploys");
    CHECK_STR(bot.extra->botAvatar, "https://b/48.png");
    CHECK_STR(bot.subtype(), "bot_message");
    CHECK_STR(bot.text, "*Deployed &lt;3*\nbuild *42*"); // the blocks, not the fallback
    // The older page: latest = the oldest we hold, exclusive.
    REQUIRE(e.history(c, conv.messages.front().ts));
    CHECK(conv.messages.size() == 3 && !conv.hasMoreBefore);
    CHECK_STR(conv.messages.front().text, "first");
    Log l;
    CHECK_STR(l.get("conversations.history")["form"]["limit"].str(), "50");
    CHECK(!l.get("conversations.history")["form"].has("latest"));
    CHECK_STR(l.get("conversations.history", 1)["form"]["latest"].str(), "1700000200.000200");
    CHECK_STR(l.get("conversations.history", 1)["form"]["inclusive"].str(), "false");
}

TEST("slack read: a Work Object attachment (Linear's issue card) becomes a card") {
    if (!haveServer())
        return;
    Env           e(nullptr);
    const ConvRef c = e.addChannel("C1");
    script("conversations.history", R"([
      {"ok": true, "has_more": false, "messages": [
        {"type": "message", "ts": "1700000300.000300", "bot_id": "B1", "text": "",
         "bot_profile": {"name": "Linear"},
         "attachments": [{"id": 1, "from_url": "https://linear.app/x/issue/CIT-66/docs",
          "work_object_entity": {"external_url": "https://linear.app/x/issue/CIT-66/docs",
           "product_name": "Linear",
           "layouts": {"expanded": {
             "title": {"text": "DOCS editing"}, "subtitle": {"text": "Issue CIT-66 in Linear"},
             "header_title": {"text": "Linear"},
             "product_icon": {"type": "image", "image_url": "https://a/36.png"},
             "fields": {"type": "fields", "elements": [
               {"type": "field", "label": "Status", "field_type": "rich_text",
                "rich_text": {"type": "rich_text", "elements": [{"type": "rich_text_section",
                  "elements": [{"type": "text", "text": "In Review"}]}]}},
               {"type": "field", "label": "Assignee", "field_type": "rich_text",
                "rich_text": {"type": "rich_text", "elements": [{"type": "rich_text_section",
                  "elements": [{"type": "user", "user_id": "UMIRA"}]}]}}]}}}}}]}]}
    ])");
    REQUIRE(e.history(c, 0));
    const model::Conversation &conv = e.store.conversation(c);
    REQUIRE(conv.messages.size() == 1);
    REQUIRE(conv.messages[0].attachments().size() == 1);
    const model::Attachment &a = conv.messages[0].attachments()[0];
    CHECK(a.linkPreview);
    CHECK_STR(a.title, "DOCS editing");
    CHECK_STR(a.text, "Issue CIT-66 in Linear");
    CHECK_STR(a.link, "https://linear.app/x/issue/CIT-66/docs");
    CHECK_STR(a.service, "Linear");
    CHECK_STR(a.favicon, "https://a/36.png");
    REQUIRE(a.fields.size() == 2);
    CHECK_STR(a.fields[0].title, "Status");
    CHECK_STR(a.fields[0].value, "In Review");
    CHECK_STR(a.fields[1].title, "Assignee");
    CHECK_STR(a.fields[1].value, "<@UMIRA>");
}

TEST("slack read: Work Objects with only a compact layout (several links) become cards") {
    if (!haveServer())
        return;
    Env           e(nullptr);
    const ConvRef c = e.addChannel("C1");
    script("conversations.history", R"([
      {"ok": true, "has_more": false, "messages": [
        {"type": "message", "ts": "1700000300.000300", "bot_id": "B1", "text": "",
         "bot_profile": {"name": "Linear"},
         "attachments": [
          {"id": 1, "from_url": "https://linear.app/x/issue/CIT-470/a",
           "work_object_entity": {"external_url": "https://linear.app/x/issue/CIT-470/a",
            "product_name": "Linear",
            "layouts": {"compact": {
              "title": {"text": "Hide the button"}, "subtitle": {"text": "Issue CIT-470 in Linear"},
              "header_title": {"text": "Linear"},
              "product_icon": {"type": "image", "image_url": "https://a/36.png"}}}}},
          {"id": 2, "from_url": "https://linear.app/x/issue/CIT-467/b",
           "work_object_entity": {"external_url": "https://linear.app/x/issue/CIT-467/b",
            "product_name": "Linear",
            "layouts": {"compact": {
              "title": {"text": "Cancel return trip"}, "subtitle": {"text": "Issue CIT-467 in Linear"},
              "header_title": {"text": "Linear"}}}}}]}]}
    ])");
    REQUIRE(e.history(c, 0));
    const model::Conversation &conv = e.store.conversation(c);
    REQUIRE(conv.messages.size() == 1);
    REQUIRE(conv.messages[0].attachments().size() == 2);
    const model::Attachment &a = conv.messages[0].attachments()[0];
    CHECK_STR(a.title, "Hide the button");
    CHECK_STR(a.text, "Issue CIT-470 in Linear");
    CHECK_STR(a.link, "https://linear.app/x/issue/CIT-470/a");
    CHECK_STR(a.service, "Linear");
    CHECK_STR(a.favicon, "https://a/36.png");
    const model::Attachment &b = conv.messages[0].attachments()[1];
    CHECK_STR(b.title, "Cancel return trip");
    CHECK_STR(b.text, "Issue CIT-467 in Linear");
    CHECK_STR(b.link, "https://linear.app/x/issue/CIT-467/b");
}

TEST("slack read: a thread loads every replies page and refreshes its root") {
    if (!haveServer())
        return;
    Env            e(nullptr);
    const ConvRef  c    = e.addChannel("C1");
    const Ts       root = model::parseTs("1700000200.000200");
    model::Message m;
    m.ts       = root;
    m.threadTs = root;
    m.text     = "root";
    std::vector<model::Message> page;
    page.push_back(std::move(m));
    e.store.addPage(c, std::move(page));
    script("conversations.replies", R"([
      {"ok": true, "has_more": true, "response_metadata": {"next_cursor": "r2"}, "messages": [
        {"type": "message", "ts": "1700000200.000200", "thread_ts": "1700000200.000200",
         "user": "UMIRA", "text": "root", "reply_count": 2, "latest_reply": "1700000400.000000",
         "reply_users": ["UJONAS", "UMIRA"]},
        {"type": "message", "ts": "1700000300.000000", "thread_ts": "1700000200.000200",
         "user": "UJONAS", "text": "one"}]},
      {"ok": true, "messages": [
        {"type": "message", "ts": "1700000400.000000", "thread_ts": "1700000200.000200",
         "user": "UMIRA", "text": "two", "subtype": "thread_broadcast"}]}
    ])");
    // One saved before it was loaded.
    e.store.setSaved(c, model::parseTs("1700000300.000000"), true, 0, 5);
    bool called = false, ok = false;
    e.be->loadThread(c, root, [&](bool o, const std::string &) {
        called = true;
        ok     = o;
    });
    REQUIRE(pumpUntil([&] { return called; }) && ok);
    const std::vector<model::Message> *replies = e.store.replies(c, root);
    REQUIRE(replies && replies->size() == 2);
    CHECK_STR((*replies)[0].text, "one");
    CHECK((*replies)[0].saved && !(*replies)[1].saved);
    CHECK_STR((*replies)[1].text, "two");
    CHECK((*replies)[1].threadTs == root);
    const model::Message *r = e.store.findMessage(c, root);
    REQUIRE(r);
    CHECK(r->replyCount == 2 && r->replyUsers.size() == 2);
    CHECK(e.store.conversation(c).messages.size() == 1); // replies stay in the thread
    Log l;
    CHECK_STR(l.get("conversations.replies", 1)["form"]["cursor"].str(), "r2");
    CHECK_STR(l.get("conversations.replies")["form"]["ts"].str(), "1700000200.000200");
}

// A reply also sent to the channel is a top-level message in the channel's
// history: it stays there, remembering its thread's root ("Replied to a
// thread: …").
TEST("slack read: a reply also sent to the channel keeps its thread's root in the channel") {
    if (!haveServer())
        return;
    Env           e(nullptr);
    const ConvRef c = e.addChannel("C1");
    script("conversations.history", R"([
      {"ok": true, "has_more": false, "messages": [
        {"type": "message", "ts": "1700000300.000000", "thread_ts": "1700000200.000200",
         "user": "UME", "text": "It works it works!", "subtype": "thread_broadcast"},
        {"type": "message", "ts": "1700000200.000200", "thread_ts": "1700000200.000200",
         "user": "UMIRA", "text": "the root", "reply_count": 1}]}
    ])");
    REQUIRE(e.history(c, 0));
    const model::Conversation &conv = e.store.conversation(c);
    REQUIRE(conv.messages.size() == 2);
    const model::Message &copy = conv.messages[1];
    CHECK_STR(copy.text, "It works it works!");
    CHECK(copy.threadTs == 0); // in the channel's list, not the thread's
    REQUIRE(copy.extra);
    CHECK(copy.extra->broadcastRoot == model::parseTs("1700000200.000200"));
    CHECK(!conv.messages[0].extra || conv.messages[0].extra->broadcastRoot == 0);
}

// The thread download relies on it: one failed page fails the whole load
// (no partial thread reported as complete), and a looping cursor ends.
TEST("slack read: a failed replies page fails the thread load; a looping cursor stops") {
    if (!haveServer())
        return;
    Env           e(nullptr);
    const ConvRef c    = e.addChannel("C1");
    const Ts      root = model::parseTs("1700000200.000200");
    script("conversations.replies", R"([
      {"ok": true, "has_more": true, "response_metadata": {"next_cursor": "r2"}, "messages": [
        {"type": "message", "ts": "1700000200.000200", "thread_ts": "1700000200.000200",
         "user": "UMIRA", "text": "root", "reply_count": 3},
        {"type": "message", "ts": "1700000300.000000", "thread_ts": "1700000200.000200",
         "user": "UJONAS", "text": "one"}]},
      {"ok": false, "error": "thread_not_found"}
    ])");
    bool        called = false, ok = true;
    std::string err;
    e.be->loadThread(c, root, [&](bool o, const std::string &er) {
        called = true;
        ok     = o;
        err    = er;
    });
    REQUIRE(pumpUntil([&] { return called; }));
    CHECK(!ok);
    CHECK_STR(err, "thread_not_found");
    const std::vector<model::Message> *replies = e.store.replies(c, root);
    CHECK(!replies || replies->empty()); // the first page is not kept as the thread
    CHECK(Log().count("conversations.replies") == 2);

    // A server repeating its next_cursor forever (the table's answer sticks).
    set(R"({"conversations.replies": {"ok": true, "messages": [],
              "response_metadata": {"next_cursor": "again"}}})");
    called = false;
    e.be->loadThread(c, root, [&](bool o, const std::string &er) {
        called = true;
        ok     = o;
        err    = er;
    });
    REQUIRE(pumpUntil([&] { return called; }, 30000));
    CHECK(!ok);
    CHECK_STR(err, "page_limit");
    CHECK(Log().count("conversations.replies") == 2 + 400);
}

TEST("slack read: the open chat's poll delivers new messages and deletions") {
    if (!haveServer())
        return;
    Env e;
    set(R"({"conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
              {"type": "message", "ts": "1700000100.000000", "user": "UJONAS", "text": "old"}]}})");
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(e.history(c, 0));
    REQUIRE(pumpUntil([&] { return e.store.conversation(c).unread == 1; }, 3000)); // seeded
    e.be->setActiveConversation(c, 0);
    // Someone mentions me: the poll delivers it as a live message (badge up).
    set(R"({"conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
              {"type": "message", "ts": "1700000200.000000", "user": "UMIRA", "text": "hi <@UME>"},
              {"type": "message", "ts": "1700000100.000000", "user": "UJONAS", "text": "old"}]}})");
    const Ts hi = model::parseTs("1700000200.000000");
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, hi) != nullptr; }, 3000));
    CHECK(e.store.conversation(c).unread == 2);
    CHECK(e.store.conversation(c).mentions == 2);
    CHECK(e.store.conversation(c).latest == hi);
    // Edited elsewhere: the head page merges it in place.
    set(R"({"conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
              {"type": "message", "ts": "1700000200.000000", "user": "UMIRA",
               "text": "hi <@UME>!", "edited": {"user": "UMIRA"}},
              {"type": "message", "ts": "1700000100.000000", "user": "UJONAS", "text": "old"}]}})");
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, hi)->edited; }, 3000));
    CHECK_STR(e.store.findMessage(c, hi)->text, "hi <@UME>!");
    CHECK(e.store.conversation(c).unread == 2); // an edit is not news
    // Deleted elsewhere: gone from the head page, so gone here.
    set(R"({"conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
              {"type": "message", "ts": "1700000100.000000", "user": "UJONAS", "text": "old"}]}})");
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, hi) == nullptr; }, 3000));
}

TEST("slack read: the poll dropping a channel's copy leaves the thread its reply") {
    if (!haveServer())
        return;
    Env e;
    set(
        R"({"conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
              {"type": "message", "ts": "1700000300.000000", "user": "UMIRA", "text": "newest"},
              {"type": "message", "ts": "1700000100.000000", "user": "UJONAS", "text": "root"}]}})"
    );
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(e.history(c, 0));
    // Not on the page: an app's reply with files before its chat.update landed.
    model::Message m;
    m.ts          = model::parseTs("1700000200.000000");
    m.threadTs    = model::parseTs("1700000100.000000");
    m.user        = e.store.me;
    m.text        = "both";
    const Ts ts   = m.ts;
    const Ts root = m.threadTs;
    e.store.addBroadcast(c, std::move(m));
    REQUIRE(e.store.indexOf(c, ts) != SIZE_MAX);
    e.be->setActiveConversation(c, 0);
    REQUIRE(pumpUntil([&] { return e.store.indexOf(c, ts) == SIZE_MAX; }, 3000));
    CHECK(e.store.indexOf(c, ts, root) == 0);
}

// The head page the open chat's poll gets, unchanged between polls.
constexpr const char *kSteadyPage = R"({"conversations.history?channel=C1": {"ok": true,
    "has_more": false, "messages": [
      {"type": "message", "ts": "1700000300.000000", "user": "UMIRA", "text": "three"},
      {"type": "message", "ts": "1700000100.000000", "user": "UJONAS", "text": "one"}]}})";

// A message as the socket would add it: held, not pending.
void addHeld(Env &e, ConvRef c, const char *ts, const char *text) {
    model::Message m;
    m.ts   = model::parseTs(ts);
    m.user = e.store.internUser("UJONAS");
    m.text = text;
    e.store.addMessage(c, std::move(m));
}

TEST("slack read: an unchanged head page still speaks for what we hold") {
    if (!haveServer())
        return;
    Env e;
    set(kSteadyPage);
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(e.history(c, 0));
    e.be->setActiveConversation(c, 0);
    fakeslack::pumpFor(300); // a few polls of the same page
    // Something here the server's page doesn't have, inside its span: the
    // next poll's page (byte for byte the one before) still takes it away.
    const Ts two = model::parseTs("1700000200.000000");
    addHeld(e, c, "1700000200.000000", "two");
    REQUIRE(e.store.findMessage(c, two) != nullptr);
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, two) == nullptr; }, 3000));
    CHECK(e.store.findMessage(c, model::parseTs("1700000300.000000")) != nullptr);
}

TEST("slack read: back in a chat, an unchanged head page still speaks for what changed meanwhile") {
    if (!haveServer())
        return;
    Env e;
    set(kSteadyPage);
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1"), other = e.conv("C2");
    REQUIRE(e.history(c, 0));
    e.be->setActiveConversation(c, 0);
    fakeslack::pumpFor(300);
    e.be->setActiveConversation(other, 0);
    fakeslack::pumpFor(100);
    const Ts two = model::parseTs("1700000200.000000");
    addHeld(e, c, "1700000200.000000", "two"); // while another chat was open
    e.be->setActiveConversation(c, 0);
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, two) == nullptr; }, 3000));
}

TEST("slack read: an open thread that hasn't caught up is re-read on each poll") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    const ConvRef c    = e.conv("C1");
    const Ts      root = model::parseTs("1700000200.000200");
    // The root on the head page says two replies; the replies read gives one
    // (Slack's replies index lagging): the head page never changes.
    set(R"({"conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
              {"type": "message", "ts": "1700000200.000200", "thread_ts": "1700000200.000200",
               "user": "UMIRA", "text": "root", "reply_count": 2,
               "latest_reply": "1700000400.000000"}]},
            "conversations.replies": {"ok": true, "messages": [
              {"type": "message", "ts": "1700000200.000200", "thread_ts": "1700000200.000200",
               "user": "UMIRA", "text": "root", "reply_count": 2,
               "latest_reply": "1700000400.000000"},
              {"type": "message", "ts": "1700000300.000000", "thread_ts": "1700000200.000200",
               "user": "UJONAS", "text": "one"}]}})");
    REQUIRE(e.history(c, 0));
    bool loaded = false;
    e.be->loadThread(c, root, [&](bool, const std::string &) { loaded = true; });
    REQUIRE(pumpUntil([&] { return loaded; }));
    e.be->setActiveConversation(c, root);
    const int reads0 = Log().count("conversations.replies", "limit", "50");
    fakeslack::pumpFor(1000);
    CHECK(Log().count("conversations.replies", "limit", "50") >= reads0 + 3);
    // The index catches up: the reply comes, and the re-reading stops.
    set(R"({"conversations.replies": {"ok": true, "messages": [
              {"type": "message", "ts": "1700000200.000200", "thread_ts": "1700000200.000200",
               "user": "UMIRA", "text": "root", "reply_count": 2,
               "latest_reply": "1700000400.000000"},
              {"type": "message", "ts": "1700000300.000000", "thread_ts": "1700000200.000200",
               "user": "UJONAS", "text": "one"},
              {"type": "message", "ts": "1700000400.000000", "thread_ts": "1700000200.000200",
               "user": "UMIRA", "text": "two"}]}})");
    REQUIRE(pumpUntil([&] { return e.store.replies(c, root)->size() == 2; }, 3000));
    fakeslack::pumpFor(300);
    const int reads1 = Log().count("conversations.replies", "limit", "50");
    fakeslack::pumpFor(1000);
    CHECK(Log().count("conversations.replies", "limit", "50") <= reads1 + 1);
}

TEST("slack read: an unchanged head page isn't mapped again") {
    if (!haveServer())
        return;
    Env e;
    set(kSteadyPage);
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(e.history(c, 0));
    const int first = e.be->headPagesMappedForTest();
    e.be->setActiveConversation(c, 0);
    // The first poll after the open maps its page (nothing applied yet).
    REQUIRE(pumpUntil([&] { return e.be->headPagesMappedForTest() > first; }, 3000));
    fakeslack::pumpFor(300);
    const int polls0  = Log().count("conversations.history", "channel", "C1");
    const int mapped0 = e.be->headPagesMappedForTest();
    fakeslack::pumpFor(1000);
    CHECK(Log().count("conversations.history", "channel", "C1") >= polls0 + 5); // still polled
    CHECK(e.be->headPagesMappedForTest() == mapped0);
    // A change on the server: mapped and applied at once.
    set(R"({"conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
              {"type": "message", "ts": "1700000400.000000", "user": "UMIRA", "text": "four"},
              {"type": "message", "ts": "1700000300.000000", "user": "UMIRA", "text": "three"},
              {"type": "message", "ts": "1700000100.000000", "user": "UJONAS", "text": "one"}]}})");
    REQUIRE(pumpUntil(
        [&] { return e.store.findMessage(c, model::parseTs("1700000400.000000")) != nullptr; }, 3000
    ));
    CHECK(e.be->headPagesMappedForTest() > mapped0);
}

TEST("slack read: a message deleted while its chat was closed goes on the first poll") {
    if (!haveServer())
        return;
    Env e;
    set(R"({"conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
              {"type": "message", "ts": "1700000300.000000", "user": "UMIRA", "text": "two"},
              {"type": "message", "ts": "1700000200.000000", "user": "UMIRA", "text": "one"},
              {"type": "message", "ts": "1700000100.000000", "user": "UJONAS", "text": "old"}]}})");
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(e.history(c, 0));
    const Ts one = model::parseTs("1700000200.000000");
    REQUIRE(e.store.findMessage(c, one) != nullptr);
    // Deleted with no event reaching us; the chat is opened afterwards.
    set(R"({"conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
              {"type": "message", "ts": "1700000300.000000", "user": "UMIRA", "text": "two"},
              {"type": "message", "ts": "1700000100.000000", "user": "UJONAS", "text": "old"}]}})");
    e.be->setActiveConversation(c, 0);
    REQUIRE(pumpUntil([&] { return e.store.findMessage(c, one) == nullptr; }, 3000));
    CHECK(e.store.findMessage(c, model::parseTs("1700000300.000000")) != nullptr);
    CHECK(e.store.findMessage(c, model::parseTs("1700000100.000000")) != nullptr);
}

TEST("slack read: hidden, the open chat polls slowly, client.counts brings it forward") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(e.history(c, 0));
    e.be->setActiveConversation(c, 0);
    e.be->setWindowVisible(false);
    fakeslack::pumpFor(100);
    // The open chat: 60 s instead of 5 s (600 ms here), and no presence rounds.
    Log before;
    fakeslack::pumpFor(1500);
    Log l;
    CHECK(l.count("conversations.history") - before.count("conversations.history") <= 4);
    CHECK(
        l.count("users.getPresence", "user", "UMIRA") ==
        before.count("users.getPresence", "user", "UMIRA")
    );
    // Something lands there: the counts snapshot moves and the chat is polled.
    set(R"({"conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
              {"type": "message", "ts": "1700000300.000000", "user": "UMIRA", "text": "news"}]},
            "client.counts": {"ok": true,
              "channels": [{"id": "C1", "latest": "1700000300.000000",
                            "last_read": "1700000000.000000", "has_unreads": true}],
              "ims": [], "mpims": []}})");
    REQUIRE(pumpUntil(
        [&] { return e.store.findMessage(c, model::parseTs("1700000300.000000")) != nullptr; }, 3000
    ));
    // Shown again: the dots are asked for at once.
    const int presence = Log().count("users.getPresence", "user", "UMIRA");
    e.be->setWindowVisible(true);
    REQUIRE(pumpUntil(
        [&] { return Log().count("users.getPresence", "user", "UMIRA") > presence; }, 1000
    ));
}

TEST("slack read: a channel read elsewhere loses its badge with the next client.counts") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(pumpUntil([&] { return e.store.conversation(c).mentions == 1; }, 3000)); // seeded
    set(R"({"client.counts": {"ok": true,
              "channels": [{"id": "C1", "latest": "1700000100.000000",
                            "last_read": "1700000100.000000", "has_unreads": false}],
              "ims": [], "mpims": []}})");
    REQUIRE(pumpUntil(
        [&] {
            const model::Conversation &x = e.store.conversation(c);
            return x.unread == 0 && x.mentions == 0;
        },
        3000
    ));
    CHECK(e.store.conversation(c).lastRead == model::parseTs("1700000100.000000"));
}

TEST("slack read: seeing a read channel's newest message clears a badge left over") {
    if (!haveServer())
        return;
    Env           e(nullptr);
    const ConvRef c = e.addChannel("C1");
    set(R"({"conversations.history": {"ok": true, "has_more": false, "messages": [
              {"type": "message", "ts": "1700000100.000000", "user": "UMIRA", "text": "hi"}]}})");
    REQUIRE(e.history(c, 0));
    const Ts newest = model::parseTs("1700000100.000000");
    // Read up to the newest message, yet badged: thread replies counted on
    // the channel (issue #92), or a stale cached count.
    e.store.updateConversation(c, [&](model::Conversation &x) {
        x.lastRead = newest;
        x.unread = x.mentions = 5;
    });
    e.be->markRead(c, newest - 1); // not the newest: left alone
    CHECK(e.store.conversation(c).mentions == 5);
    e.be->markRead(c, newest);
    CHECK(e.store.conversation(c).unread == 0);
    CHECK(e.store.conversation(c).mentions == 0);
    fakeslack::pumpFor(200);
    CHECK(Log().count("conversations.mark") == 0); // nothing to tell Slack
}

TEST("slack read: a failed author lookup is not re-asked on every poll") {
    if (!haveServer())
        return;
    Env e;
    // Authors users.list doesn't know: a deleted account (user_not_found), one
    // users.info answers without a user, a bot bots.info can't find, and a
    // Slack Connect peer that resolves.
    set(R"({"conversations.history?channel=C1": {"ok": true, "has_more": false, "messages": [
              {"type": "message", "ts": "1700000400.000000", "user": "UGONE", "text": "a"},
              {"type": "message", "ts": "1700000300.000000", "user": "UBLANK", "text": "b"},
              {"type": "message", "ts": "1700000200.000000", "bot_id": "BGONE", "text": "c"},
              {"type": "message", "ts": "1700000100.000000", "user": "UPEER", "text": "d"}]},
            "users.info?user=UGONE": {"ok": false, "error": "user_not_found"},
            "users.info?user=UBLANK": {"ok": true},
            "users.info?user=UPEER": {"ok": true, "user": {"id": "UPEER", "name": "peer"}},
            "bots.info?bot=BGONE": {"ok": false, "error": "bot_not_found"}})");
    REQUIRE(e.connect());
    const ConvRef c = e.conv("C1");
    REQUIRE(e.history(c, 0));
    e.be->setActiveConversation(c, 0);
    // The open chat polls every 50 ms here (5 s × 1/100): ~30 polls.
    const int polls = Log().count("conversations.history");
    fakeslack::pumpFor(1500);
    Log l;
    CHECK(l.count("conversations.history") - polls >= 10);
    CHECK(l.count("users.info", "user", "UGONE") == 1);
    CHECK(l.count("users.info", "user", "UBLANK") == 1);
    CHECK(l.count("bots.info", "bot", "BGONE") == 1);
    CHECK(l.count("users.info", "user", "UPEER") == 1);
    CHECK_FALSE(e.user("UPEER").placeholder);
    CHECK(e.user("UGONE").placeholder);
}

TEST("slack read: Slack Connect DM partners are re-read a minute past each half hour") {
    if (!haveServer())
        return;
    Env           e;
    // A wall clock 2 min into a half hour: no pass at launch.
    const int64_t slot = 1'800'000'000 / 1800 * 1800;
    e.be->setNowSecsForTest(slot + 120);
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return !e.user("UEXT").placeholder; }, 3000));
    fakeslack::pumpFor(300);
    CHECK(Log().count("users.info", "user", "UEXT") == 1);
    // A meeting starts at the half hour; the pass a minute past reads it.
    set(R"({"users.info?user=UEXT": {"ok": true, "user": {"id": "UEXT", "name": "ext",
        "profile": {"real_name": "Ext Partner", "status_emoji": ":spiral_calendar_pad:",
                    "status_text": "In a meeting"}}}})");
    e.be->setNowSecsForTest(slot + 1800 + 30);
    fakeslack::pumpFor(300);
    CHECK(Log().count("users.info", "user", "UEXT") == 1); // not before the minute
    e.be->setNowSecsForTest(slot + 1800 + 61);
    REQUIRE(pumpUntil([&] { return e.user("UEXT").statusText == "In a meeting"; }, 3000));
    fakeslack::pumpFor(300);
    Log l;
    CHECK(l.count("users.info", "user", "UEXT") == 2);  // once per half hour
    CHECK(l.count("users.info", "user", "UMIRA") == 0); // users.list brings her
    // Hidden, the window skips the pass; shown, the missed one runs.
    e.be->setWindowVisible(false);
    e.be->setNowSecsForTest(slot + 3600 + 61);
    fakeslack::pumpFor(300);
    CHECK(Log().count("users.info", "user", "UEXT") == 2);
    e.be->setWindowVisible(true);
    REQUIRE(pumpUntil([&] { return Log().count("users.info", "user", "UEXT") == 3; }, 3000));
}

TEST("slack read: a background call already queued is not queued twice") {
    if (!haveServer())
        return;
    Env e(nullptr);
    // A slow interactive call holds the paced lane.
    set(R"({"conversations.history": {"ok": true, "has_more": false, "messages": [],
                                      "__delay": 0.4}})");
    bool slow = false;
    e.be->readCallForTest(
        "conversations.history",
        "channel=C1",
        [&](const json::Document &, const std::string &) { slow = true; },
        false
    );
    int a = 0, b = 0, other = 0;
    e.be->readCallForTest(
        "users.getPresence",
        "user=UMIRA",
        [&](const json::Document &, const std::string &err) { a += err.empty(); },
        true
    );
    e.be->readCallForTest(
        "users.getPresence",
        "user=UJONAS",
        [&](const json::Document &, const std::string &err) { other += err.empty(); },
        true
    );
    e.be->readCallForTest(
        "users.getPresence",
        "user=UMIRA",
        [&](const json::Document &, const std::string &err) { b += err.empty(); },
        true
    );
    REQUIRE(pumpUntil([&] { return slow && a && b && other; }, 5000));
    fakeslack::pumpFor(100);
    Log l;
    CHECK(l.count("users.getPresence", "user", "UMIRA") == 1); // both callers answered by one
    CHECK(l.count("users.getPresence", "user", "UJONAS") == 1);
    CHECK(a == 1 && b == 1 && other == 1);
}

TEST("slack read: the channel browser's list brings the channels I'm not in, as non-members") {
    if (!haveServer())
        return;
    Env e;
    set(R"({"conversations.list": {"ok": true, "channels": [
              {"id": "C1", "name": "general", "is_channel": true, "is_member": true,
               "num_members": 99},
              {"id": "C7", "name": "watercooler", "is_channel": true, "is_member": false,
               "num_members": 40}],
            "response_metadata": {"next_cursor": ""}}})");
    REQUIRE(e.connect());
    CHECK(e.conv("C7") == kNoConv); // the roster is mine only
    CHECK(Log().count("conversations.list") == 0);
    e.be->loadChannelDirectory();
    REQUIRE(pumpUntil([&] { return e.conv("C7") != kNoConv; }, 3000));
    CHECK(!e.store.conversation(e.conv("C7")).member);
    CHECK(e.store.conversation(e.conv("C7")).memberCount == 40);
    // Mine stay the roster's copy.
    CHECK(e.store.conversation(e.conv("C1")).member);
    CHECK(e.store.conversation(e.conv("C1")).memberCount == 12);
    CHECK_STR(Log().get("conversations.list")["form"]["types"].str(), "public_channel");
    // Opened again soon after: nothing is asked.
    e.be->loadChannelDirectory();
    fakeslack::pumpFor(100);
    CHECK(Log().count("conversations.list") == 1);
}

TEST("slack read: a roster reload that changed nothing emits no Meta") {
    if (!haveServer())
        return;
    // App keys: no client.counts, so the roster reloads every minute (it is
    // the activity source there).
    Env e(kWorkspace, /*session=*/false);
    REQUIRE(e.connect());
    fakeslack::pumpFor(300); // the connect's own follow-ups settle
    int        meta = 0, roster = 0;
    const auto id    = e.store.observe(model::Store::kAnyConv, [&](const model::Change &ch) {
        meta += ch.kind == model::ChangeKind::Meta;
        roster += ch.kind == model::ChangeKind::Roster;
    });
    // Without push the roster reloads every 60 s (0.6 s here): wait for two.
    const int  lists = Log().count("users.conversations");
    REQUIRE(pumpUntil([&] { return Log().count("users.conversations") >= lists + 4; }, 5000));
    fakeslack::pumpFor(100);
    e.store.unobserve(id);
    CHECK(meta == 0);
    CHECK(roster == 0);
}

TEST("slack read: with client.counts the roster reloads when counts names a new id") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    fakeslack::pumpFor(300);
    // counts every 10 s (0.1 s here): nothing new, so no reload in ~15
    // snapshots (the fallback is 15 min, 9 s here).
    const int lists = Log().count("users.conversations");
    fakeslack::pumpFor(1500);
    CHECK(Log().count("client.counts") >= 5);
    CHECK(Log().count("users.conversations") == lists);
    // A new DM shows up in counts first: one reload brings it.
    set(R"({"client.counts": {"ok": true,
              "channels": [{"id": "C1", "latest": "1700000100.000000",
                            "last_read": "1700000000.000000", "mention_count": 1}],
              "ims": [{"id": "D1", "latest": "1700000050.000000", "last_read": "1700000000.000000"},
                      {"id": "D9", "latest": "1700000900.000000", "last_read": "0"}],
              "mpims": []},
            "users.conversations?cursor=c2": {"ok": true, "channels": [
              {"id": "D2", "is_im": true, "user": "UEXT"},
              {"id": "G1", "is_mpim": true, "name": "mpdm-me--mira--jonas-1"},
              {"id": "C2", "name": "random", "is_channel": true, "is_member": true},
              {"id": "D9", "is_im": true, "user": "UJONAS"}],
              "response_metadata": {"next_cursor": ""}}})");
    REQUIRE(pumpUntil([&] { return e.conv("D9") != kNoConv; }, 3000));
    fakeslack::pumpFor(300);
    const int after = Log().count("users.conversations", "cursor", "c2");
    CHECK(after >= 1);
    // An id the reload doesn't bring (not ours to list) asks only once.
    set(R"({"client.counts": {"ok": true, "channels": [{"id": "C1"}, {"id": "CZ"}],
              "ims": [{"id": "D1"}, {"id": "D9"}], "mpims": []}})");
    fakeslack::pumpFor(1500);
    const int lists2 = Log().count("users.conversations", "cursor", "c2");
    CHECK(lists2 <= after + 1);
    fakeslack::pumpFor(1000);
    CHECK(Log().count("users.conversations", "cursor", "c2") == lists2);
}

TEST("slack read: an open thread whose root left the head page asks for its root alone") {
    if (!haveServer())
        return;
    Env e;
    REQUIRE(e.connect());
    const ConvRef c    = e.conv("C1");
    const Ts      root = model::parseTs("1700000200.000200");
    // A long thread, its root long gone from the channel's head page.
    set(R"({"conversations.history?channel=C1": {"ok": true, "has_more": true, "messages": [
              {"type": "message", "ts": "1700009000.000000", "user": "UJONAS", "text": "later"}]},
            "conversations.replies?limit=1": {"ok": true, "has_more": true, "messages": [
              {"type": "message", "ts": "1700000200.000200", "thread_ts": "1700000200.000200",
               "user": "UMIRA", "text": "root", "reply_count": 1,
               "latest_reply": "1700000300.000000"}]},
            "conversations.replies": {"ok": true, "messages": [
              {"type": "message", "ts": "1700000200.000200", "thread_ts": "1700000200.000200",
               "user": "UMIRA", "text": "root", "reply_count": 1,
               "latest_reply": "1700000300.000000"},
              {"type": "message", "ts": "1700000300.000000", "thread_ts": "1700000200.000200",
               "user": "UJONAS", "text": "one"}]}})");
    bool loaded = false;
    e.be->loadThread(c, root, [&](bool, const std::string &) { loaded = true; });
    REQUIRE(pumpUntil([&] { return loaded; }));
    REQUIRE(e.store.replies(c, root) && e.store.replies(c, root)->size() == 1);
    e.be->setActiveConversation(c, root);
    // ~20 polls of the open chat: each asks for the root alone, none
    // re-reads the thread while latest_reply stays where we are.
    const int full0 = Log().count("conversations.replies", "limit", "50");
    fakeslack::pumpFor(1000);
    Log l;
    CHECK(l.count("conversations.replies", "limit", "1") >= 5);
    CHECK(l.count("conversations.replies", "limit", "50") == full0);
    // A reply lands: latest_reply moves, one full read delivers it.
    set(R"({"conversations.replies?limit=1": {"ok": true, "has_more": true, "messages": [
              {"type": "message", "ts": "1700000200.000200", "thread_ts": "1700000200.000200",
               "user": "UMIRA", "text": "root", "reply_count": 2,
               "latest_reply": "1700000400.000000"}]},
            "conversations.replies": {"ok": true, "messages": [
              {"type": "message", "ts": "1700000200.000200", "thread_ts": "1700000200.000200",
               "user": "UMIRA", "text": "root", "reply_count": 2,
               "latest_reply": "1700000400.000000"},
              {"type": "message", "ts": "1700000300.000000", "thread_ts": "1700000200.000200",
               "user": "UJONAS", "text": "one"},
              {"type": "message", "ts": "1700000400.000000", "thread_ts": "1700000200.000200",
               "user": "UMIRA", "text": "two"}]}})");
    REQUIRE(pumpUntil([&] { return e.store.replies(c, root)->size() == 2; }, 3000));
    CHECK_STR(e.store.replies(c, root)->back().text, "two");
    fakeslack::pumpFor(500);
    CHECK(Log().count("conversations.replies", "limit", "50") <= full0 + 2);
}

TEST("slack read: opening a chat fetches its head page once") {
    if (!haveServer())
        return;
    Env e;
    // Delays compressed 10× only: the open chat's poll every 500 ms, so a
    // loaded machine can't make the next regular poll look like a second
    // fetch.
    base::test::setEnv("MSGA_SLACK_TEST_SPEEDUP", "10");
    slack::Credentials cr;
    cr.token  = "xoxc-test";
    cr.cookie = "xoxd-test";
    cr.teamId = "T1";
    e.be.reset();
    e.be = std::make_unique<slack::SlackBackend>(e.store, app(), e.client, cr);
    REQUIRE(e.connect());
    const ConvRef c  = e.conv("C1");
    const int     h0 = Log().count("conversations.history", "channel", "C1");
    // What the shell does: the backend learns the chat is open, then the
    // list loads its head page; that load is the open's fetch, and the poll
    // waits its full gap after it.
    e.be->setActiveConversation(c, 0);
    REQUIRE(e.history(c, 0));
    fakeslack::pumpFor(150);
    CHECK(Log().count("conversations.history", "channel", "C1") == h0 + 1);
    // Then it polls as before.
    REQUIRE(pumpUntil(
        [&] { return Log().count("conversations.history", "channel", "C1") >= h0 + 2; }, 3000
    ));
}

TEST("slack read: a rate-limited call waits out Retry-After and retries") {
    if (!haveServer())
        return;
    Env           e(nullptr);
    const ConvRef c = e.addChannel("C1");
    script("conversations.history", R"([
      {"__status": 429, "__headers": {"Retry-After": "2"}, "ok": false, "error": "ratelimited"},
      {"ok": true, "has_more": false, "messages": [
        {"type": "message", "ts": "1700000100.000000", "user": "UME", "text": "made it"}]}
    ])");
    REQUIRE(e.history(c, 0));
    CHECK(e.store.conversation(c).messages.size() == 1);
    CHECK(Log().count("conversations.history") == 2);
}

TEST("slack read: a gateway page or a lost connection is retried, not the end") {
    if (!haveServer())
        return;
    Env           e(nullptr);
    const ConvRef c = e.addChannel("C1");
    script("conversations.history", R"([
      {"__status": 502, "__raw": "<html><body>502 Bad Gateway</body></html>"},
      {"__partial": true},
      {"__status": 503, "__raw": "upstream connect error"},
      {"__partial": true},
      {"ok": true, "has_more": false, "messages": [
        {"type": "message", "ts": "1700000100.000000", "user": "UME", "text": "made it"}]}
    ])");
    REQUIRE(e.history(c, 0));
    CHECK(e.store.conversation(c).messages.size() == 1);
    CHECK(Log().count("conversations.history") == 5);
}

TEST("slack read: the workspace reports a dropped boot request until its retry answers") {
    if (!haveServer())
        return;
    Env               e;
    std::vector<bool> changes;
    e.be->onConnectionLostChanged = [&](bool lost) { changes.push_back(lost); };
    script("auth.test", R"([{"__partial": true}])");
    script("users.conversations", R"([
      {"__status": 429, "__headers": {"Retry-After": "1"}},
      {"__partial": true},
      {"ok": false, "error": "internal_error"}
    ])");
    REQUIRE(e.connect());
    CHECK(changes == std::vector<bool>({true, false, true, false}));
    CHECK(Log().count("auth.test") == 2);
    CHECK(e.store.conversationCount() > 0);
}

TEST("slack read: slow, rate limited and refused boot requests keep their own meaning") {
    if (!haveServer())
        return;
    Env  e;
    bool lost                     = false;
    e.be->onConnectionLostChanged = [&](bool down) { lost = lost || down; };
    script("auth.test", R"([
      {"__status": 429, "__headers": {"Retry-After": "1"}},
      {"__delay": 0.2, "ok": false, "error": "invalid_auth"}
    ])");
    std::string error;
    CHECK_FALSE(e.connect(&error));
    CHECK_STR(error, "invalid_auth");
    CHECK_FALSE(lost);
}

TEST("slack read: dead credentials fail connect and report the loss") {
    if (!haveServer())
        return;
    // The second: a cookie bound to the browser it was copied from.
    for (const std::string dead : {"invalid_auth", "dbsc_cookie_invalid"}) {
        Env e;
        script("auth.test", R"([{"__status": 403, "ok": false, "error": ")" + dead + R"("}])");
        std::string err;
        CHECK(!e.connect(&err));
        CHECK_STR(err, dead);
        CHECK(slack::SlackBackend::authError(err));
        REQUIRE(pumpUntil([&] { return !e.lostAuth.empty(); }, 2000));
        CHECK_STR(e.lostAuth, dead);
        CHECK(Log().count("users.conversations") == 0);
    }
}

TEST("slack read: Enterprise Grid lists through client.userBoot + im.list") {
    if (!haveServer())
        return;
    Env e;
    set(R"({"users.conversations": {"ok": false, "error": "enterprise_is_restricted"},
            "client.userBoot": {"ok": true, "channels": [
              {"id": "C1", "name": "general", "is_channel": true, "is_member": true},
              {"id": "C9", "name": "old", "is_channel": true, "is_archived": true}]},
            "im.list": {"ok": true, "ims": [{"id": "D1", "is_im": true, "user": "UMIRA"}],
                        "response_metadata": {"next_cursor": ""}}})");
    REQUIRE(e.connect());
    CHECK(e.conv("C1") != kNoConv && e.conv("D1") != kNoConv);
    CHECK(e.conv("C9") == kNoConv); // archived: left out, as exclude_archived did
    CHECK_STR(Log().get("im.list")["form"]["get_read_state"].str(), "true");
}

TEST("slack read: on Grid users.list is one page, the rest is looked up on the paced lane") {
    if (!haveServer())
        return;
    for (bool grid : {false, true}) {
        Env e;
        // A DM partner only the second page names.
        set(R"({"users.list?cursor=p2": {"ok": true, "members": [
                  {"id": "UBOT", "name": "deploybot", "is_bot": true, "profile": {}},
                  {"id": "ULATE", "name": "late", "profile": {"real_name": "Late Larsen"}}],
                "response_metadata": {"next_cursor": ""}},
                "users.info?user=ULATE": {"ok": true, "user": {"id": "ULATE", "name": "late",
                  "profile": {"real_name": "Late Larsen"}}},
                "users.conversations?cursor=c2": {"ok": true, "channels": [
                  {"id": "D3", "is_im": true, "user": "ULATE"}],
                "response_metadata": {"next_cursor": ""}}})");
        if (grid)
            set(R"({"auth.test": {"ok": true, "user_id": "UME", "team_id": "T1", "team": "Lumen",
                                  "url": "https://lumen.slack.com/", "enterprise_id": "E1"}})");
        REQUIRE(e.connect());
        REQUIRE(pumpUntil([&] { return e.user("ULATE").displayName == "Late Larsen"; }, 3000));
        CHECK_STR(e.user("UMIRA").displayName, "Mira Okafor"); // the first page
        Log l;
        CHECK(l.count("users.list") == (grid ? 1 : 2));
        CHECK_STR(l.get("users.list")["form"]["limit"].str(), grid ? "1000" : "200");
        // Off Grid the whole list named the partner: no lookup.
        CHECK(l.count("users.info", "user", "ULATE") == (grid ? 1 : 0));
        if (grid) // the partial list takes nobody off the roster
            CHECK(e.store.findUser("UBOT") == model::kNoUser);
    }
}

TEST("slack read: a lookup waiting on the paced lane goes at once when it is wanted on screen") {
    if (!haveServer())
        return;
    Env e(nullptr);
    e.addChannel("C1");
    model::User ghost;
    ghost.id          = "UGHOST";
    ghost.placeholder = true;
    const auto ref    = e.store.addUser(ghost);
    set(R"({"users.info?user=UGHOST": {"ok": true, "user": {"id": "UGHOST", "name": "ghost",
              "profile": {"real_name": "Gus Ghost"}}},
            "conversations.history": {"ok": true, "has_more": false, "messages": [],
                                      "__delay": 0.4}})");
    // A slow interactive call holds the paced lane; a sweep queues the lookup.
    bool slow = false;
    e.be->readCallForTest(
        "conversations.history",
        "channel=C1",
        [&](const json::Document &, const std::string &) { slow = true; },
        false
    );
    e.be->resolveUserForTest(ref, true);
    fakeslack::pumpFor(100);
    CHECK(Log().count("users.info") == 0); // still queued
    e.be->resolveUser(ref);                // on screen: now
    REQUIRE(pumpUntil([&] { return e.user("UGHOST").displayName == "Gus Ghost"; }, 3000));
    CHECK(!slow); // ahead of the call that holds the lane
    REQUIRE(pumpUntil([&] { return slow; }, 3000));
    fakeslack::pumpFor(200); // the lane moves again: the queued one drops
    CHECK(Log().count("users.info", "user", "UGHOST") == 1);
}

TEST("slack read: signing in at a Grid org's address adds the org's workspaces") {
    if (!haveServer())
        return;
    for (bool fallback : {false, true}) {
        Env               e(nullptr);
        const std::string base = fakeslack::server();
        const std::string list =
            R"({"ok": true, ")" + std::string(fallback ? "teams" : "workspaces") +
            R"(": [{"id": "E1", "name": "Acme", "url": ")" + base +
            R"(/boot/org/"}, {"id": "T9", "name": "Eng", "domain": "eng", "url": ")" + base +
            R"(/boot/eng/", "icon": {"image_88": "https://a/eng.png"}}]})";
        set(
            R"({"boot/org": {"__raw": "<script>{\"api_token\":\"xoxc-org\"}</script>"},
                "boot/eng": {"__raw": "{\"api_token\":\"xoxc-eng\",\"enterprise_api_token\":\"xoxc-org\"}"}})"
        );
        if (fallback) {
            set(R"({"client.userBoot": {"ok": true, "workspaces": []}})");
            set(R"({"auth.teams.list": )" + list + "}");
        } else {
            set(R"({"client.userBoot": )" + list + "}");
        }
        // The org, the workspace, then the org token the workspace's page carries.
        const std::string org = R"({"ok": true, "team_id": "E1", "team": "Acme",
              "enterprise_id": "E1", "url": ")" +
                                base + R"(/boot/org/"})";
        script(
            "auth.test",
            "[" + org + R"(, {"ok": true, "team_id": "T9", "team": "Eng", "enterprise_id": "E1",
              "url": ")" +
                base + R"(/boot/eng/"}, )" + org + "]"
        );
        slack::TokenDeriver             deriver(e.client);
        std::vector<slack::Credentials> valid;
        bool                            done = false;
        deriver.run("xoxd-c", {{.workspaceUrl = base + "/boot/org"}}, [&](auto v, std::string) {
            valid = std::move(v);
            done  = true;
        });
        REQUIRE(pumpUntil([&] { return done; }, 5000));
        REQUIRE(valid.size() == 1); // the workspace, the org folded into it
        CHECK_STR(valid[0].teamId, "T9");
        CHECK_STR(valid[0].token, "xoxc-eng");
        CHECK_STR(valid[0].orgToken, "xoxc-org");
        CHECK_STR(valid[0].iconUrl, "https://a/eng.png");
        Log l;
        CHECK(l.count("client.userBoot") == 1);
        CHECK(l.count("auth.teams.list") == (fallback ? 1 : 0));
        CHECK_STR(l.get("client.userBoot")["auth"].str(), "Bearer xoxc-org");
        CHECK(l.count("boot") == 2); // the org's page, then the workspace's
    }
}

TEST("slack read: the Names preference — override × workspace default, as Slack decides") {
    using namespace slack::mapjson;
    const auto prefs = [](const char *text) {
        auto d = std::make_shared<json::Document>();
        CHECK(d->parse(std::string(text), nullptr));
        return d;
    };
    CHECK(namesOverride(prefs(R"({"display_real_names_override": 1})")->root()) == 1);
    CHECK(namesOverride(prefs(R"({"display_real_names_override": -1})")->root()) == -1);
    CHECK(namesOverride(prefs(R"({"display_real_names_override": 0})")->root()) == 0);
    CHECK(namesOverride(prefs(R"({"display_real_names_override": "-1"})")->root()) == -1);
    CHECK(namesOverride(prefs(R"({"display_real_names_override": 7})")->root()) == kNoPref);
    CHECK(namesOverride(prefs(R"({"display_display_names": true})")->root()) == kNoPref);
    CHECK(namesDefault(prefs(R"({"display_real_names": true})")->root()) == 1);
    CHECK(namesDefault(prefs(R"({"display_real_names": false})")->root()) == 0);
    CHECK(namesDefault(prefs(R"({})")->root()) == kNoPref);
    // Full names: override 1, or 0 with a full-names workspace; display
    // names: override -1, or 0 with a display-names one; else undecided.
    for (int d : {0, 1, kNoPref}) {
        CHECK(realNamesFrom(1, d) == 1);
        CHECK(realNamesFrom(-1, d) == 0);
        CHECK(realNamesFrom(kNoPref, d) == kNoPref);
    }
    CHECK(realNamesFrom(0, 1) == 1);
    CHECK(realNamesFrom(0, 0) == 0);
    CHECK(realNamesFrom(0, kNoPref) == kNoPref);
    // toUser keeps both names ("" is no name); displayName starts full-first.
    const auto u = toUser(prefs(R"({"id": "UMEG", "name": "meg",
                  "profile": {"real_name": " Meg Ryan ", "display_name": ""}})")
                              ->root());
    CHECK_STR(u.realName, "Meg Ryan");
    CHECK(u.profileName.empty());
    CHECK_STR(u.displayName, "Meg Ryan");
}

namespace {
// kWorkspace plus Meg, who has both names (Mira has a full name only,
// Jonas a display name only).
const char *kMeg = R"({"users.list": {"ok": true, "members": [
     {"id": "UME", "name": "me", "profile": {"real_name": "Me Myself"}},
     {"id": "UMIRA", "name": "mira", "profile": {"real_name": "Mira Okafor"}},
     {"id": "UJONAS", "name": "jonas", "profile": {"display_name": "Jonas"}},
     {"id": "UMEG", "name": "meg", "profile": {"real_name": "Meg Ryan", "display_name": "Meg"}}],
   "response_metadata": {"next_cursor": ""}}})";
} // namespace

TEST("slack read: names follow the user's Slack override, the local choice wins") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"display_real_names_override": -1}},
            "team.prefs.get": {"ok": true, "prefs": {"display_real_names": true}}})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return !e.store.realNames(); }, 3000));
    CHECK_STR(e.user("UMEG").displayName, "Meg");
    CHECK_STR(e.user("UMIRA").displayName, "Mira Okafor"); // no display name
    CHECK_STR(e.user("UJONAS").displayName, "Jonas");
    CHECK_STR(e.store.displayName(e.conv("D1")), "Mira Okafor");
    CHECK(Log().count("users.prefs.get") == 1);
    CHECK(Log().count("team.prefs.get") == 0); // the override decided
    // Settings → Names over Slack's, both ways, at once.
    e.be->setNamesMode(model::Backend::NamesMode::Full);
    CHECK(e.store.realNames());
    CHECK_STR(e.user("UMEG").displayName, "Meg Ryan");
    CHECK_STR(e.user("UJONAS").displayName, "Jonas"); // no full name
    e.be->setNamesMode(model::Backend::NamesMode::Display);
    CHECK_STR(e.user("UMEG").displayName, "Meg");
    e.be->setNamesMode(model::Backend::NamesMode::Service);
    CHECK(!e.store.realNames());
    CHECK(Log().count("users.prefs.get") == 1); // known already: not asked again
}

TEST("slack read: an override of 0 follows the workspace default (team.prefs.get)") {
    if (!haveServer())
        return;
    for (bool teamReal : {false, true}) {
        Env e;
        set(kMeg);
        set(std::string(
                R"({"users.prefs.get": {"ok": true, "prefs": {"display_real_names_override": 0}},
              "team.prefs.get": {"ok": true, "prefs": {"display_real_names": )"
            ) +
            (teamReal ? "true" : "false") + "}}}");
        REQUIRE(e.connect());
        REQUIRE(pumpUntil([&] { return Log().count("team.prefs.get") == 1; }, 3000));
        REQUIRE(pumpUntil([&] { return e.store.realNames() == teamReal; }, 3000));
        CHECK_STR(e.user("UMEG").displayName, teamReal ? "Meg Ryan" : "Meg");
    }
    // No pref in the answer (an old server): full names, nothing more asked.
    Env e;
    set(kMeg);
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return Log().count("users.prefs.get") == 1; }, 3000));
    pumpUntil([] { return false; }, 200);
    CHECK(Log().count("team.prefs.get") == 0);
    CHECK(e.store.realNames());
    CHECK_STR(e.user("UMEG").displayName, "Meg Ryan");
}

TEST("slack read: Grid takes the workspace default from client.userBoot") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    set(R"({"users.conversations": {"ok": false, "error": "enterprise_is_restricted"},
            "client.userBoot": {"ok": true, "channels": [],
              "prefs": {"display_real_names_override": 0},
              "team": {"id": "T1", "prefs": {"display_real_names": false}}},
            "im.list": {"ok": true, "ims": [{"id": "D1", "is_im": true, "user": "UMIRA"}],
                        "response_metadata": {"next_cursor": ""}},
            "users.prefs.get": {"ok": true, "prefs": {"display_real_names_override": 0}},
            "team.prefs.get": {"ok": true, "prefs": {"display_real_names": true}}})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return Log().count("users.prefs.get") == 1; }, 3000));
    pumpUntil([] { return false; }, 300);
    CHECK(!e.store.realNames());
    CHECK_STR(e.user("UMEG").displayName, "Meg");
    CHECK(Log().count("team.prefs.get") == 0); // userBoot had it
}

TEST("slack read: app keys never ask for the Names prefs; a local choice still applies") {
    if (!haveServer())
        return;
    Env e(kWorkspace, /*session=*/false);
    set(kMeg);
    REQUIRE(e.connect());
    pumpUntil([] { return false; }, 200);
    CHECK(Log().count("users.prefs.get") == 0 && Log().count("team.prefs.get") == 0);
    CHECK(e.store.realNames());
    CHECK_STR(e.user("UMEG").displayName, "Meg Ryan");
    e.be->setNamesMode(model::Backend::NamesMode::Display);
    CHECK_STR(e.user("UMEG").displayName, "Meg");
    e.be->setNamesMode(model::Backend::NamesMode::Service);
    CHECK_STR(e.user("UMEG").displayName, "Meg Ryan");
    CHECK(Log().count("users.prefs.get") == 0);
}

TEST("slack read: vipUsers reads the comma-separated vip_users pref") {
    using namespace slack::mapjson;
    const auto prefs = [](const char *text) {
        auto d = std::make_shared<json::Document>();
        CHECK(d->parse(std::string(text), nullptr));
        return d;
    };
    const std::vector<std::string> u1u2u3 = {"U1", "U2", "U3"}, u1u2 = {"U1", "U2"}, u1 = {"U1"};
    CHECK(vipUsers(prefs(R"({"vip_users": "U1,U2,U3"})")->root()) == u1u2u3);
    CHECK(vipUsers(prefs(R"({})")->root()).empty());
    CHECK(vipUsers(prefs(R"({"vip_users": ""})")->root()).empty());
    CHECK(vipUsers(prefs(R"({"vip_users": "U1,,U2,"})")->root()) == u1u2);
    CHECK(vipUsers(prefs(R"({"vip_users": "U1"})")->root()) == u1);
}

TEST("slack read: mutedChannels reads the comma-separated muted_channels pref") {
    using namespace slack::mapjson;
    const auto prefs = [](const char *text) {
        auto d = std::make_shared<json::Document>();
        CHECK(d->parse(std::string(text), nullptr));
        return d;
    };
    const std::vector<std::string> c1c2 = {"C1", "C2"}, c1 = {"C1"};
    std::vector<std::string>       ids;
    CHECK(mutedChannels(prefs(R"({"muted_channels": "C1,C2"})")->root(), ids));
    CHECK(ids == c1c2);
    CHECK(mutedChannels(prefs(R"({"muted_channels": ""})")->root(), ids));
    CHECK(ids.empty());
    CHECK(mutedChannels(prefs(R"({"muted_channels": "C1,,C2,"})")->root(), ids));
    CHECK(ids == c1c2);
    CHECK(mutedChannels(prefs(R"({"muted_channels": ["C1"]})")->root(), ids));
    CHECK(ids == c1);
    // Absent (an older answer): not an authoritative empty list.
    CHECK_FALSE(mutedChannels(prefs(R"({})")->root(), ids));
    CHECK(ids == c1);
}

TEST("slack read: mutes come from users.prefs.get's muted_channels") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"muted_channels": "C1"}}})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.conversation(e.conv("C1")).muted; }, 3000));
    // Slack's list decides: C2's is_muted is not enough (it is not muted now).
    CHECK(!e.store.conversation(e.conv("C2")).muted);
}

TEST("slack read: muting writes the web client's muted_channels pref") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"muted_channels": "C1"}},
            "users.prefs.set": {"ok": true}})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.conversation(e.conv("C1")).muted; }, 3000));
    e.be->setMuted(e.conv("C2"), true);
    REQUIRE(pumpUntil([&] { return Log().count("users.prefs.set") == 1; }, 3000));
    Log               l;
    const json::Value form = l.get("users.prefs.set")["form"];
    CHECK_STR(form["reason"].str(), "update-muted-channels");
    json::Document prefs;
    REQUIRE(prefs.parse(std::string(form["prefs"].str()), nullptr));
    CHECK_STR(prefs.root()["muted_channels"].str(), "C1,C2");
}

// all_notifications_prefs: JSON in a string, a flag per channel.
TEST("slack read: mutes are read from both prefs, a channel's own flag first") {
    std::vector<std::string> ids;
    json::Document           d;
    REQUIRE(d.parse(
        std::string(
            R"({"muted_channels":"C1,C2","all_notifications_prefs":"{\"channels\":{\"C2\":{\"muted\":false},\"C3\":{\"muted\":true,\"desktop\":\"everything\"},\"C4\":{\"desktop\":\"mentions_dms\"}},\"global\":{}}"})"
        ),
        nullptr
    ));
    CHECK(slack::mapjson::mutedChannels(d.root(), ids));
    CHECK(ids.size() == 2 && ids[0] == "C1" && ids[1] == "C3");
    CHECK(slack::mapjson::channelNotifyPrefs(d.root()));
}

TEST("slack read: a mute is the channel's own flag where Slack keeps those") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"muted_channels": "",
              "all_notifications_prefs": "{\"channels\":{\"C1\":{\"muted\":true}}}"}},
            "users.prefs.setNotifications": {"ok": true}})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.conversation(e.conv("C1")).muted; }, 3000));
    e.be->setMuted(e.conv("C2"), true);
    REQUIRE(pumpUntil([&] { return Log().count("users.prefs.setNotifications") == 1; }, 3000));
    fakeslack::pumpFor(150);
    {
        Log               l;
        const json::Value form = l.get("users.prefs.setNotifications")["form"];
        CHECK_STR(form["channel_ids"].str(), "C2");
        CHECK_STR(form["global"].str(), "false");
        CHECK_STR(form["sync"].str(), "false");
        CHECK_STR(form["prefs"].str(), R"([{"name":"muted","value":"true","sync":false}])");
        CHECK(l.count("users.prefs.set") == 0); // the old list is left alone
    }
    CHECK(e.store.conversation(e.conv("C2")).muted);
    CHECK(e.store.conversation(e.conv("C1")).muted);
    // And off again.
    e.be->setMuted(e.conv("C1"), false);
    REQUIRE(pumpUntil([&] { return Log().count("users.prefs.setNotifications") == 2; }, 3000));
    fakeslack::pumpFor(150);
    CHECK_STR(
        Log().get("users.prefs.setNotifications", 1)["form"]["prefs"].str(),
        R"([{"name":"muted","value":"false","sync":false}])"
    );
    CHECK(!e.store.conversation(e.conv("C1")).muted);
}

TEST("slack read: a refused channel mute goes back") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"all_notifications_prefs": "{\"channels\":{}}"}},
            "users.prefs.setNotifications": {"ok": false, "error": "invalid_arguments"}})");
    REQUIRE(e.connect());
    e.be->setMuted(e.conv("C2"), true);
    CHECK(e.store.conversation(e.conv("C2")).muted);
    CHECK(pumpUntil([&] { return !e.store.conversation(e.conv("C2")).muted; }, 3000));
}

TEST("slack read: a mute keeps what Slack changed since the last read") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"muted_channels": "C1"}},
            "users.prefs.set": {"ok": true}})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.conversation(e.conv("C1")).muted; }, 3000));
    // Muted in Slack meanwhile (G1, and a conversation this app doesn't list).
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"muted_channels": "C1,C9,G1"}}})");
    e.be->setMuted(e.conv("C2"), true);
    REQUIRE(pumpUntil([&] { return Log().count("users.prefs.set") == 1; }, 3000));
    Log            l;
    json::Document prefs;
    REQUIRE(prefs.parse(std::string(l.get("users.prefs.set")["form"]["prefs"].str()), nullptr));
    CHECK_STR(prefs.root()["muted_channels"].str(), "C1,C9,G1,C2");
    REQUIRE(pumpUntil([&] { return e.store.conversation(e.conv("G1")).muted; }, 3000));
    CHECK(e.store.conversation(e.conv("C2")).muted);
}

TEST("slack read: an unmute that changes nothing in Slack writes nothing") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"muted_channels": "C1"}},
            "users.prefs.set": {"ok": true}})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.conversation(e.conv("C1")).muted; }, 3000));
    fakeslack::pumpFor(100);
    const int gets = Log().count("users.prefs.get");
    // Unmuted in Slack meanwhile: the unmute here finds nothing to change.
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"muted_channels": ""}}})");
    e.be->setMuted(e.conv("C1"), false);
    REQUIRE(pumpUntil([&] { return Log().count("users.prefs.get") == gets + 1; }, 3000));
    fakeslack::pumpFor(150);
    CHECK(Log().count("users.prefs.set") == 0);
    CHECK(!e.store.conversation(e.conv("C1")).muted);
}

TEST("slack read: a refused mute goes back") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"muted_channels": "C1"}},
            "users.prefs.set": {"ok": false, "error": "invalid_prefs"}})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.conversation(e.conv("C1")).muted; }, 3000));
    e.be->setMuted(e.conv("C2"), true);
    CHECK(e.store.conversation(e.conv("C2")).muted); // shown at once
    REQUIRE(pumpUntil(
        [&] {
            return Log().count("users.prefs.set") == 1 && !e.store.conversation(e.conv("C2")).muted;
        },
        3000
    ));
    CHECK(e.store.conversation(e.conv("C1")).muted);
}

TEST("slack read: a refused mute that landed anyway stays") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"muted_channels": "C1"}},
            "users.prefs.set": {"ok": false, "error": "fatal_error"}})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.conversation(e.conv("C1")).muted; }, 3000));
    fakeslack::pumpFor(100);
    const int gets = Log().count("users.prefs.get");
    // The read before the set, then the check after the refusal.
    script(
        "users.prefs.get",
        R"([{"ok": true, "prefs": {"muted_channels": "C1"}},
            {"ok": true, "prefs": {"muted_channels": "C1,C2"}}])"
    );
    e.be->setMuted(e.conv("C2"), true);
    REQUIRE(pumpUntil([&] { return Log().count("users.prefs.get") == gets + 2; }, 3000));
    fakeslack::pumpFor(100);
    CHECK(e.store.conversation(e.conv("C2")).muted);
    CHECK(Log().count("users.prefs.set") == 1); // sent once, then checked by a read
}

TEST("slack read: a failed mute write is never re-sent with an old list") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"muted_channels": "C1"}}})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.conversation(e.conv("C1")).muted; }, 3000));
    fakeslack::pumpFor(100);
    // The cycle's read sees C1; the set fails with a 5xx; G1 is muted in Slack
    // meanwhile, so the check after it and the next cycle see C1,G1.
    script("users.prefs.get", R"([{"ok": true, "prefs": {"muted_channels": "C1"}}])");
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"muted_channels": "C1,G1"}}})");
    script("users.prefs.set", R"([{"ok": false, "error": "fatal_error"}, {"ok": true}])");
    e.be->setMuted(e.conv("C2"), true);
    REQUIRE(pumpUntil([&] { return Log().count("users.prefs.set") == 2; }, 5000));
    fakeslack::pumpFor(150);
    Log        l;
    const auto sent = [&](int n) {
        json::Document d;
        d.parse(std::string(l.get("users.prefs.set", n)["form"]["prefs"].str()), nullptr);
        return std::string(d.root()["muted_channels"].str());
    };
    CHECK_STR(sent(0), "C1,C2");
    CHECK_STR(sent(1), "C1,G1,C2"); // from a fresh read, not the first list again
    CHECK(l.count("users.prefs.set") == 2);
    CHECK(e.store.conversation(e.conv("C2")).muted);
    CHECK(e.store.conversation(e.conv("G1")).muted);
}

TEST("slack read: a cancelled mute write doesn't stall the sync") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"muted_channels": "C1"}},
            "users.prefs.set": [{"ok": false, "error": "cancelled"}, {"ok": true}]})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.conversation(e.conv("C1")).muted; }, 3000));
    e.be->setMuted(e.conv("C2"), true);
    REQUIRE(pumpUntil([&] { return Log().count("users.prefs.set") == 2; }, 5000));
    fakeslack::pumpFor(150);
    CHECK(e.store.conversation(e.conv("C2")).muted);
    // Later wishes still go out (the fake keeps no prefs: say C2 is in).
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"muted_channels": "C1,C2"}}})");
    e.be->setMuted(e.conv("G1"), true);
    REQUIRE(pumpUntil([&] { return Log().count("users.prefs.set") == 3; }, 5000));
    fakeslack::pumpFor(150);
    CHECK(e.store.conversation(e.conv("C2")).muted);
    CHECK(e.store.conversation(e.conv("G1")).muted);
}

TEST("slack read: a failed mute and unmute leave the last wish's original") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    // No read of Slack's list works: nothing is known of it.
    set(R"({"users.prefs.get": {"ok": false, "error": "invalid_arguments"}})");
    REQUIRE(e.connect());
    REQUIRE(!e.store.conversation(e.conv("C1")).muted);
    e.be->setMuted(e.conv("C1"), true);
    e.be->setMuted(e.conv("C1"), false); // waits behind the mute, then fails too
    const int gets = Log().count("users.prefs.get");
    REQUIRE(pumpUntil([&] { return Log().count("users.prefs.get") >= gets + 2; }, 3000));
    fakeslack::pumpFor(200);
    CHECK(!e.store.conversation(e.conv("C1")).muted);
    CHECK(Log().count("users.prefs.set") == 0);
}

TEST("slack read: a list read before a mute here does not undo it") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    // The connect's read answers late, with the list as it was before.
    script("users.prefs.get", R"([{"ok": true, "prefs": {"muted_channels": ""}, "__delay": 0.6}])");
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"muted_channels": ""}},
            "users.prefs.set": {"ok": true}})");
    bool called = false;
    e.be->connect([&](bool, const std::string &) { called = true; });
    REQUIRE(pumpUntil([&] { return e.conv("C2") != kNoConv; }, 3000));
    e.be->setMuted(e.conv("C1"), true);
    bool flipped = false;
    REQUIRE(pumpUntil(
        [&] {
            flipped = flipped || !e.store.conversation(e.conv("C1")).muted;
            return called && !e.be->connecting() && Log().count("users.prefs.set") == 1 &&
                   Log().count("users.prefs.get") >= 2;
        },
        5000
    ));
    fakeslack::pumpFor(800); // the late answer has landed
    CHECK(!flipped);
    CHECK(e.store.conversation(e.conv("C1")).muted);
    Log            l;
    json::Document prefs;
    REQUIRE(prefs.parse(std::string(l.get("users.prefs.set")["form"]["prefs"].str()), nullptr));
    CHECK_STR(prefs.root()["muted_channels"].str(), "C1");
}

TEST("slack read: without the muted_channels pref, mutes stay local") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {}}, "users.prefs.set": {"ok": true}})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.store.conversation(e.conv("C2")).muted; }, 3000)); // is_muted
    REQUIRE(pumpUntil([&] { return Log().count("users.prefs.get") == 1; }, 3000)); // the connect's
    fakeslack::pumpFor(150);
    const int gets = Log().count("users.prefs.get");
    e.be->setMuted(e.conv("C1"), true);
    REQUIRE(pumpUntil([&] { return Log().count("users.prefs.get") == gets + 1; }, 3000));
    fakeslack::pumpFor(150);             // its answer lands
    e.be->setMuted(e.conv("C2"), false); // known by now: no more reads
    fakeslack::pumpFor(200);
    Log l;
    CHECK(l.count("users.prefs.get") == gets + 1);
    CHECK(l.count("users.prefs.set") == 0);
    CHECK(e.store.conversation(e.conv("C1")).muted);
    CHECK(!e.store.conversation(e.conv("C2")).muted);
}

TEST("slack read: an app-key workspace keeps mutes local") {
    if (!haveServer())
        return;
    Env e(kWorkspace, false);
    REQUIRE(e.connect());
    e.be->setMuted(e.conv("C1"), true);
    fakeslack::pumpFor(200);
    CHECK(e.store.conversation(e.conv("C1")).muted);
    CHECK(Log().count("users.prefs.set") == 0);
}

TEST("slack read: the VIP list and My keywords come with the connect's users.prefs.get") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"vip_users": "UMEG,UNEW",
                                 "highlight_words": "deploy, on call ,"}}})");
    REQUIRE(e.connect());
    REQUIRE(pumpUntil([&] { return e.user("UMEG").vip; }, 3000));
    CHECK_FALSE(e.user("UMIRA").vip);
    // A VIP nobody has messaged yet is known too.
    const model::UserRef fresh = e.store.findUser("UNEW");
    REQUIRE(fresh != model::kNoUser);
    CHECK(e.store.user(fresh).vip);
    // My keywords mention me (any case, a phrase too), with no call of their own.
    CHECK(e.store.mentionsMe("Deploy is done"));
    CHECK(e.store.mentionsMe("who is on call?"));
    CHECK_FALSE(e.store.mentionsMe("redeploying"));
    CHECK(Log().count("users.prefs.get") == 1);
}

TEST("slack read: switching to Slack's Names while the connect asks waits for its answer") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"display_real_names_override": -1},
                                 "__delay": 3.0}})");
    e.be->setNamesMode(model::Backend::NamesMode::Full);
    REQUIRE(e.connect());
    // Once the connect has settled, with users.prefs.get still on its way.
    pumpUntil([] { return false; }, 1000);
    REQUIRE(Log().count("users.prefs.get") == 1);
    CHECK(e.store.realNames());
    e.be->setNamesMode(model::Backend::NamesMode::Service);
    // That answer, read in the mode it finds, decides.
    REQUIRE(pumpUntil([&] { return !e.store.realNames(); }, 5000));
    CHECK_STR(e.user("UMEG").displayName, "Meg");
    // Past the paced lane's spacing: a second ask would have gone out.
    pumpUntil([] { return false; }, 2500);
    CHECK(Log().count("users.prefs.get") == 1);
}

TEST("slack read: switching Names away and back while Slack is asked asks once") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"display_real_names_override": -1},
                                 "__delay": 3.0}})");
    REQUIRE(e.connect());
    // Once the connect has settled (users.list too), with users.prefs.get
    // still on its way: switch away and back.
    pumpUntil([] { return false; }, 1000);
    REQUIRE(Log().count("users.prefs.get") == 1);
    e.be->setNamesMode(model::Backend::NamesMode::Full);
    e.be->setNamesMode(model::Backend::NamesMode::Service);
    REQUIRE(pumpUntil([&] { return !e.store.realNames(); }, 5000));
    // Past the paced lane's spacing: a second ask would have gone out.
    pumpUntil([] { return false; }, 2500);
    CHECK(Log().count("users.prefs.get") == 1);
}

TEST("slack read: a local Names choice ignores Slack's answer until switched back") {
    if (!haveServer())
        return;
    Env e;
    set(kMeg);
    set(R"({"users.prefs.get": {"ok": true, "prefs": {"display_real_names_override": -1}}})");
    e.be->setNamesMode(model::Backend::NamesMode::Full);
    REQUIRE(e.connect());
    // users.prefs.get still fires once per connect for VIP, but its
    // Names-specific result (the override) is ignored while not in Service.
    REQUIRE(pumpUntil([] { return Log().count("users.prefs.get") == 1; }, 3000));
    // Its answer lands too (a switch while it is on its way asks no second time).
    fakeslack::pumpFor(200);
    CHECK_STR(e.user("UMEG").displayName, "Meg Ryan");
    e.be->setNamesMode(model::Backend::NamesMode::Service);
    REQUIRE(pumpUntil([&] { return !e.store.realNames(); }, 3000));
    CHECK_STR(e.user("UMEG").displayName, "Meg");
    // Switched back, Slack is asked again: on the paced lane, maybe after the
    // switch shows, and a periodic re-read may land in between too.
    CHECK(pumpUntil([] { return Log().count("users.prefs.get") >= 2; }, 5000));
}

TEST("slack read: app-key workspaces sweep DM activity instead of client.counts") {
    if (!haveServer())
        return;
    Env e(kWorkspace, /*session=*/false);
    set(
        R"({"conversations.info?channel=D1": {"ok": true, "channel": {"id": "D1", "is_im": true,
              "user": "UMIRA", "last_read": "1700000000.000000", "latest": "1700000500.000000"}}})"
    );
    REQUIRE(e.connect());
    REQUIRE(pumpUntil(
        [&] {
            return e.store.conversation(e.conv("D1")).latest == model::parseTs("1700000500.000000");
        },
        3000
    ));
    CHECK(Log().count("client.counts") == 0);
    CHECK(!e.be->capabilities().threadsView && !e.be->capabilities().messageReminders);
}

TEST("slack read: mappers — blocks, rich text, message_changed, conversations") {
    model::Store   store;
    json::Document d;
    REQUIRE(d.parse(
        std::string_view(
            R"({"subtype": "message_changed", "message": {
        "ts": "1.000001", "user": "U1", "text": "", "blocks": [{"type": "rich_text", "elements": [
          {"type": "rich_text_section", "elements": [
            {"type": "text", "text": "hey "}, {"type": "user", "user_id": "U2"},
            {"type": "text", "text": " bold ", "style": {"bold": true}},
            {"type": "link", "url": "https://x.io", "text": "x"},
            {"type": "emoji", "name": "wave", "skin_tone": 3}]},
          {"type": "rich_text_list", "style": "ordered", "elements": [
            {"type": "rich_text_section", "elements": [{"type": "text", "text": "a"}]},
            {"type": "rich_text_section", "elements": [{"type": "text", "text": "b"}]}]},
          {"type": "rich_text_preformatted", "elements": [{"type": "text", "text": "code"}]}]}]}})"
        ),
        nullptr
    ));
    const model::Message m = slack::mapjson::toMessage(d.root(), store);
    CHECK(m.ts == model::parseTs("1.000001"));
    CHECK_STR(
        m.text, "hey <@U2> *bold* <https://x.io|x>:wave::skin-tone-3:\n1. a\n2. b\n```code```"
    );
    // rich_text alongside a text keeps the text (the blocks mirror it).
    REQUIRE(d.parse(
        std::string_view(R"({"ts": "2.0", "text": "*raw*", "blocks": [
        {"type": "rich_text", "elements": []}]})"),
        nullptr
    ));
    CHECK_STR(slack::mapjson::toMessage(d.root(), store).text, "*raw*");
    // A flattened text (line breaks gone) gives way to the blocks' lines,
    // their raw & < > escaped like text.
    REQUIRE(d.parse(
        std::string_view(
            R"({"ts": "3.0", "text": "a &amp; b.  did:  • x -&gt; y • z  end", "blocks": [
        {"type": "rich_text", "elements": [
          {"type": "rich_text_section", "elements": [{"type": "text", "text": "a & b.\n\ndid:"}]},
          {"type": "rich_text_list", "style": "bullet", "indent": 0, "elements": [
            {"type": "rich_text_section", "elements": [{"type": "text", "text": "x -> y"}]},
            {"type": "rich_text_section", "elements": [{"type": "text", "text": "z"}]}]},
          {"type": "rich_text_section", "elements": [{"type": "text", "text": "end"}]}]}]})"
        ),
        nullptr
    ));
    CHECK_STR(
        slack::mapjson::toMessage(d.root(), store).text, "a &amp; b.\n\ndid:\n• x -&gt; y\n• z\nend"
    );
    // Nested lists from blocks: 4 spaces a level, the bullet by level.
    REQUIRE(d.parse(
        std::string_view(R"({"ts": "3.5", "blocks": [{"type": "rich_text", "elements": [
          {"type": "rich_text_list", "style": "bullet", "elements": [
            {"type": "rich_text_section", "elements": [{"type": "text", "text": "a"}]}]},
          {"type": "rich_text_list", "style": "bullet", "indent": 1, "elements": [
            {"type": "rich_text_section", "elements": [{"type": "text", "text": "b"}]}]},
          {"type": "rich_text_list", "style": "ordered", "indent": 2, "elements": [
            {"type": "rich_text_section", "elements": [{"type": "text", "text": "c"}]}]}]}]})"),
        nullptr
    ));
    CHECK_STR(slack::mapjson::toMessage(d.root(), store).text, "• a\n    ◦ b\n        1. c");
    REQUIRE(d.parse(
        std::string_view(R"({"id": "C5", "name": "dev", "is_private": true,
        "last_read": "10.0", "latest": {"ts": "20.0"}, "unread_count": 0,
        "notification_preference": "mentions",
        "properties": {"canvas": {"file_id": "F9"}}})"),
        nullptr
    ));
    const model::Conversation c = slack::mapjson::toConversation(d.root(), store);
    CHECK(c.kind == model::ConvKind::Private);
    CHECK(c.unread == 1); // latest > last_read stands in for a missing count
    CHECK(c.notify == model::NotifyLevel::Mentions);
    CHECK(!c.canvasTitle.empty());
    CHECK_STR(c.canvasId, "F9");
}

#endif // !_WIN32
