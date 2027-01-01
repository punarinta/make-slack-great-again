// Workspace startup through Accounts, the headless shell and a local Slack server.
#include "app/screens/messages/image_cache.h"
#include "app/screens/messages/message_list.h"
#ifdef MSGA_MULTIBACKEND
#include "app/mattermost/api.h"
#endif
#include "base/time.h"
#include "screens/settings/settings_dialog.h"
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

// Multi-window (EXPERIMENTAL POC): a workspace moved to a window of its own
// shows there and leaves the main window's rail; closing that window brings
// it back. Saved in Settings::windowWorkspaces.
TEST("workspace loading: a workspace moves to a window of its own and back") {
    if (fakeslack::server().empty())
        return;
    REQUIRE(
        fakeslack::ctl("POST", "/_ctl/set", R"({
        "auth.test":{"ok":true,"user_id":"UME"},
        "users.conversations":{"ok":true,"channels":[{"id":"C1","name":"general","is_member":true}]}
    })")
            .ok()
    );
    std::string err;
    auto        app = ui::App::create(&err);
    REQUIRE(app);
    model::Store                      blank;
    model::NullBackend                none(blank);
    screens::ImageCache               images(app->platform());
    screens::Context                  ctx{*app, blank, none, images, {}, {}, {}, {}, {}};
    shell::Settings                   settings;
    ui::Window                        win(plat::WindowDesc{});
    shell::Shell                      sh(ctx, win, settings, {});
    // The other window, as main makes it.
    std::unique_ptr<screens::Context> xctx;
    std::unique_ptr<ui::Window>       xwin;
    std::unique_ptr<shell::Shell>     xsh;
    int                               destroyed = 0;
    net::Client                       client(app->platform());
    shell::Accounts                   accounts(ctx, sh, win, settings, {}, none, client, {});
    // As main wires them: switching through Accounts, and which window
    // holds a workspace.
    sh.onSwitchWorkspace = [&](const std::string &key) { accounts.switchTo(key); };
    sh.windowFor         = [&](const std::string &key) -> shell::Shell         *{
        shell::Shell *o = accounts.shellOf(key);
        return o == &sh ? nullptr : o;
    };
    accounts.makeWindow = [&](uint32_t id) -> shell::Accounts::Window {
        xctx.reset(new screens::Context{*app, blank, none, images, {}, {}, {}, {}, {}});
        plat::WindowDesc d; // where it was last, as main places it
        settings.restoreWindowPlace(id, d);
        xwin                  = std::make_unique<ui::Window>(d);
        xsh                   = std::make_unique<shell::Shell>(*xctx, *xwin, settings, "", "", &sh);
        sh.settingsInWindow   = true;
        xsh->settingsInWindow = true;
        return {xsh.get(), xctx.get(), xwin.get()};
    };
    accounts.destroyWindow = [&](uint32_t) {
        ++destroyed;
        xsh.reset();
        xwin.reset();
        xctx.reset();
    };
    std::vector<std::string> ids;
    const auto               saveWorkspace = [&](const char *prefix) {
        slack::Credentials c;
        c.teamId = prefix + std::to_string(base::monotonicMs());
        c.token  = "xoxc-fixture";
        c.cookie = "xoxd-fixture";
        auto rec = slack::toRecord(c);
        accounts.store().save(rec);
        ids.push_back(rec.id);
        return rec.key();
    };
    const auto first = saveWorkspace("TMOVE1"), second = saveWorkspace("TMOVE2"),
               third = saveWorkspace("TMOVE3");
    accounts.store().setActive(first);
    accounts.start();
    CHECK_STR(ctx.store().workspaceId, ids[0]);
    CHECK(sh.primary());

    // To a new window: it shows there, the main window's rail leaves it out.
    // Its saved place was on a monitor since unplugged: it opens on one
    // that is there, at its saved size.
    settings.windowGeometry = {"1 6000 4000 900 600 0"};
    accounts.moveWorkspace(second, -1);
    REQUIRE(xsh != nullptr);
    if (app->platform().hasWindows()) {
        const plat::Window &n = xwin->native();
        CHECK((n.size().w == 900 && n.size().h == 600));
        REQUIRE(n.position().has_value());
        bool onScreen = false;
        for (const plat::Monitor &m : app->platform().monitors()) {
            const plat::Rect &a = m.workArea;
            onScreen = onScreen ||
                       (n.position()->x >= a.x && n.position()->y >= a.y &&
                        n.position()->x + 900 <= a.x + a.w && n.position()->y + 600 <= a.y + a.h);
        }
        CHECK(onScreen);
        // And where it is now is what's saved.
        settings.windowGeometry.clear();
        settings.saveWindowPlace(1, n);
        CHECK(
            settings.windowGeometry == std::vector<std::string>{
                                           "1 " + std::to_string(int(n.position()->x)) + " " +
                                           std::to_string(int(n.position()->y)) + " 900 600 0"
                                       }
        );
    }
    CHECK_FALSE(xsh->primary());
    CHECK(&xsh->avatars() == &sh.avatars()); // one decoded-picture cache for the app
    CHECK_STR(xctx->store().workspaceId, ids[1]);
    CHECK_STR(ctx.store().workspaceId, ids[0]); // the main window as it was
    CHECK(sh.railOrder() == (std::vector<std::string>{first, third}));
    CHECK(xsh->railOrder() == std::vector<std::string>{second});
    CHECK(accounts.shellOf(second) == xsh.get());
    CHECK(accounts.shellOf(first) == &sh);
    CHECK(settings.windowWorkspaces == std::vector<std::string>{"1 " + second});
    CHECK(accounts.windowOf(second) == 1);

    // Adding from that window's "+": the sign-in shows there, not in the main
    // window (what it signs in then lives there too).
    accounts.addFrom(accounts.addChoices().front().id, xsh.get()); // Slack
    for (int i = 0; i < 5 && !xwin->topPopup(); ++i)
        app->pump(2);
    REQUIRE(xwin->topPopup() != nullptr);
    CHECK(win.topPopup() == nullptr);
    xwin->topPopup()->close();
    app->pump(2);

    // Settings is one window for the app, however it's opened: from the
    // other window, then from the main one, it's the main shell's.
    xsh->openSettings();
    app->pump(2);
    REQUIRE(sh.settingsDialog() != nullptr);
    CHECK(xsh->settingsDialog() == nullptr);
    settings::SettingsDialog *const dlg = sh.settingsDialog();
    sh.openSettings();
    xsh->openAiSettings();
    app->pump(2);
    CHECK(sh.settingsDialog() == dlg);
    CHECK(xsh->settingsDialog() == nullptr);
    dlg->close();
    app->pump(4);
    CHECK(sh.settingsDialog() == nullptr);

    // The app menu's Help → Keyboard shortcuts (id 20): in the window in use
    // (main's menuTarget picks it), not the main window.
    sh.menuTarget = [&]() -> shell::Shell * { return xsh.get(); };
    plat::Event menu;
    menu.type = plat::EventType::AppMenuItem;
    menu.id   = 20;
    sh.handleAppEvent(menu);
    app->pump(2);
    CHECK(xwin->topPopup() != nullptr);
    CHECK(win.topPopup() == nullptr);
    if (xwin->topPopup())
        xwin->topPopup()->close();
    app->pump(2);
    sh.menuTarget = nullptr;

    // Another one into that window ("Move to window" → Window 1): both on
    // its rail, the one moved on screen; the menu's label names both.
    accounts.moveWorkspace(third, 1);
    CHECK(xsh->railOrder() == (std::vector<std::string>{second, third}));
    CHECK(sh.railOrder() == std::vector<std::string>{first});
    CHECK_STR(xctx->store().workspaceId, ids[2]);
    const auto windows = accounts.windowList();
    REQUIRE(windows.size() == 1);
    CHECK(windows[0].first == 1);
    CHECK(windows[0].second.find(", ") != std::string::npos); // two names

    // Its window closed: back in the main window, which still shows its own.
    accounts.closeWindow(1);
    for (int i = 0; i < 5 && !destroyed; ++i)
        app->pump(2);
    CHECK(destroyed == 1);
    CHECK(settings.windowWorkspaces.empty());
    CHECK(sh.railOrder().size() == 3);
    CHECK(accounts.shellOf(second) == &sh);
    CHECK_STR(ctx.store().workspaceId, ids[0]);

    // The one on screen moved: the main window shows the other.
    accounts.moveWorkspace(first, -1);
    REQUIRE(xsh != nullptr);
    CHECK_STR(xctx->store().workspaceId, ids[0]);
    CHECK_STR(ctx.store().workspaceId, ids[1]);
    CHECK(sh.railOrder() == (std::vector<std::string>{second, third}));
    // And back by the menu's "Move to main window": the emptied window goes.
    accounts.moveWorkspace(first, 0);
    for (int i = 0; i < 5 && destroyed < 2; ++i)
        app->pump(2);
    CHECK(destroyed == 2);
    CHECK(sh.railOrder().size() == 3);

    // Back/Forward passes over a workspace that moved to another window:
    // the main window's history has first's chat, then second's.
    const auto waitFor = [&](auto condition) {
        const double end = app->nowMs() + 5000;
        while (!condition() && app->nowMs() < end)
            app->pump(2);
        return condition();
    };
    REQUIRE(waitFor([&] { return ctx.store().findConversation("C1") != model::kNoConv; }));
    sh.open(ctx.store().findConversation("C1"));
    accounts.switchTo(second);
    REQUIRE(waitFor([&] { return ctx.store().findConversation("C1") != model::kNoConv; }));
    sh.open(ctx.store().findConversation("C1"));
    CHECK_STR(ctx.store().workspaceId, ids[1]);
    accounts.moveWorkspace(first, -1);
    CHECK_FALSE(sh.navigateHistory(true)); // nothing of the main window's own before it
    CHECK_STR(ctx.store().workspaceId, ids[1]);
    accounts.closeWindow(1);
    for (int i = 0; i < 5 && destroyed < 3; ++i)
        app->pump(2);

    accounts.signOut(third);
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
