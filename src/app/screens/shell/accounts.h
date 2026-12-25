// Signing in and out (adding a workspace, connecting Slack or Claude Code,
// importing sessions, signing out, switching): owns the workspace store and
// every signed-in workspace's backend and Store. They all run —
// the open one behind the screens' BackendSlot and StoreSlot, the others
// in the background, still polling, counting unreads and notifying (the
// shell's attachWorkspace). Switching only swaps what the screens show.
#pragma once

#include "app/auth/workspaces.h"
#include "app/model/null_backend.h"
#include "app/slack/credentials.h"
#include "app/slack/session.h"
#include "net/net.h"
#include "screens/common/context.h"
#include "screens/shell/windows_model.h"
#include "ui/ui.h"

#include <cstdint>
#include <list>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include "prim/fn.h"

namespace claude {
class Links;
}
namespace mattermost {
class Session;
}
namespace net {
class Client;
}
namespace slack {
class OAuthFlow;
class SlackBackend;
class SocketMode;
class TokenDeriver;
} // namespace slack
namespace shell {

class Shell;
struct Settings;

class Accounts {
public:
    Accounts(
        screens::Context &ctx,
        Shell            &shell,
        ui::Window       &win,
        Settings         &settings,
        prim::Fn<void()>  saveSettings,
        model::Backend   &none, // the screens' backend while signed out
        net::Client      &client,
        std::string       storePath
    );
    ~Accounts();

    // Opens the active workspace, or the signed-out page.
    void                      start();
    // The rail's "+" / "Log in to workspace": the service menu at `anchor`.
    // (Multi-window) from `from`'s window (null: the main one): the menu
    // and sign-in show there, and what is signed in lands there.
    void                      promptAdd(ui::PointF anchor, Shell *from = nullptr);
    // That menu's choice (an addChoices id) made in `from`'s window.
    void                      addFrom(int id, Shell *from);
    // What that menu offers (ids for add()); the macOS app menu lists them too.
    std::vector<ui::MenuItem> addChoices() const;
    // Sign in to that service. (Multi-window) `to`: the window that asked
    // (0: the main one); its dialogs show there and what is signed in
    // lives there.
    void                      add(int id, uint32_t to = 0);
    // Slack's sign-in (the session-import dialog first).
    void                      connectSlack(uint32_t to = 0);
    // The signed-out banner's "Reconnect" in `from`'s window: the same, there.
    void                      reconnectSlack(Shell *from);
    // The Claude Code workspace: nothing to sign in to — the CLI must be
    // there and logged in.
    void                      connectClaudeCode(uint32_t to = 0);
#ifdef MSGA_MULTIBACKEND
    // A Mattermost server: every team of the account becomes a workspace.
    void connectMattermost(uint32_t to = 0);
#endif
    // OAuth with app keys ("Use app keys (OAuth) instead").
    void loginWithAppKeys(uint32_t to = 0);
    // OAuth callback or HTTPS workspace sign-in handoff from the OS. True if consumed.
    bool handleUrl(std::string_view url);
    // plat's NetworkChanged: the shared Socket Mode socket reconnects when
    // the network comes back.
    void networkChanged(bool online);
    // "Log out from <workspace>": the active one, or `key`'s ("" = active).
    void signOut();
    void signOut(const std::string &key);
    // The rail: a tile clicked, a drag-reorder
    // dropped (saved), a workspace's Mute/Unmute (saved with its record).
    void switchTo(const std::string &key);
    void reorder(const std::vector<std::string> &keys);
    void setMuted(const std::string &key, bool muted);
    // Settings → "Import Slack session…" (the dialog without the OAuth link
    // wired) and "Convert them to session".
    void importSession();
    void convertToSession();
    int  oauthSlackWorkspaces() const;
    // Settings → Claude Code → "Runs on": where the Claude Code workspace's
    // sessions run (false: there's no such workspace) — its SSH destination,
    // "" for this computer. setClaudeHost saves it with the workspace and
    // starts the workspace over there.
    bool claudeHost(std::string *destination, std::string *msga) const;
    void setClaudeHost(const std::string &destination, const std::string &msga);

    // ── Multi-window (EXPERIMENTAL POC) ──
    // Each workspace lives in one window: the main one unless moved
    // (Settings::windowWorkspaces). Another window is main's to make and
    // free: its own Shell (not primary), screens' Context and ui::Window.
    struct Window {
        Shell            *shell = nullptr;
        screens::Context *ctx   = nullptr;
        ui::Window       *win   = nullptr;
    };
    prim::Fn<Window(uint32_t id)> makeWindow;    // null shell: none made
    prim::Fn<void(uint32_t id)>   destroyWindow; // posted, once it holds nothing
    // The rail menu's "Move to window": -1 a new window, 0 the main one,
    // else that window.
    void                          moveWorkspace(const std::string &key, int window);
    // The window `key` is in (0: the main one), and every other window
    // with its label ("Window 1: Acme, Beta"), for that menu.
    uint32_t                      windowOf(const std::string &key) { return home(key).id; }
    std::vector<std::pair<uint32_t, std::string>> windowList();
    void   retitle(); // every window's title says what it holds
    // Another window's close button: its workspaces go back to the main one.
    void   closeWindow(uint32_t id);
    // The shell of the window `key`'s workspace lives in.
    Shell *shellOf(const std::string &key) { return home(key).shell; }

