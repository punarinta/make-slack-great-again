// The app shell: our own title bar, the workspace rail, the sidebar, the
// conversation header with its tabs, the message area (the messages screens'
// MessageList once linked; a simple stand-in until then), the composer, the
// thread panel on a resizable splitter, and the OS integration — tray icon,
// notifications, the launcher badge, single-instance activation.
//
// Implements the navigation half of screens::Context (openConversation,
// openThread, closeThread, openUrl).
#pragma once

#include "screens/common/context.h"
#include "screens/shell/alert_window.h"
#include "screens/shell/avatars.h"
#include "screens/shell/composer.h"
#include "screens/shell/nav_history.h"
#include "screens/shell/settings.h"
#include "screens/shell/sidebar.h"
#include "screens/shell/swipe_nav.h"
#include "ui/form_factor.h"
#include "ui/ui.h"

#include "prim/fn.h"
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace claude {
class Links;
}
namespace settings {
class SettingsDialog;
}
namespace update {
class Updater;
}
namespace app_i18n {
class Downloader;
}

namespace shell {

class CanvasPage;
class FilesPage;
class ConvHeader;
class OverviewPage;
class TeammatePage;
class SavedPage;
class ActivityPage;
class ScheduledPage;
class ThreadsPage;
class ConvTabs;
class HuddleBanner;
class Menus;
class MessageSearch;
class ProfileCards;
class QuickSwitcher;
class ThreadArea;
class TypingIndicator;
class WorkspaceStack;

class Shell {
public:
    Shell(
        screens::Context &ctx,
        ui::Window       &win,
        Settings         &settings,
        std::string       settingsPath,
        std::string       notifyPath = {},
        // (Multi-window) another window's shell: the main window's, which
        // keeps the app-wide work (see primary()), the one Settings window
        // and the decoded pictures every window shares. Outlives this one.
        Shell            *mainShell  = nullptr
    );
    ~Shell();

    // The open workspace is signed out and shown from its cache: a banner
    // with "Reconnect", locked composers.
    void             setWorkspaceNeedsSignIn(bool on);
    bool             workspaceNeedsSignIn() const { return _workspaceNeedsSignIn; }
    prim::Fn<void()> onReconnectWorkspace;

    // Signed in to a workspace (the default), or not: then the rail shows no
    // workspace and the "Log in to workspace" page replaces the
    // sidebar and the conversation.
    void                                  setSignedIn(bool on);
    bool                                  signedIn() const { return _signedIn; }
    // The rail's "+" and "Log in to workspace";
    // `anchor` is where the service menu opens (window coordinates).
    prim::Fn<void(ui::PointF anchor)>     onAddWorkspace;
    // The services Add workspace offers (the accounts controller's ids), and
    // one chosen from the macOS app menu's Add workspace submenu.
    prim::Fn<std::vector<ui::MenuItem>()> addChoices;
    prim::Fn<void(int id)>                onAddService;
    // The workspace's name, icon or URL changed (signed in, switched): the
    // rail tile, the tray menu and the header follow.
    void                                  workspaceChanged();
    // The rail: every signed-in workspace, in the
    // saved order, and the one the Store holds ("" when signed out). The
    // active tile shows the Store's name and icon; the others these.
    struct Workspace {
        std::string key; // "service:id"
        std::string id;  // the record's id (its own icon file is keyed by it)
        std::string name;
        std::string icon; // a local picture ("" = the letter)
        bool        muted     = false;
        bool        elsewhere = false; // in another window: not on this rail
    };
    void                          setWorkspaces(std::vector<Workspace> list, std::string activeKey);
    const std::vector<Workspace> &workspaces() const { return _workspaces; }
    // The rail's order (a drag may have changed it), top to bottom.
    std::vector<std::string>      railOrder() const;
    ui::View                     *workspaceTile(const std::string &key) const; // tests
    int workspaceDot(const std::string &key) const; // tests: its tile's dot (0, 1 blue, 2 red)
    // A click on a tile or its tray item, and a drop that reordered the rail.
    prim::Fn<void(const std::string &key)>               onSwitchWorkspace;
    prim::Fn<void(const std::vector<std::string> &keys)> onReorderWorkspaces;

