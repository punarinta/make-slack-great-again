// Workspace startup through Accounts, the headless shell and a local Slack server.
#include "app/screens/messages/image_cache.h"
#include "app/screens/messages/message_list.h"
#include "base/time.h"
#include "screens/shell/accounts.h"
#include "screens/shell/settings.h"
#include "screens/shell/shell.h"
#include "support/fake_slack_server.h"
#if defined(MSGA_MULTIBACKEND) && defined(MSGA_MM_FAKE_SERVER)
#include "app/mattermost/api.h"
#include "support/fake_llm_server.h"
#endif
#include "support/test.h"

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

#if defined(MSGA_MULTIBACKEND) && defined(MSGA_MM_FAKE_SERVER)
TEST("workspace loading: a Mattermost DM from a team without the DMs opens in the one with them") {
    if (fakellm::server().empty())
        return;
    std::string err;
    auto        app = ui::App::create(&err);
    REQUIRE(app);
    plat::App &pa = app->platform();
    fakellm::ctl(pa, "POST", "/_ctl/reset");
    // Only the DM: the boots fail (nothing else answers), which the DM
    // doesn't need.
    fakellm::script(
        pa,
        "/api/v4/channels/direct",
        R"([{"__raw":"{\"id\":\"d9\",\"type\":\"D\",\"team_id\":\"\",\"name\":\"UME__UANN\",\"delete_at\":0}"}])"
    );
    model::Store        blank;
    model::NullBackend  none(blank);
    screens::ImageCache images(pa);
    screens::Context    ctx{*app, blank, none, images, {}, {}, {}, {}, {}};
    shell::Settings     settings;
    ui::Window          win(plat::WindowDesc{});
    shell::Shell        sh(ctx, win, settings, {});
    net::Client         client(pa);
    shell::Accounts     accounts(ctx, sh, win, settings, {}, none, client, {});
    const auto          team = [&](const char *id, bool dms) {
        mattermost::Credentials c;
        c.server = fakellm::server();
        c.token  = "tok";
        c.userId = "UME";
        c.teamId = id;
        c.dms    = dms;
        auto rec = mattermost::toRecord(c);
        accounts.store().save(rec);
        return rec.key();
    };
    const std::string first = team("TDM1", true), second = team("TDM2", false);
    accounts.store().setActive(second);
    accounts.start();
    const auto waitFor = [&](auto condition) {
        const double end = app->nowMs() + 5000;
        while (!condition() && app->nowMs() < end)
            app->pump(2);
        return condition();
    };
    // In the second team: the first comes on screen with the DM open.
    ctx.backend().openDm(ctx.store().internUser("UANN"), nullptr);
    REQUIRE(waitFor([&] { return ctx.store().findConversation("d9") != model::kNoConv; }));
    CHECK(accounts.store().active() == first);
    CHECK(sh.current() == ctx.store().findConversation("d9"));
    // The first team goes: the second lists the server's DMs from now on.
    CHECK_FALSE(mattermost::fromRecord(*accounts.store().find(second)).dms);
    accounts.signOut(first);
    REQUIRE(accounts.store().find(second) != nullptr);
    CHECK(mattermost::fromRecord(*accounts.store().find(second)).dms);
    accounts.signOut(second);
}
#endif