    auth::WorkspaceStore &store() { return _store; }
    // Agent thread links: every running workspace is handed to them (the
    // shell's robot, menus and chips read and drive them).
    claude::Links        &links() { return *_links; }

private:
    struct Running; // a signed-in workspace's backend and Store, open or not
    // A window and the workspace it shows ([0]: the main window).
    struct View {
        uint32_t          id     = 0;
        Shell            *shell  = nullptr;
        screens::Context *ctx    = nullptr;
        ui::Window       *win    = nullptr;
        Running          *active = nullptr; // the one its screens show
        std::string       activeKey;
        std::string       title; // set on its window (retitle sets a new one only)
    };
    // A list: a View& stays valid while windows open and close around it.
    std::list<View>       _views;
    WindowHomes           _homes; // key → window (absent: main)
    View                 &mainView() { return _views.front(); }
    View                 *viewById(uint32_t id);
    View                 *viewOf(const Shell *s); // null: none
    // Window `to`'s ui::Window, else (closed meanwhile, 0) the main one.
    ui::Window           &windowFor(uint32_t to);
    // Saves a signed-in record; a new one lives in window `to` (the one
    // its sign-in came from). Its key.
    std::string           saveNew(auth::WorkspaceRecord rec, uint32_t to);
    // Expires with Accounts: what it posts checks it first.
    std::shared_ptr<char> _life = std::make_shared<char>(0);
    View                 &home(const std::string &key); // the window `key` lives in
    View                 *showing(const Running *r);    // the window showing it
    void                  saveHomes();
    std::string           namesIn(const View &v) const; // "Acme, Beta"
    void                  loadHomes();
    View                 *openWindow(uint32_t id); // a new (empty) window
    void                  dropView(uint32_t id);   // its screens let go; freed later
    std::string           firstIn(const View &v, const std::string &except = {}) const;
    void     leaveView(View &v); // it shows nothing (another, or the signed-out page, next)
    void     showSignedOut(View &v);
    void     updateLoadingConnection(View &v);
    bool     restoreLast(Running &r, View &v);
    void     addSessionWorkspaces(std::vector<slack::Credentials> creds, uint32_t to);
    // The session-import dialog, with its "Use app keys (OAuth)" link or not.
    void     sessionDialog(bool appKeysLink, uint32_t to);
    void     refreshRail(); // the store's workspaces to the shell
    void     activate(const std::string &key);
    // The open workspace's last chat opens again, once its
    // Store lists it; false when it doesn't (yet).
    void     imageAuth(); // RemoteImages' per-URL workspace credentials
    Running *find(const std::string &key) const;
    Running *bySerial(uint64_t serial) const;
    // Starts `key` if it isn't running (its cache, then connect); null when
    // its record can't be opened.
    Running *ensure(const std::string &key);
    // Stops one (the open one leaves the screens first) and forgets it.
    void     drop(Running *r, bool keepCache);
    // Detaches a running workspace and stops its work: timers, requests,
    // its cache (written first with keepCache), its backend.
    void     shutdown(Running &r, bool keepCache);
    // A newly signed-in workspace: saved, made active, (re)started, opened.
    void     adoptRecord(auth::WorkspaceRecord rec, uint32_t to);
    void     restart(const std::string &key); // new credentials: a fresh backend
    void     startNext();                     // the background ones, one at a time
    void     connect(uint64_t serial);
    // The workspace _signinHost names: opened if signed in, else its sign-in
    // is offered — once every Slack workspace still connecting is known.
    void     resolveSignin();
    void     updateLoadingConnection(); // every window
    void     authLost(uint64_t serial, const std::string &error);
    void     fetchIcon(Running &r);
    std::shared_ptr<slack::SocketMode> socketMode(); // null: session mode / no xapp
    void                               migrateNext();
    void migrateDone(std::vector<slack::Credentials> converted, const std::string &error);

    // "Convert them to session": the OAuth workspaces, resolved to their
    // workspace URLs one by one, then their tokens derived from the cookie.
    struct Migration {
        std::string                     cookie, lastError;
        std::vector<slack::Credentials> items;
        size_t                          index = 0;
        std::vector<slack::TeamSession> resolved;
        net::RequestId                  req = 0;
    };
    std::unique_ptr<Migration> _migration;

    screens::Context                     &_ctx;
    Shell                                &_shell;
    ui::Window                           &_win;
    Settings                             &_settings;
    prim::Fn<void()>                      _saveSettings;
    net::Client                          &_client;
    auth::WorkspaceStore                  _store;
    model::Backend                       &_none;  // main's: outlives the shell
    model::Store                         &_blank; // the screens' Store while signed out (main's)
    std::vector<std::unique_ptr<Running>> _running;
    bool                                  _networkOffline = false;
    std::vector<std::string>              _pending; // not started yet (startNext)
    uint64_t                              _serial = 0, _staggerTimer = 0;
    std::unique_ptr<slack::OAuthFlow>     _oauth;
    std::string                           _signinHost; // a sign-in link's, waiting or in the prompt
    ui::Popup                            *_signinPrompt = nullptr;
    std::unique_ptr<slack::TokenDeriver>  _remint;
    std::weak_ptr<slack::SocketMode>      _socketMode; // held by the Slack backends
#ifdef MSGA_MULTIBACKEND
    // A Mattermost account's on each server: its teams share it (one
    // socket, the DMs in every team), held by their backends.
    std::vector<std::weak_ptr<mattermost::Session>> _mattermostSessions;
#endif
    std::unique_ptr<claude::Links> _links;

    // Destroys *p on the next loop turn, as these are often dropped from inside
    // one of their own callbacks, or with this: never after _client, which
    // they still cancel their requests on.
    template <class T>
    void releaseLater(std::unique_ptr<T> &p);
    using Dying                   = std::vector<std::shared_ptr<void>>;
    std::shared_ptr<Dying> _dying = std::make_shared<Dying>();
};

} // namespace shell