    // ── Multi-window (EXPERIMENTAL POC) ──
    // The main window's shell does the app-wide work: the tray, the badge,
    // notifications, the macOS menu bar, the saved window size. Another
    // window's shows its own workspaces and nothing more.
    bool                                                        primary() const { return _primary; }
    // Another window's shell holding `key`'s workspace (null: this one's):
    // a notification's click or a quick-switcher pick goes on there.
    prim::Fn<Shell *(const std::string &key)>                   windowFor;
    // Another window shows `conv` of `st` and is being read: no
    // notification for it, as for this window's own.
    prim::Fn<bool(const model::Store &st, model::ConvRef conv)> readingElsewhere;
    bool readingNow(const model::Store &st, model::ConvRef conv) const; // this window
    // The window `key`'s workspace is in (0: the main one) and every other
    // window with its label: the rail menu's "Move to window".
    prim::Fn<uint32_t(const std::string &key)>                windowOf;
    prim::Fn<std::vector<std::pair<uint32_t, std::string>>()> windowList;
    // The main window's state is about to be saved (on quit, on hiding to
    // the tray): the other windows' places go into the settings too.
    prim::Fn<void()>                                          beforeSave;
    // Settings applied here: the other windows apply them too.
    prim::Fn<void()>                                          onSettingsApplied;
    // (Multi-window) the window the app menu's in-window actions (Keyboard
    // shortcuts, Add workspace) go to: the focused one, else the one focused
    // last. Unset: this one.
    prim::Fn<Shell *()>                                       menuTarget;
    uint64_t         focusedAt() const { return _focusedAt; } // order of focusing
    // `conv` of `key`'s workspace, in this window (switching to it first).
    void             openIn(const std::string &key, model::ConvRef conv);
    // Settings → System → Slack connection (the accounts controller's).
    prim::Fn<void()> onImportSlackSession, onConvertToSession;
    prim::Fn<int()>  oauthSlackWorkspaces;
    // Settings → System → Claude Code → "Runs on" (the accounts controller's;
    // see SettingsDialog::Hooks).
    prim::Fn<bool(std::string *destination, std::string *msga)>             claudeHost;
    prim::Fn<void(const std::string &destination, const std::string &msga)> setClaudeHost;
    // Every running workspace: the accounts
    // controller attaches each signed-in workspace's Store and Backend while
    // it runs, open or in the background. Its new messages notify (the title
    // says which workspace when it isn't the open one), its unread state
    // shows on its rail tile and counts toward the tray and launcher badge,
    // and the quick switcher, the forward dialog and the workspace menu
    // reach it. With none attached (the demo, tests) the open Store counts
    // alone.
    void attachWorkspace(const std::string &key, model::Store &store, model::Backend &backend);
    void detachWorkspace(const std::string &key);
    // After its first load: from then on its new messages notify.
    void setWorkspaceLive(const std::string &key, bool live);
    struct LiveWorkspace {
        std::string     key, name, icon; // the rail's name and picture
        model::Store   *store   = nullptr;
        model::Backend *backend = nullptr;
    };
    // The attached workspaces in the rail's order.
    std::vector<LiveWorkspace> liveWorkspaces() const;
    // A message reminder went off in workspace `key` (Backend::onReminderDue).
    void                       notifyReminderDue(
        const std::string &key, model::Store &store, model::ConvRef conv, model::Ts ts
    );
    // "Session expired", when the window is hidden.
    void notifySessionExpired(const std::string &workspace);
    // Workspace `key`'s slash commands changed (Backend::onCommandsChanged):
    // a "/" list open in its composers follows.
    void commandsChanged(const std::string &key);
    // A message workspace `key` never sent (Backend::onUnsent): back in the
    // composer showing (conv, thread) — in front of what's typed there since,
    // its files attached again — or else in front of that draft.
    void giveBackUnsent(
        const std::string              &key,
        const model::Store             &store,
        model::ConvRef                  conv,
        model::Ts                       thread,
        const std::string              &text,
        const std::vector<std::string> &files
    );
    // The error banner: a message no call waits for (a queued Claude Code
    // message that never went out), shown for a few seconds or until closed.
    void               showError(const std::string &message);
    void               hideError();                                 // its close button
    ui::Label         *errorBanner() const { return _errorBanner; } // tests
    // tests: the title strip shows (not on a single surface, PEOS)
    bool               titleStripShown() const { return titleBarHeight() > 0; }
    // The parallel-usage banner: the same app keys run on another device and
    // keep interrupting the realtime connection. Stays until closed.
    void               showParallelUsage();
    ui::View          *parallelUsageBanner() const { return _parallelBanner; } // tests
    plat::Tray        *tray() const { return _tray.get(); }                    // tests
    const gfx::Bitmap *customTrayPicture() const { return _trayImage.get(); }  // tests

    // Navigation (also wired into the Context).
    void           open(model::ConvRef conv);
    // A channel opened, joined first when I'm not in it (an error shown
    // when that fails).
    void           openJoining(model::ConvRef conv);
    void           focusPane(bool back); // Tab, Shift+Tab
    void           openThread(model::ConvRef conv, model::Ts root);
    void           closeThread();
    // Before the Store is cleared for another workspace (Accounts::activate):
    // the open chat, thread and teammate page are left (drafts stashed), so
    // nothing points into the old data. The back/forward history stays: it
    // crosses workspaces.
    void           leaveWorkspace();
    // A signed-out workspace: its history entries go.
    void           purgeHistory(const std::string &key);
    // ...and its sidebar sections' sorts and collapsed state (signing in
    // again starts afresh).
    void           forgetSidebarPrefs(const std::string &key);
    model::ConvRef current() const { return _current; }
    bool           threadOpen() const;
    void           showQuickSwitcher();
    // Back/forward through the conversations opened (NavBack/NavForward),
    // switching workspaces where an entry is another's; false when there is
    // nowhere to go.
    bool           navigateHistory(bool back);
    // CloseFrontmost: the top dialog, else Settings, else the window.
    void           closeFrontmost();
    // SearchMessages and the header's search button: toggle the search
    // overlay over the message area.
    void           openSearch();
    MessageSearch *messageSearch() const { return _search; }
    QuickSwitcher *quickSwitcher() const { return _switcher; }
    void           showCanvas(bool on); // the header's tabs
    void           lookUpCanvas(model::ConvRef conv);
    CanvasPage    &canvasPage() const { return *_canvas; }
    // The profile card; beside `anchor` (window rect of the avatar/name)
    // when given, else centred near the top.
    void           showProfile(model::UserRef u, ui::RectF anchor = {});
    // The rename dialog: a local name for a group DM (or agent session).
    void           renameConversation(model::ConvRef c);
    // "Find a channel" on its Channels (0) or
    // People (1) tab — a channel opens (joined first), a person's DM opens.
    void           openBrowseDialog(int tab);
    // "Create a channel": the two-step dialog, then the backend creates it.
    void           openCreateChannel();

