#include "app/screens/messages/image_cache.h"
#include "plat/testing.h"
#include "screens/shell/accounts.h"
#include "screens/shell/settings.h"
#include "screens/shell/shell.h"
#include "screens/shell/slack_deep_link.h"
#include "support/fake_slack_server.h"
#include "support/test.h"
#include "ui/controls.h"

TEST("sign-in handoff: accept only a workspace HTTPS desktop redirect") {
    using shell::slackSigninWorkspace;
    CHECK(
        slackSigninWorkspace("https://fixture-2.slack.com/ssb/redirect") == "fixture-2.slack.com"
    );
    CHECK(
        slackSigninWorkspace("HTTPS://FIXTURE-2.SLACK.COM:443/ssb/redirect?q=value#ignored") ==
        "fixture-2.slack.com"
    );
    for (const char *url :
         {"http://team.slack.com/ssb/redirect",
          "https://team.slack.com:8443/ssb/redirect",
          "https://app.slack.com/ssb/redirect",
          "https://signin.slack.com/ssb/redirect",
          "https://slack.com/ssb/redirect",
          "https://team.slack.com.example/ssb/redirect",
          "https://x.team.slack.com/ssb/redirect",
          "https://-team.slack.com/ssb/redirect",
          "https://team.slack.com/ssb/redirect/more",
          "https://team.slack.com/archives/C1",
          "slack://open?team=T1",
          "msga://oauth/callback"})
        CHECK(slackSigninWorkspace(url).empty());
}

TEST("sign-in handoff: cancellation keeps the workspace and approval opens Slack authorization") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
        "auth.test":{"ok":true,"team_id":"TEXISTING","user_id":"UME","url":"https://existing.slack.com/"},
        "users.conversations":{"ok":true,"channels":[{"id":"C1","name":"general","is_member":true}]}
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
    settings.slackClientId = "fixture-id";
    ui::Window         win(plat::WindowDesc{});
    shell::Shell       sh(ctx, win, settings, {});
    net::Client        client(app->platform());
    shell::Accounts    accounts(ctx, sh, win, settings, {}, none, client, {});
    slack::Credentials c;
    c.teamId       = "TEXISTING";
    c.token        = "xoxp-fixture";
    const auto rec = slack::toRecord(c);
    accounts.store().save(rec);
    accounts.store().setActive(rec.key());
    accounts.start();
    const double end = app->nowMs() + 5000;
    while ((ctx.store().workspaceUrl.empty() || sh.waiting()) && app->nowMs() < end)
        app->pump(2);
    REQUIRE(ctx.store().workspaceUrl == "https://existing.slack.com/");
    REQUIRE(!sh.waiting());
    REQUIRE(accounts.handleUrl("https://existing.slack.com/ssb/redirect"));
    REQUIRE(!win.topPopup());

    const auto *existing = &ctx.store();
    const char *url      = "https://second.slack.com/ssb/redirect?next=https://example.invalid";
    auto       *previous = win.showPopup(std::make_unique<ui::Dialog>("Fixture"));
    REQUIRE(accounts.handleUrl(url));
    auto *prompt = static_cast<ui::Dialog *>(win.topPopup());
    REQUIRE(prompt && prompt != previous);
    CHECK(accounts.handleUrl(url));
    CHECK(win.topPopup() == prompt);
    prompt->reject();
    REQUIRE(win.topPopup() == previous);
    win.closePopup(previous);
    CHECK(&ctx.store() == existing);
    CHECK(accounts.store().active() == rec.key());
    std::string opened;
    CHECK(!app->platform().testHooks()->lastOpenedUrl(&opened));

    REQUIRE(accounts.handleUrl(url));
    prompt = static_cast<ui::Dialog *>(win.topPopup());
    REQUIRE(prompt);
    prompt->accept();
    REQUIRE(app->platform().testHooks()->lastOpenedUrl(&opened));
    CHECK(opened.starts_with("https://slack.com/oauth/v2/authorize?"));
    CHECK(opened.find("example.invalid") == std::string::npos);
    CHECK(accounts.store().active() == rec.key());
    CHECK(accounts.store().all().size() == 1);

    // The browser tab may have been closed: the link offers another try, and a
    // link to another workspace replaces the prompt.
    CHECK(accounts.handleUrl(url));
    prompt = static_cast<ui::Dialog *>(win.topPopup());
    REQUIRE(prompt);
    CHECK(accounts.handleUrl("https://third.slack.com/ssb/redirect"));
    REQUIRE(win.topPopup());
    CHECK(win.topPopup() != prompt);
    static_cast<ui::Dialog *>(win.topPopup())->reject();
    CHECK(!win.topPopup());
    accounts.signOut(rec.key());
}

TEST("sign-in handoff: a link that launches msga waits for the workspaces to connect") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(fakeslack::ctl("POST", "/_ctl/reset").ok());
    // An address each, in the order they ask: with one for both, the link would
    // open whichever connected first.
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
        "auth.test":[{"__delay":0.3,"ok":true,"user_id":"UME","url":"https://existing.slack.com/"},
                     {"ok":true,"user_id":"UME","url":"https://stored.slack.com/"}],
        "users.conversations":{"ok":true,"channels":[{"id":"C1","name":"general","is_member":true}]}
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
    const auto          saveWorkspace = [&](const char *team, const char *url) {
        slack::Credentials c;
        c.teamId       = team;
        c.token        = "xoxp-fixture";
        c.workspaceUrl = url;
        const auto rec = slack::toRecord(c);
        accounts.store().save(rec);
        return rec.key();
    };
    // The first one's address is unknown until it connects; the second one's is
    // stored, and it has not even started.
    const auto first  = saveWorkspace("TCOLD1", "");
    const auto second = saveWorkspace("TCOLD2", "https://stored.slack.com/");
    accounts.store().setActive(first);
    accounts.start();
    const auto waitFor = [&](auto condition) {
        const double end = app->nowMs() + 5000;
        while (!condition() && app->nowMs() < end)
            app->pump(2);
        return condition();
    };

    // The first one has asked (and waits for its answer) before the second does.
    REQUIRE(waitFor([] {
        return fakeslack::ctl("GET", "/_ctl/log").body.find("auth.test") != std::string::npos;
    }));
    REQUIRE(accounts.handleUrl("https://stored.slack.com/ssb/redirect"));
    CHECK(accounts.store().active() == second);
    CHECK(!win.topPopup());

    REQUIRE(accounts.handleUrl("https://existing.slack.com/ssb/redirect"));
    CHECK(!win.topPopup()); // not offered while the first one is connecting
    REQUIRE(waitFor([&] { return accounts.store().active() == first; }));
    CHECK(!win.topPopup());

    accounts.signOut(second);
    accounts.signOut(first);
}

TEST("sign-in handoff: a new workspace is offered once the others have connected") {
    REQUIRE(!fakeslack::server().empty());
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
        "auth.test":{"__delay":0.3,"ok":true,"user_id":"UME","url":"https://existing.slack.com/"}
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
    c.teamId       = "TCOLD3";
    c.token        = "xoxp-fixture";
    const auto rec = slack::toRecord(c);
    accounts.store().save(rec);
    accounts.store().setActive(rec.key());
    accounts.start();

    REQUIRE(accounts.handleUrl("https://second.slack.com/ssb/redirect"));
    CHECK(!win.topPopup());
    const double end = app->nowMs() + 5000;
    while (!win.topPopup() && app->nowMs() < end)
        app->pump(2);
    REQUIRE(win.topPopup());
    static_cast<ui::Dialog *>(win.topPopup())->reject();
    accounts.signOut(rec.key());
}
