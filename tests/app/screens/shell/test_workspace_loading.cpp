// Workspace startup through Accounts, the headless shell and a local Slack server.
#include "app/screens/messages/image_cache.h"
#include "app/screens/messages/message_list.h"
#ifdef MSGA_MULTIBACKEND
#include "app/mattermost/api.h"
#endif
#include "base/time.h"
#include "screens/shell/accounts.h"
#include "screens/shell/settings.h"
#include "screens/shell/shell.h"
#include "support/fake_slack_server.h"
#include "support/test.h"

#include <algorithm>

TEST("workspace loading: offline state, per-workspace retries and recovery") {
    if (fakeslack::server().empty())
        return;
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
        "auth.test":[{"__partial":true},{"__delay":0.6,"ok":true,"user_id":"UME"}],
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
    const auto          saveWorkspace = [&](const char *prefix) {
        slack::Credentials c;
        c.teamId = prefix + std::to_string(base::monotonicMs());
        c.token  = "xoxc-fixture";
        c.cookie = "xoxd-fixture";
        auto rec = slack::toRecord(c);
        accounts.store().save(rec);
        return rec.key();
    };
    const auto first = saveWorkspace("TLOAD1"), second = saveWorkspace("TLOAD2");
    accounts.store().setActive(first);
    accounts.start();
    auto &list         = *static_cast<screens::MessageList *>(sh.messagesView());
    using State        = screens::MessageList::State;
    const auto waitFor = [&](auto condition) {
        const double end = app->nowMs() + 5000;
        while (!condition() && app->nowMs() < end)
            app->pump(2);
        return condition();
    };

    accounts.networkChanged(false);
    CHECK(list.state() == State::Reconnecting);
    accounts.networkChanged(true);
    CHECK(list.state() == State::Loading);
    REQUIRE(waitFor([&] { return list.state() == State::Reconnecting; }));
    accounts.switchTo(second);
    CHECK(list.state() == State::Loading);
    accounts.switchTo(first);
    CHECK(list.state() == State::Reconnecting);
    REQUIRE(waitFor([&] { return !sh.waiting(); }));
    CHECK(ctx.store().findConversation("C1") != model::kNoConv);
    accounts.networkChanged(false);
    CHECK(list.state() != State::Reconnecting);

    accounts.signOut(second);
    accounts.signOut(first);
}

#ifdef MSGA_MULTIBACKEND
TEST("workspace loading: a Mattermost account's last team signed out takes its DM sort along") {
    std::string err;
    auto        app = ui::App::create(&err);
    REQUIRE(app);
    model::Store            blank;
    model::NullBackend      none(blank);
    screens::ImageCache     images(app->platform());
    screens::Context        ctx{*app, blank, none, images, {}, {}, {}, {}, {}};
    shell::Settings         settings;
    ui::Window              win(plat::WindowDesc{});
    shell::Shell            sh(ctx, win, settings, {});
    net::Client             client(app->platform());
    shell::Accounts         accounts(ctx, sh, win, settings, {}, none, client, {});
    mattermost::Credentials c;
    c.server            = "https://chat.example.com";
    c.token             = "tok";
    c.userId            = "U1";
    const auto saveTeam = [&](const char *team) {
        c.teamId = team;
        auto rec = mattermost::toRecord(c);
        accounts.store().save(rec);
        return rec.key();
    };
    const auto        first = saveTeam("TMMSORT1"), second = saveTeam("TMMSORT2");
    const std::string scope = mattermost::directScope(c);
    settings.sidebarSorts.push_back({scope, "#direct", "alpha"});
    const auto kept = [&] {
        return std::any_of(
            settings.sidebarSorts.begin(), settings.sidebarSorts.end(), [&](auto &p) {
                return p.workspace == scope;
            }
        );
    };
    accounts.signOut(first);
    CHECK(kept()); // the other team still shares it
    accounts.signOut(second);
    CHECK_FALSE(kept());
}
#endif