    // The header's tabs: ConvTabs::kMessages, kCanvas or kFiles.
    void                                showTab(int tab);
    FilesPage                          &filesPage() const { return *_files; }
    // The open conversation's bookmarks as last read (the Bookmarks tab),
    // asked for again when it opens and they are older than 5 minutes.
    const std::vector<model::Bookmark> &bookmarks() const;
    void                                lookUpBookmarks(model::ConvRef conv);
    // The Bookmarks tab's menu: one item per link bookmark (the workflows
    // have their own tab); a pick opens it.
    std::vector<ui::MenuItem>           bookmarkItems() const;
    void                                openBookmark(size_t i);
    void                                showBookmarksMenu();

    // ── Workflows (Capabilities::workflows) ──
    // The open conversation's workflows: the featured ones
    // (Conversation::featuredWorkflows), then the bookmarked ones not
    // featured too, each with its title as Slack has it now when looked up.
    struct ConvWorkflows {
        std::vector<model::WorkflowLink> featured, bookmarked;
        bool empty() const { return featured.empty() && bookmarked.empty(); }
    };
    ConvWorkflows             conversationWorkflows() const;
    // The Workflows tab's menu: a "Featured" and a "Bookmarked" part; a pick
    // starts that workflow.
    std::vector<ui::MenuItem> workflowItems() const;
    void                      showWorkflowsMenu();
    // Starts a workflow from the open conversation: its form (if it has one)
    // opens as a dialog; a failure goes on the error banner. One at a time.
    void                      startWorkflow(const std::string &trigger);
    bool                      workflowStarting() const { return _workflowStarting; }

    // ── Agent thread links (shell_links.cpp) ──
    // The accounts controller's links (null: none, the default): the
    // message toolbar's robot, the message menu's items, the session
    // picker, the thread panel's chip — all of it shows only while set.
    void setAgentLinks(claude::Links *links);

    // ── Agent workspace: sessions and the team (shell_agents.cpp) ──
    void openSessionFinder();
    // The directory picker, then a new session there (opened, composer focused).
    void startAgentSession(bool skipPermissionChecks);
    // The teammate's page in the content area; its composer starts a session.
    void openTeammate(const std::string &role);
    // A message forwarded to a teammate: its page,
    // `text` (mrkdwn) after what was typed there and the files added — the
    // user picks the folder and sends.
    void prefillTeammate(const std::string &role, std::string text, std::vector<std::string> paths);
    bool teammateOpen() const;
    TeammatePage *teammatePage() const { return _teammatePage; }
    void          editTeammate(const std::string &role); // "" adds one
    void          restoreTeammate(const std::string &role);
    void          removeTeammate(const std::string &role);

    // The sidebar's entries over the sections, each an overview page in the
    // content area in the conversation's place, no composer, refilled on
    // every open: Threads (the followed threads; the cards have their own
    // reply boxes), Saved messages (the saved list as cards), Scheduled
    // messages (what waits to be posted, as cards).
    using Page = Sidebar::Nav;
    void           showPage(Page p);
    bool           pageOpen(Page p) const;
    ActivityPage  *activityPage() const { return _activityPage; }
    ThreadsPage   *threadsPage() const { return _threadsPage; }
    SavedPage     *savedPage() const { return _savedPage; }
    ScheduledPage *scheduledPage() const { return _scheduledPage; }
    // The conversation, then the message (inside
    // its thread when `thread` is its root), scrolled to and flashed.
    void           jumpToMessage(model::ConvRef conv, model::Ts ts, model::Ts thread);
    // NotificationActivated handling, also reachable via main.cpp's
    // single-instance hand-off (another process received the click).
    void           activateNotification(
        uint64_t id, const std::string &action = {}, const std::string &token = {}
    );

    // The Settings dialog (the rail's gear, the tray menu); a second call
    // while it is open does nothing.
    void                      openSettings();
    // …on its AI assistance page (the Summarize notice's "Open settings").
    void                      openAiSettings();
    settings::SettingsDialog *settingsDialog() const { return _settingsDlg; }
    ui::Window               *alertWindow() const { return _alert.window(); } // app-wide notices
    // (Multi-window) an app-wide notice in a window of its own (an update
    // ready, failed): over the window in use, else mid-screen. `act` null:
    // just OK; else Later and `action`, which runs it.
    void        showAlert(const std::string &text, const std::string &action, prim::Fn<void()> act);
    // Settings opens in a window of its own (macOS: main sets it) instead
    // of over the main window, which stays in use meanwhile. Set before the
    // first openSettings().
    bool        settingsInWindow = false;
    ui::Window *settingsWindow() const { return _settingsWin.get(); } // tests

    // Starts notifying about incoming messages (after the initial load); also
    // ends the first-load state (waiting()).
    void setLive(bool on);
    void setWorkspaceConnectionLost(bool lost);
    // The first workspace load with nothing cached: the conversation
    // column hidden and the message area's loading ring (with its hints)
    // until the conversations arrive. On while signed in with none yet.
    bool waiting() const { return _waiting; }
    // A link opened inside msga when a workspace can (link clicks, the URL
    // handler, the tray): one a workspace resolves itself (openServiceLink),
    // else a Slack one (openSlackLink). False leaves it to the browser.
    bool openLink(const std::string &url);
    // A Slack deep link or permalink.
    bool openSlackLink(const std::string &url);
#ifdef MSGA_MULTIBACKEND
    // A link one of the workspaces resolves itself (Mattermost): true when
    // one took it (opened once resolved, or an error shown).
    bool openServiceLink(const std::string &url);
#endif
    // App-level plat events: tray, notification clicks, second instances.
    void handleAppEvent(const plat::Event &e);

