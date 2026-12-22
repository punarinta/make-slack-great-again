// Expired sessions keep the cache available after the network backend stops.
#include "app/cache/workspace_cache.h"
#include "app/screens/messages/image_cache.h"
#include "app/screens/messages/message_list.h"
#include "base/time.h"
#include "screens/shell/accounts.h"
#include "screens/shell/composer.h"
#include "screens/shell/settings.h"
#include "screens/shell/shell.h"
#include "support/fake_slack_server.h"
#include "support/test.h"
#include "ui/controls.h"

TEST("expired workspace: the cached channel and thread stay available and read-only") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
            "auth.test":{"ok":false,"error":"invalid_auth"},
            "conversations.history":{"ok":false,"error":"invalid_auth"},
            "conversations.replies":{"ok":false,"error":"invalid_auth"}
        })")
            .ok()
    );

    std::string err;
    auto        app = ui::App::create(&err);
    REQUIRE(app);
    model::Store        blank;
    model::NullBackend  none(blank);
    screens::ImageCache images(app->platform());
    screens::Context    ctx{*app, blank, none, images, {}, {}, {}, {}, {}};
    shell::Settings     settings;
    ui::Window          win(plat::WindowDesc{});
    shell::Shell        sh(ctx, win, settings, {});
    net::Client         client(app->platform());
    shell::Accounts     accounts(ctx, sh, win, settings, {}, none, client, {});
    const auto          saveWorkspace = [&](std::string prefix) {
        slack::Credentials c;
        c.teamId = prefix + std::to_string(base::monotonicMs());
        c.token  = "xoxc-fixture";
        c.cookie = "xoxd-fixture";
        auto rec = slack::toRecord(c);
        accounts.store().save(rec);
        return rec.key();
    };
    const auto          first = saveWorkspace("TEXPIRED1"), second = saveWorkspace("TEXPIRED2");
    constexpr model::Ts ts = 1780000000000010;
    {
        model::Store          saved;
        cache::WorkspaceCache disk(
            app->platform(), saved, cache::WorkspaceCache::dirFor(app->platform(), first)
        );
        json::Document metadata;
        disk.load(&metadata);
        for (const char *id : {"CFIRST", "CSECOND"}) {
            model::Conversation channel;
            channel.id            = id;
            channel.name          = id;
            channel.hasMoreBefore = false;
            const auto conv       = saved.addConversation(std::move(channel));
            disk.track(conv);
            model::Message msg;
            msg.ts   = ts;
            msg.text = "Already cached";
            saved.addMessage(conv, std::move(msg));
        }
        disk.setLastConversation(saved.findConversation("CFIRST"));
        disk.close(true);
    }
    accounts.store().setActive(first);
    accounts.start();
    auto      &cached = ctx.store();
    const auto conv = cached.findConversation("CFIRST"), other = cached.findConversation("CSECOND");
    REQUIRE(conv != model::kNoConv);
    REQUIRE(other != model::kNoConv);

    const auto waitForExpired = [&] {
        const double end = app->nowMs() + 5000;
        while (!sh.workspaceNeedsSignIn() && app->nowMs() < end)
            app->pump(2);
        return sh.workspaceNeedsSignIn();
    };
    REQUIRE(waitForExpired());
    CHECK(sh.signedIn());
    CHECK(!sh.waiting());
    CHECK(&ctx.store() == &cached);
    CHECK(sh.current() == conv);
    CHECK(cached.findMessage(conv, ts) != nullptr);
    CHECK(!sh.composer().enabled());
    CHECK(cached.findMessage(other, ts) == nullptr);
    sh.open(other);
    CHECK(cached.findMessage(other, ts) != nullptr);
    CHECK(!sh.composer().enabled());
    sh.open(conv);
    CHECK(!sh.composer().enabled());
    sh.open(conv); // opened again, it stays locked
    CHECK(!sh.composer().enabled());
    sh.openThread(conv, ts);
    CHECK(!sh.threadComposer()->enabled());
    sh.closeThread();
    sh.openThread(conv, ts); // the same thread again
    CHECK(!sh.threadComposer()->enabled());
    app->setUserTextScale(1.25f); // builds the open thread again
    for (int i = 0; i < 5; ++i)
        app->pump(2);
    CHECK(!sh.threadComposer()->enabled());

    accounts.switchTo(second);
    REQUIRE(waitForExpired());
    CHECK(sh.signedIn());
    CHECK(!sh.waiting());
    CHECK(&ctx.store() != &cached);
    accounts.switchTo(first);
    CHECK(&ctx.store() == &cached);
    CHECK(sh.current() == conv);
    CHECK(sh.workspaceNeedsSignIn());
    CHECK(!sh.composer().enabled());

    // A sign-in link to it offers to sign in again, not its cached copy.
    cached.workspaceUrl = "https://expired.slack.com/";
    CHECK(accounts.handleUrl("https://expired.slack.com/ssb/redirect"));
    REQUIRE(win.topPopup());
    static_cast<ui::Dialog *>(win.topPopup())->reject();
    accounts.signOut(second);
    accounts.signOut(first);
}

TEST("expired workspace: a load cut short by the sign-out doesn't leave the chat loading") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
            "auth.test":{"__delay":0.3,"ok":false,"error":"invalid_auth"},
            "conversations.history":{"__delay":3,"ok":true,"messages":[]},
            "conversations.replies":{"__delay":3,"ok":true,"messages":[]}
        })")
            .ok()
    );

    std::string err;
    auto        app = ui::App::create(&err);
    REQUIRE(app);
    model::Store        blank;
    model::NullBackend  none(blank);
    screens::ImageCache images(app->platform());
    screens::Context    ctx{*app, blank, none, images, {}, {}, {}, {}, {}};
    shell::Settings     settings;
    ui::Window          win(plat::WindowDesc{});
    shell::Shell        sh(ctx, win, settings, {});
    net::Client         client(app->platform());
    shell::Accounts     accounts(ctx, sh, win, settings, {}, none, client, {});
    slack::Credentials  c;
    c.teamId       = "TEXPIRED3" + std::to_string(base::monotonicMs());
    c.token        = "xoxc-fixture";
    c.cookie       = "xoxd-fixture";
    const auto rec = slack::toRecord(c);
    const auto key = rec.key();
    accounts.store().save(rec);
    {
        model::Store          saved;
        cache::WorkspaceCache disk(
            app->platform(), saved, cache::WorkspaceCache::dirFor(app->platform(), key)
        );
        json::Document metadata;
        disk.load(&metadata);
        model::Conversation channel;
        channel.id   = "CNEW"; // known, never opened: nothing of it is cached
        channel.name = "new";
        disk.setLastConversation(saved.addConversation(std::move(channel)));
        disk.close(true);
    }
    accounts.store().setActive(key);
    accounts.start();
    auto &list         = *static_cast<screens::MessageList *>(sh.messagesView());
    using State        = screens::MessageList::State;
    const auto waitFor = [&](auto condition) {
        const double end = app->nowMs() + 2500;
        while (!condition() && app->nowMs() < end)
            app->pump(2);
        return condition();
    };
    REQUIRE(sh.current() != model::kNoConv);
    CHECK(list.state() == State::Loading);
    REQUIRE(waitFor([&] { return sh.workspaceNeedsSignIn(); }));
    CHECK(waitFor([&] { return list.state() == State::Empty; }));
    CHECK(!sh.composer().enabled());
    accounts.signOut(key);
}