    Sidebar                    &sidebar() { return *_sidebar; }
    HuddleBanner               *huddleBanner() const { return _huddleBanner; }
    Composer                   &composer() { return *_composer; }
    Composer                   *threadComposer();
    // The thread panel (the messages screens' ThreadPanel), null without them.
    ui::View                   *threadPanel() const;
    // The message list (the messages screens' MessageList), null without them.
    ui::View                   *messagesView() const { return _messages; }
    // The workspace rail.
    ui::View                   *rail() const { return _rail; }
    ConvHeader                 &header() { return *_header; }
    ConvTabs                   &tabs() { return *_tabs; }
    TypingIndicator            &typing() { return *_typing; }
    DraftStash                 &drafts() { return _drafts; }
    Avatars                    &avatars() { return _avatars; }
    Menus                      &menus() { return *_menus; } // the context menus (context_menus.h)
    ProfileCards               &profiles() { return *_profiles; }
    // The arrow badge a swipe that navigated flashes over the chat.
    const SwipeIndicator       &swipeBadge() const { return *_swipeBadge; }
    // Window-chrome hit test for Decorations::Custom (logical window coords).
    plat::HitArea               hitTest(plat::Point p) const;
    // Everything worth saving happens on close: geometry + stashed drafts,
    // the settings written at once (now, on quit) or on a worker (a hide
    // to the tray: no fsync on the UI thread).
    void                        saveState(bool now = true);
    // Issue #45: a window the work area can't hold
    // shrinks to it (its minimum first) and one hanging off it is pulled
    // back; a window that fits is left alone. At start, on every show and
    // whenever monitors come, go or change, or the window moves to another.
    void                        fitToScreen();
    // The minimum size before a small screen lowers it.
    static constexpr plat::Size kMinWindowSize =
        ui::kMobile ? plat::Size{320, 480} : plat::Size{800, 600};
    // The window's close: hides to the tray when that is on and a tray host
    // shows our icon; false = nothing hidden, the caller quits.
    bool hideToTray();
    // The title bar's minimize: to the tray with Settings → Minimize to tray.
    void minimize();
    // Applies the settings the shell and the screens read (time format,
    // Ctrl+Enter, link previews, animations, cache bound, tray icon); called
    // at start and after every Settings change.
    void applySettings();
    // The settings to _settingsPath a moment after the first change, off the
    // UI thread (a burst of changes is one write; a warning when it fails).
    // saveState writes what is still waiting at once.
    void saveSettingsSoon();

    // Starts hidden in the tray (Settings → Start in tray, --start-minimized),
    // the window created unshown; `maximized` applies when it is first shown.
    // A tray host that appears late (a login session's panel) is waited for
    // up to waitMs; with none by then the window shows.
    static constexpr std::string_view kStartMinimizedFlag = "--start-minimized";
    // `msga --import-theme '<theme>'`: a custom theme as Settings → Import
    // takes it (theme JSON or Slack's colour list), applied and saved, the
    // mode on screen switched to it; a running msga takes it without showing
    // its window. False for anything else.
    static constexpr std::string_view kImportThemeFlag    = "--import-theme";
    bool                              importTheme(std::string_view text);
    static constexpr int              kTrayWaitMs = 15000;
    void                              startHidden(bool maximized, int waitMs = kTrayWaitMs);

    // Shows and raises the window, un-hiding and un-minimising it (tray
    // clicks, notification clicks, second instances).
    void             restore(const std::string &activationToken = {}, bool inPlace = false);
    // The main window shows: not hidden to the tray, not minimised (where
    // the OS says). Every running backend hears it (Backend::setWindowVisible).
    bool             windowVisible() const { return _windowVisible; }
    // Tray "Quit": saves state, then onQuit.
    void             quit();
    prim::Fn<void()> onQuit;

    // Quit, then the same executable starts again with
    // restartArgs (base::relaunchOnExit) — an applied update, Slack app keys.
    void                     restart();
    std::vector<std::string> restartArgs;
    // The language tables' downloader (main's; null: none). Offers the
    // system language when msga has it but hasn't downloaded it, fetches a
    // language picked in Settings, then offers the restart that shows it.
    void                     setTranslations(app_i18n::Downloader *d);
#ifdef MSGA_SELF_UPDATE
    // The in-app updater (main's; null: none): the alert window, Settings'
    // "Check for updates", a silent check 5 s in.
    void setUpdater(update::Updater *u);
#endif

    // ── The phone interface (shell_mobile.cpp; MSGA_MOBILE builds only) ──
    // Back one step: a popup, the search, the thread, then the channel list;
    // false on the list, where there is nothing left to go back from.
    bool mobileBack();
    bool mobileListShown() const;
    void showPane(bool list); // the channel list, or the conversation / page

private:
    void buildMobile();
    void syncPanes();
    void syncThreadChrome();
#ifdef MSGA_MOBILE
    bool _paneList = true;
#endif
    void        openSlackFile(const std::string &id, bool share);
    // Holds p as _forward until it closes (detachWorkspace closes it).
    void        trackForward(ui::Popup *p);
    std::string _pendingSlackLink;
    void        cancelMessageJump();
    uint64_t    _messageJump = 0;
#ifdef MSGA_MULTIBACKEND
    uint64_t _serviceLink = 0; // openServiceLink: the newest link resolving
#endif
#ifdef MSGA_HAVE_MESSAGES
    void revealThreadMessage(model::ConvRef conv, model::Ts ts, model::Ts root);
    // The open channel paged back to `ts`, centred and flashed: the last
    // few history pages first; still missing with older history left, a
    // dialog (`title`, `question` with %1 = messages searched) asks before
    // paging on to the channel's start. `missing(asked)` runs when it isn't
    // found: the start reached (asked: after the dialog), or `ts` inside
    // what's loaded. Another conversation or a newer jump drops it.
    void pageBackTo(
        model::ConvRef       conv,
        model::Ts            ts,
        std::string          title,
        std::string          question,
        prim::Fn<void(bool)> missing
    );
    // The open channel at a Threads card's thread root (pageBackTo).
    void jumpToThreadRoot(model::ConvRef conv, model::Ts root);
#endif
    void        openSettingsAt(uint8_t page); // a settings::SettingsDialog::Page
    // Settings on that page: an open one turns to it (and comes forward).
    void        openSettingsPage(uint8_t page);
    void        buildTitleBar(ui::View *parent);
    void        buildRail(ui::View *parent);
    void        buildMain(ui::View *parent, bool flushEdges);
    void        showMessageArea(); // out of a full-width thread panel
    void        closeThreadOnEscape();
    void        pressTool(int tool); // Ctrl+Shift+A, Ctrl+Shift+B
    bool        offerAgentSetup();   // …the latter with no agent to ask
    bool        offerSaving();       // …the former where messages can't be saved
    void        offerSettings(const char *title, const char *text, uint8_t page);
    void        addWorkspace(ui::PointF anchor);
    void        togglePin();  // "Pin window on top"
    void        syncChrome(); // the OS-drawn chrome follows the app theme
    // macOS full screen: no title bar strip; the conversation header moves
    // over the right pane, so the rail and the sidebar reach the top.
    void        syncFullScreenChrome();
    float       titleBarHeight() const; // 0 while the strip is hidden
    void        updateTitleButtons();
    void        updateHeader();
    void        applyScheduleSend();
    void        updateHuddleBanner();
    std::string workspaceIconPath() const;
    void        refreshWorkspaceIcon();
    void        setWaiting(bool on);
    void        updateAttention(); // badge count, tray dot, rail dots
    void        attentionSoon();   // a background workspace's counts changed
    void        onChange(const model::Change &ch);
    void        onWorkspaceChange(const std::string &key, const model::Change &ch);
    // New messages in `st` (`key`'s, "" = the open Store unattached): the
    // ones someone else posted that the settings want announced.
    // New messages, huddles, reminders (shell_notify.cpp).
    void        messagesArrived(model::Store &st, const std::string &key, const model::Change &ch);
    void        maybeNotify(
        model::Store         &st,
        const std::string    &key,
        model::ConvRef        conv,
        const model::Message &m,
        bool                  allowDefer
    );
    void notifyWhenUsersResolve(
        model::Store                   *st,
        const std::string              &key,
        model::ConvRef                  conv,
        std::shared_ptr<model::Message> m,
        std::vector<model::UserRef>     pending,
        int                             tries
    );
    void            huddleChanged(model::Store &st, const std::string &key, model::ConvRef conv);
    model::Backend &backendFor(const model::Store &st);
    bool            storeAlive(const model::Store *st) const; // open or attached
    // The Store of a workspace key: nullptr once it is gone (a draft of one is
    // then gone too).
    model::Store   *storeFor(const std::string &key) const;
    std::string     teamTitle(const model::Store &st, const std::string &key, std::string title);
    // The first of `paths` with a picture, for an OS notification, to `fn`:
    // at once when decoded already (or there is none to wait for), else once
    // the worker has decoded it.
    void        notificationImage(std::vector<std::string> paths, prim::Fn<void(plat::Image)> fn);
    std::string workspaceIconFor(const model::Store &st) const;
    uint64_t    post(const plat::Notification &n);
    model::NotifyLevel defaultLevel() const; // Settings → Notifications: All or Mentions
    model::NotifyLevel effectiveLevel(const model::Conversation &c) const;

    struct Notified;
    // `n` with the first of `pics` there is, timed out and silent (the
    // chosen sound is played here), its click opening `where`.
    void postNotification(plat::Notification n, std::vector<std::string> pics, Notified where);
    // A notification's target, opened in this window (`token` raises it).
    void openTarget(const Notified &to, const std::string &token);
    // A Meta (the read cursor) or ThreadRead from workspace `key`'s Store:
    // the message notifications it read up to leave the OS's notification
    // centre (issue #151).
    void withdrawRead(const model::Store &st, const std::string &key, const model::Change &ch);

    struct Running; // an attached workspace
    Running   *findRunning(const std::string &key);
    // Every running workspace's backend, else (none attached) the slot's own.
    void       eachBackend(prim::FnRef<void(model::Backend &)> fn);
    void       refreshTrayIcon(int mentions, bool unread);
    void       rebuildTrayMenu();
    void       resetWindowGeometry();
    uint64_t   _fitMonitor = 0; // the monitor the window was last fitted on
    ui::Popup *topDialog() const;
    bool       removeIdleSession(const ui::Event &e); // the window's key filter
    bool       moveInSidebar(const ui::Event &e);     // the key filter too
    void       typeIntoComposer(const ui::Event &e);  // the key filter too
    bool       navInput(const plat::Event &e);        // the window's input filter
    // A workspace's tray item is kTrayWorkspace + its index on the rail.
    enum : uint32_t { kTraySettings = 1, kTrayResetSize, kTrayQuit, kTrayWorkspace = 100 };
    // The macOS menu bar's own items: the app menu's, View → Font size
    // (kAppMenuFontSize + Settings::fontSize), then Help's.
    enum : uint32_t {
        kAppMenuAddWorkspace = 1,
        kAppMenuFontSize     = 10,
        kAppMenuShortcuts    = 20,
        kAppMenuCheckUpdates,
        kAppMenuWebsite,
        kAppMenuAddService = 100, // + the service's id (addChoices)
    };
    void       rebuildAppMenu();      // Add workspace: a submenu of the services
    void       rebuildMenuBar();      // View → Font size (its tick on the current size), Help
    void       showShortcutsDialog(); // Help → Keyboard shortcuts
    ui::Popup *_shortcutsDlg = nullptr;
#ifdef MSGA_SELF_UPDATE
    void checkForUpdates(); // Help → Check for updates: Settings' System page shows it
#endif
    void          setFontSize(int size); // from the menu: applied, saved and shown at once
    void          showWorkspaceMenu(const std::string &key, ui::PointF at);
    // Switch to the i-th workspace on the rail (0-based), as Cmd/Ctrl+1..9 do;
    // a no-op when the rail has no such tile or it is already open, and
    // under a dialog or Settings.
    void          switchToWorkspaceIndex(size_t i);
    void          refreshRail(); // the tiles' names, icons and active state
    // Settings::showRail, the rail forced on while the sidebar is hidden.
    void          updateRailVisible();
    bool          hideWindow();            // to the tray, while a tray host shows our icon
    void          waitForTray(int leftMs); // startHidden's: shows the window if none comes
    // The open chat is on screen and the window focused
    // (not hidden, minimized or in the background); updateReading tells the
    // message list and the thread panel's.
    bool          reading() const;
    void          updateReading();
    // Agent workspace (shell_agents.cpp): the teammate page's wiring, leaving
    // it (its draft kept), its composer's lock, sending to it.
    void          buildTeammatePage(ui::View *stack);
    void          buildThreadsPage(ui::View *stack);
    void          buildSavedPage(ui::View *stack);
    void          buildActivityPage(ui::View *stack);
    void          buildScheduledPage(ui::View *stack);
    // What the overview pages and the teammate page take away: the
    // conversation's chrome and, unless kept (the teammate page writes to
    // the teammate), the composer; its draft is stashed.
    void          leaveConversationChrome(bool keepComposer);
    OverviewPage *pageView(Page p) const; // null: not built
    void          leavePage(Page p);
    void          leavePages();               // whichever overview page is open
    void          setupComposer(Composer &c); // the avatars, GIF key and tips every composer gets
    void          leaveTeammate();
    void          refreshTeammates();
    void          applyTeammateComposer();
    bool          startSessionWithTeammate();
    void          saveSettingsNow(); // what saveSettingsSoon has waiting, written at once
    // The same without the wait on the UI thread: asked for now, written
    // on a worker (in order with every other settings write).
    void          saveSettingsAsync();
    // _notified across restarts (_notifyPath), loaded once in the constructor.
    // Saved debounced and on a worker like settings (saveSettingsSoon), or at
    // once on this thread when quitting. Older than a month or beyond the
    // newest 500 entries are dropped, in memory and in the file.
    void          loadNotified();
    void          pruneNotified();
    std::string   notifiedFileText(); // prunes first
    void          saveNotifiedSoon();
    void          saveNotifiedNow();
    // The id for the next plat::App::notify() call: persisted (same file as
    // _notified) so it's never reused across a restart -- a backend only
    // knows about requests from its own run, so we own uniqueness instead.
    uint64_t      nextNotifyId();
    void showSampleNotification(plat::Notification n, prim::Fn<void(const std::string &)> result);
    void sampleNotificationReady(const plat::Notification &n); // its picture is there
#ifdef MSGA_SELF_UPDATE
    void applyUpdate(); // the update bar's button
#endif
    void storeVisited(); // the sidebar's visit stamps into _settings
    // The open workspace's section sorts and collapsed sections: from
    // _settings into the sidebar, and back when the section menu or a header
    // click changed them.
    void loadSorts();
    void storeSorts();
    void loadCollapsed();
    void storeCollapsed();

    // A conversation-made callback (openDm, ...) that opens it: not after a
    // failure (kNoConv) or once the Shell is gone.
    prim::Fn<void(model::ConvRef)> opener();

    // Claude Code UI for agent sessions: the
    // composer's lock and suggestion, slash commands that msga runs itself,
    // the footer's zen toggle, the thread panel's "Open as session".
    void applyComposerAccess();
    void applyThreadAccess();
    void runCommand(
        model::ConvRef conv, model::Ts thread, const std::string &name, const std::string &args
    );
    // A workflow's or a service command's form, if it opened one (closed at
    // once if another workspace is current by the time it arrives).
    void                        showForm(model::Backend *be, model::Form form);
    void                        wireAgentUi();
    // Agent thread links (shell_links.cpp).
    screens::Context::AgentLink agentLink(model::ConvRef conv, const model::Message &m) const;
    void                        agentLinkAction(
        model::ConvRef                    conv,
        model::Ts                         ts,
        screens::Context::AgentLinkAction a,
        const std::string                &quote
    );
    bool                     sessionsAskable() const;
    void                     agentLinksChanged();
    // The workspace whose Store is `st` comes on screen (switched to when
    // it isn't); true once its Store is the open one.
    bool                     showWorkspaceOf(const model::Store *st);
    // Context::quickReactions: only emoji the open workspace has (another
    // workspace's custom one would fail), and the most used keep their
    // places as their order changes.
    std::vector<std::string> quickReactions();

    claude::Links *_links = nullptr;

    screens::Context &_ctx;
    ui::Window       &_win;
    Settings         &_settings;
    std::string       _settingsPath;
    std::string       _notifyPath; // _notified's file, empty = don't persist (tests, no app dir)
    // The main window's shell decodes for every window: one cache, not one
    // per window. _others: the windows it repaints when pictures land.
    std::unique_ptr<Avatars> _ownAvatars;
    Avatars                 &_avatars;
    Shell                   *_main = nullptr; // another window's: the main one
    std::vector<Shell *>     _others;         // the main one's: the other windows' shells
    DraftStash               _drafts;

    Sidebar               *_sidebar  = nullptr;
    Composer              *_composer = nullptr;
    ui::View              *_titleBar = nullptr, *_rail = nullptr;
    float                  _titleBarH  = 0;       // buildTitleBar
    ui::Label             *_titleLabel = nullptr; // macOS: the workspace, without a header
    WorkspaceStack        *_wsStack    = nullptr;
    std::vector<Workspace> _workspaces;
    std::string            _activeKey;
    bool                   _haveWorkspaces = false; // setWorkspaces was called
    bool                   _primary        = true;  // the main window's (see primary())
    uint64_t               _focusedAt      = 0;     // when this window was last focused (focusedAt)
    ui::View              *_listHandle = nullptr, *_signedOut = nullptr, *_addBtn = nullptr;
    bool                   _signedIn = true, _workspaceNeedsSignIn = false;

    // The workspace whose collapsed sections the sidebar holds: they are
    // stored under it, and loaded again only for another one.
    std::optional<std::string> _collapsedFor;

    ui::Button    *_pinBtn = nullptr, *_minBtn = nullptr, *_maxBtn = nullptr, *_closeBtn = nullptr;
    ui::Clickable *_prefsBtn                = nullptr;
    ConvHeader    *_header                  = nullptr;
    ConvTabs      *_tabs                    = nullptr;
    HuddleBanner  *_huddleBanner            = nullptr;
    TypingIndicator              *_typing   = nullptr;
    ui::View                     *_messages = nullptr, *_mainPane = nullptr;
    CanvasPage                   *_canvas   = nullptr;
    FilesPage                    *_files    = nullptr;
    ui::View                     *_welcome  = nullptr; // the shortcuts panel (no conversation open)
    ui::View                     *_splitter = nullptr;
    ThreadArea                   *_thread   = nullptr;
    QuickSwitcher                *_switcher = nullptr;
    MessageSearch                *_search   = nullptr;
    std::unique_ptr<Menus>        _menus;
    std::unique_ptr<ProfileCards> _profiles;

    // Bookmarks by "<workspace id>/<conversation id>", with when they were read.
    struct BookmarkList {
        std::vector<model::Bookmark> items;
        int64_t                      at = 0; // epoch secs
    };
    std::unordered_map<std::string, BookmarkList>        _bookmarks;
    // Workflow titles as Slack has them now, by "<workspace id>/<trigger>"
    // (a bookmark keeps the title it was made with).
    std::unordered_map<std::string, model::WorkflowLink> _workflowInfo;
    bool                                                 _workflowStarting = false;
    void                  lookUpWorkflowTitles(const std::vector<model::Bookmark> &items);
    std::shared_ptr<char> _life = std::make_shared<char>(0); // expires with the shell
    std::string           bookmarkKey(model::ConvRef conv) const;

    model::ConvRef              _current = model::kNoConv;
    NavHistory                  _nav;
    bool                        _navApplying = false, _navSwitching = false;
    // A back/forward jump into a workspace whose
    // conversations haven't arrived yet; opened when they do.
    NavLocation                 _pendingNav;
    void                        applyPendingNav();
    NavLocation                 here(model::ConvRef conv) const;
    // The open conversation or page as the history's current location: a
    // jump being applied keeps the forward stack, a direct open clears it.
    void                        noteNav(const NavLocation &loc);
    bool                        pageAvailable(Page p) const; // the backend has it
    SwipeNav                    _swipe;
    SwipeIndicator             *_swipeBadge = nullptr;
    model::Store::ObserverId    _observer   = 0;
    bool                        _live       = false;
    bool                        _waiting    = false;
    AppBadge                    _lastBadge{-1}; // none set yet
    int                         _lastTray = -1;
    bool                        _hidden = false, _hiddenMaximized = false;
    plat::TimerId               _trayWaitTimer = 0; // startHidden's wait for a tray host
    std::unique_ptr<plat::Tray> _tray;
    // convId, not a ConvRef: a ConvRef is a transient Store index, dead
    // after a restart reloads the Store. Resolved back on click.
    struct Notified {
        std::string key; // the workspace ("" = the open Store unattached)
        std::string convId;
        model::Ts   root = 0, ts = 0; // a reply's thread; ts: scroll to it (reminders)
        std::string join;             // a huddle's link (its "Join" action)
        int64_t     postedAt = 0;     // base::nowSecs(), set by postNotification -- pruning
        bool        onRead   = false; // a new message's: taken back once read (withdrawRead)
    };
    // Notification id -> where it opens. Persisted to _notifyPath: macOS
    // and Windows keep delivered notifications around across launches, so
    // a click after a restart needs this to still resolve.
    std::unordered_map<uint64_t, Notified> _notified;
    std::unordered_set<std::string>        _notifiedHuddles; // "key\x1Fconv": announced, still live
    // Settings::notifyOnceUntilRead: "key\x1Fconv\x1Froot" -> the message
    // that alerted, and when. Cleared once read (the conversation's lastRead,
    // a thread's ThreadRead) or after kNotifyOnceExpirySecs; not persisted.
    struct Alerted {
        model::Ts ts = 0;
        int64_t   at = 0; // base::nowSecs()
    };
    std::unordered_map<std::string, Alerted> _alertedUnread;
    plat::TimerId                            _notifySaveTimer = 0; // saveNotifiedSoon's
    uint64_t                                 _nextNotifyId    = 1; // nextNotifyId's, persisted
    std::vector<plat::TimerId>               _resolveTimers;       // notifyWhenUsersResolve's
    std::vector<std::unique_ptr<Running>>    _running;
    plat::TimerId                            _attentionTimer = 0;
    ui::Popup                               *_forward        = nullptr; // the open forward dialog

    settings::SettingsDialog *_settingsDlg = nullptr;
    OwnWindow                 _settingsWin{_ctx.app}; // settingsInWindow: the dialog's own
    // (Multi-window) the app-wide notices' window (an update ready, failed):
    // one for the app, the main window's shell owns it.
    AlertWindow               _alert{_ctx.app};
    // The window in use while it is on screen (not in the tray, not
    // minimised): what the app's own windows open over.
    std::optional<plat::Rect> inUseRect();
    void                      openSettingsWindow(settings::SettingsDialog *dlg); // settingsInWindow
    // Settings covers the main window (in it, not in a window of its own).
    bool                      settingsOverWindow() const { return _settingsDlg && !_settingsWin; }
    void                      rebuildMessageViews(); // the rows bake settings and text sizes in
    float                     textScale() const;     // as ui::font applies it
    void                      styleChanged();        // theme or text size: the window's style walk
    float                     _builtTextScale = 1;
    plat::TimerId             _textScaleTimer = 0;
    // What the message views were built with (a change rebuilds them).
    bool                      _builtPreviews = true, _built24h = false, _builtAnimate = true;
    std::string               _builtLanguage; // the date language the rows were built in
    bool                      _builtEmoji = true, _builtLarge = false;
    std::string               _trayImagePath; // the custom tray picture, decoded
    std::vector<std::string>  _quickShown;    // the one-click reactions last shown
    std::shared_ptr<const gfx::Bitmap> _trayImage;
    // While it decodes off the UI thread the tray keeps what it shows; the
    // last state asked for is drawn once the picture is in.
    bool                               _trayDecoding = false, _trayUnread = false;
    int                                _trayMentions  = 0;
    // The teammate page and what was typed to each teammate (the
    // "teammate:<role>" drafts); guards the agent flows' callbacks.
    TeammatePage                      *_teammatePage  = nullptr;
    ActivityPage                      *_activityPage  = nullptr;
    ThreadsPage                       *_threadsPage   = nullptr;
    SavedPage                         *_savedPage     = nullptr;
    ScheduledPage                     *_scheduledPage = nullptr;
    struct TeammateDraft {
        std::string              role, html;
        std::vector<std::string> files;
    };
    std::vector<TeammateDraft> _teammateDrafts;
    std::shared_ptr<int>       _agentAlive       = std::make_shared<int>(0);
    // The error banner (5 s), and what the composer was last given
    // (applyComposerAccess hands changes on only).
    ui::View                  *_errorBar         = nullptr; // the banner: text + close
    ui::View                  *_reconnectBar     = nullptr;
    ui::Label                 *_errorBanner      = nullptr;
    bool                       _ownsBackendError = false; // set ctx.backend.onError
    plat::TimerId              _errorTimer       = 0;
    ui::View                  *_parallelBanner   = nullptr;
    // Real input feeds the presence link (noteActivity), throttled.
    int64_t                    _lastActivityNote = 0;
    void                       noteActivity();
    bool                       _windowVisible = true;
    void                       syncWindowVisible(); // after a hide, show or state change
    std::string                _composerLock, _composerSuggestion;

    // The visit stamps' save (coalesced), the update bar and checker,
    // Settings' sample notification and where its outcome goes.
    plat::TimerId _visitedTimer = 0;
    plat::TimerId _saveTimer    = 0; // saveSettingsSoon's
    // shell_language.cpp: what follows the download of _languageCode.
    enum class LanguageThen : uint8_t { Nothing, OfferRestart, Restart };
    void                  languageChanged();
    void                  languageReady(const std::string &code, bool ok);
    void                  offerLanguageRestart(const std::string &code);
    app_i18n::Downloader *_translations = nullptr;
    std::string           _languageCode;
    LanguageThen          _languageThen = LanguageThen::Nothing;
#ifdef MSGA_SELF_UPDATE
    plat::TimerId    _updateTimer    = 0;
    update::Updater *_updater        = nullptr;
    int              _updateListener = 0;
#endif
    uint64_t                            _sampleNotification = 0;
    prim::Fn<void(const std::string &)> _sampleResult;
};

} // namespace shell
