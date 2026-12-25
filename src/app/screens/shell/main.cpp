// msga: the app. Opens the signed-in workspace (screens/shell/accounts.h),
// or the "Log in to workspace" page when there is none.
//
//   msga                  the saved workspace, or the logged-out page
//   msga msga://…         also hands an OAuth callback URL to the sign-in
//   --start-minimized     start hidden in the tray (as Settings → Start in tray)
//   --import-theme '<theme>'
//                         apply a custom theme (JSON or Slack's colour list, as
//                         Settings → Import takes it); a running msga takes it
//                         without showing its window
//   --demo <dir>          the fake workspace in <dir>/fixture.json (only in
//                         builds configured with -DMSGA_DEMO=ON)
//   --demo-tour <file>    with --demo: msga's scripted walkthrough (demo/tour.json)
//   --claude-permission-hook <dir>
//                         Claude Code's permission hook for the sessions msga
//                         starts (app/claude/approvals.h): no window, no app
//   --claude-status "<line>" [--progress <p>]
//                         a Claude Code session's progress report, shown
//                         beside its "thinking" (app/claude/progress.h)
//
// Diagnostics (screenshots, measurements):
//   --theme light|dark   override the saved theme for this run
//   --open <conv id>     open this conversation instead of the fixture's start
//   --thread <text>      then open the thread whose root contains <text>
//   --browse-all         visit every conversation once, then print RSS
//   --soak <rounds>      the leak soak (demo/soak.h, scripts/soak.sh)
//   --exit-after <ms>    quit after that long
//
// Leak hunting (Debug and demo builds): SIGUSR1 prints the memory numbers
// (app/diag/mem_stats.h) and, in an ASan build, runs a LeakSanitizer pass;
// MSGA_MEMSTATS=<seconds> prints them that often.
#include "app/auth/workspaces.h"
#include "app/cache/workspace_cache.h"
#include "app/claude/approvals.h"
#include "app/claude/progress.h"
#include "app/claude/relay_protocol.h"
#include "app/claude/relay_server.h"
#include "app/crash/crash_handler.h"
#include "app/i18n/languages.h"
#include "app/identity.h"
#include "app/llm/service.h"
#include "app/media/audio_player.h"
#include "app/model/null_backend.h"
#ifdef MSGA_SELF_UPDATE
#include "app/update/updater.h"
#endif
#include "base/file.h"
#include "base/host.h"
#include "base/i18n.h"
#include "base/time.h"
#include "base/log.h"
#include "base/process.h"
#include "base/str.h"
#include "gfx/icons_generated.h"
#include "net/net.h"
#include "screens/common/context.h"
#include "screens/common/remote_images.h"
#include "screens/shell/accounts.h"
#include "screens/shell/avatars.h"
#include "screens/shell/context_menus.h"
#include "screens/shell/desktop_entry.h"
#include "screens/shell/settings.h"
#include "screens/shell/shell.h"
#include "screens/shell/signin_dialogs.h"
#include "screens/shell/slack_deep_link.h"
#include "screens/shell/windows_model.h"

#ifdef MSGA_DEMO
#include "app/claude/backend.h"
#include "app/fake/fake_backend.h"
#include "screens/shell/demo/claude_demo.h"
#include "screens/shell/demo/soak.h"
#include "screens/shell/demo/tour.h"
#endif
#ifdef MSGA_DEV_DIAG
#include "app/diag/mem_stats.h"
#endif
#ifdef MSGA_HAVE_MESSAGES
#include "screens/messages/image_cache.h"
#endif
#if defined(MSGA_DEMO) && defined(MSGA_HAVE_MESSAGES)
#include "screens/messages/debug_scroll.h"
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#if defined(MSGA_DEMO) && (defined(MSGA_FREEDESKTOP) || defined(__APPLE__))
#include <cerrno>
#include <csignal>
#include <dirent.h>
#include <ftw.h>
#include <unistd.h>
#endif
#if (defined(__SANITIZE_ADDRESS__) || defined(MSGA_DEV_DIAG)) && !defined(_WIN32) &&               \
    !defined(MSGA_PORT) // a port OS has no signals
#include <csignal>
#include "prim/fn.h"
#endif

namespace {

#if defined(__SANITIZE_ADDRESS__) && !defined(_WIN32) && !defined(MSGA_PORT)
// ASan builds (scripts/run-asan.sh): Ctrl+C / SIGTERM quit the app normally,
// so LeakSanitizer gets to print its report at exit.
volatile std::sig_atomic_t gQuitSignal = 0;
#endif
#if defined(MSGA_DEV_DIAG) && !defined(_WIN32) && !defined(MSGA_PORT)
// SIGUSR1: print the memory numbers (and run a LeakSanitizer pass) now.
volatile std::sig_atomic_t gStatsSignal = 0;
#endif

#ifdef MSGA_DEMO
// Demo mode must never touch the real signed-in state:
// - HOME and the XDG dirs point at a fresh <tmp>/msga-demo-state-<pid>; on
//   macOS so does CFFIXED_USER_HOME, as Foundation takes the home dir (and
//   with it ~/Library/Application Support and ~/Library/Caches) from the user
//   database, not from HOME.
// - Credentials and settings go to the INI file under that XDG_CONFIG_HOME
//   (base::markIsolatedStorage), never the keychain or CFPreferences.
// - Before the platform starts: it reads all of these on first use.
// - Keyed by pid, not a fixed name, so parallel demo runs don't collide.
// - Stale dirs (pid no longer running) are GC'd here, not left to pile up.
#if defined(MSGA_FREEDESKTOP) || defined(__APPLE__)
bool wipeDir(const std::string &dir) {
    return nftw(
               dir.c_str(),
               [](const char *path, const struct stat *, int, struct FTW *) {
                   return ::remove(path);
               },
               16,
               FTW_DEPTH | FTW_PHYS
           ) == 0;
}

// Both isolation runs GC the same way: a prior run's dir whose pid is gone.
void gcStaleDemoState(const std::string &tmp, std::string_view prefix) {
    DIR *d = opendir(tmp.c_str());
    if (!d)
        return;
    while (const dirent *e = readdir(d)) {
        const std::string_view name = e->d_name;
        if (!str::startsWith(name, prefix))
            continue;
        const int pid = std::atoi(std::string(name.substr(prefix.size())).c_str());
        if (pid > 0 && kill(pid, 0) != 0 && errno == ESRCH)
            wipeDir(file::join(tmp, name));
    }
    closedir(d);
}
#endif

bool isolateDemoState(std::string *error) {
#if defined(__EMSCRIPTEN__)
    // The page's file system is in memory: nothing real to touch.
    (void)error;
    base::markIsolatedStorage();
    return true;
#elif !defined(MSGA_FREEDESKTOP) && !defined(__APPLE__)
    *error = "demo mode redirects HOME/XDG_* and is Linux/BSD/macOS-only for now";
    return false;
#else
    const char                *tmpEnv = std::getenv("TMPDIR");
    const std::string          tmp    = tmpEnv && *tmpEnv ? tmpEnv : "/tmp";
    constexpr std::string_view prefix = "msga-demo-state-";
    gcStaleDemoState(tmp, prefix);
    const std::string state = file::join(tmp, str::concat({prefix, str::number(getpid())}));
    if (file::exists(state) && !wipeDir(state)) {
        *error = "cannot wipe " + state;
        return false;
    }
    for (const char *sub : {
             "config",
             "data",
             "cache",
             "state",
#ifdef __APPLE__
             "Library/Application Support",
             "Library/Caches",
#endif
         })
        if (!file::makeDirs(file::join(state, sub))) {
            *error = "cannot create " + file::join(state, sub);
            return false;
        }
    setenv("HOME", state.c_str(), 1);
#ifdef __APPLE__
    setenv("CFFIXED_USER_HOME", state.c_str(), 1);
#endif
    setenv("XDG_CONFIG_HOME", file::join(state, "config").c_str(), 1);
    setenv("XDG_DATA_HOME", file::join(state, "data").c_str(), 1);
    setenv("XDG_CACHE_HOME", file::join(state, "cache").c_str(), 1);
    setenv("XDG_STATE_HOME", file::join(state, "state").c_str(), 1);
    base::markIsolatedStorage();
    return true;
#endif
}

std::string demoInstanceKey() {
#if defined(MSGA_FREEDESKTOP) || defined(__APPLE__)
    return str::concat({identity::instanceKey(), "-demo-", str::number(getpid())});
#else
    return str::concat({identity::instanceKey(), "-demo"});
#endif
}
#endif

// A notification click caught by a second process (macOS), handed to the
// running msga through the single-instance channel: "<flag><id>[:<action>]".
// A flag, never a msga:// URL: a web page can launch us with any URL of the
// registered scheme, but only as that one argument.
constexpr std::string_view kNotificationClickArg = "--notification-click=";

[[maybe_unused]] std::string notificationClickArg(uint64_t id, const std::string &action) {
    std::string s = str::concat({kNotificationClickArg, str::number(int64_t(id))});
    if (!action.empty())
        s += str::concat({":", action});
    return s;
}

bool parseNotificationClick(std::string_view s, uint64_t *id, std::string *action) {
    if (!str::startsWith(s, kNotificationClickArg))
        return false;
    s                = s.substr(kNotificationClickArg.size());
    const size_t sep = s.find(':');
    *id              = std::strtoull(std::string(s.substr(0, sep)).c_str(), nullptr, 10);
    *action = sep == std::string_view::npos ? std::string() : std::string(s.substr(sep + 1));
    return *id != 0;
}

bool linkArg(std::string_view arg) {
    return str::startsWith(arg, "msga://") || shell::isSlackUrl(arg) ||
           !shell::slackSigninWorkspace(arg).empty() ||
           shell::parseSlackDeepLink(arg).kind != shell::SlackDeepLink::Kind::None;
}

} // namespace

#ifdef MSGA_HOST_EXEC
// The sandbox's /tmp is its own, which no host program sees: not the
// browser signing in to Slack (its throwaway profile), not claude reading a
// pasted image or a relay's upload (base/host.h). Temporary files go under
// the app's cache folder instead, whose path is the same on the host.
void useHostVisibleTemp() {
    const char *cache = std::getenv("XDG_CACHE_HOME");
    if (!cache || !*cache)
        return;
    const std::string tmp = file::join(cache, "tmp");
    if (file::makeDirs(tmp))
        setenv("TMPDIR", tmp.c_str(), 1);
}
#endif

int main(int argc, char **argv) {
#ifdef MSGA_HOST_EXEC
    if (identity::flatpak())
        useHostVisibleTemp();
#endif
    if (argc == 3 && argv[1] == claude::kPermissionHookFlag)
        return claude::runPermissionHook(argv[2]);
    if (argc >= 2 && argv[1] == claude::kStatusFlag)
        return claude::runStatusCommand(argc, argv);
    // Headless: serves this machine's Claude Code to an msga elsewhere (over ssh).
    if (argc >= 2 && argv[1] == claude::relay::kFlag)
        return claude::runRelay(argc, argv);
#ifdef MSGA_DEMO
    std::string demo;
#else
    constexpr std::string_view demo; // no demo mode in this build: never set
#endif
    std::string                  theme;
    std::vector<std::string>     urls; // OAuth callbacks and Slack links
    int                          exitAfter = 0;
    int                          exitCode  = 0;
    // These diagnostics act on a workspace, which only the demo provides so
    // far. debugScroll (hidden): scroll torture test with frame verification.
    [[maybe_unused]] std::string openId, threadText;
    [[maybe_unused]] int         debugScroll = 0;
    [[maybe_unused]] int         soakRounds  = 0;
    [[maybe_unused]] bool        browseAll   = false;
    std::string                  logPath;
    bool                         startMinimized = false;
    std::string                  importTheme;
    for (int i = 1; i < argc; ++i) {
        const std::string a    = argv[i];
        auto              next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--theme")
            theme = next();
#ifdef MSGA_DEMO
        else if (a == "--demo")
            demo = next();
        else if (str::startsWith(a, "--demo="))
            demo = a.substr(7);
        else if (a == "--debug-scroll")
            debugScroll = std::atoi(next().c_str());
#endif
        else if (a == "--open")
            openId = next();
        else if (a == "--thread")
            threadText = next();
        else if (a == "--log")
            logPath = next();
        else if (str::startsWith(a, "--log="))
            logPath = a.substr(6);
        else if (a == "--verbose")
            base::setLogLevel(base::LogLevel::Debug);
        else if (a == "--exit-after")
            exitAfter = std::atoi(next().c_str());
        else if (a == shell::Shell::kStartMinimizedFlag)
            startMinimized = true;
        else if (a == shell::Shell::kImportThemeFlag)
            importTheme = next();
        else if (a == "--browse-all")
            browseAll = true;
        else if (a == "--soak")
            soakRounds = std::atoi(next().c_str());
        else if (linkArg(a))
            urls.push_back(a);
        // Anything else is ignored.
    }

    if (!logPath.empty() && !base::setLogFile(logPath.c_str()))
        std::fprintf(stderr, "msga: cannot open log file %s\n", logPath.c_str());

    std::string err;
#ifdef MSGA_DEMO
    if (!demo.empty() && !isolateDemoState(&err)) {
        std::fprintf(stderr, "msga --demo: %s\n", err.c_str());
        return 2;
    }
#endif
    // Destroyed after everything below, the App included: sockets retired at
    // exit wait in its posted closures and timers, and go with its loop.
    struct NetCaches {
        ~NetCaches() { net::releaseCaches(); }
    } netCaches;
    auto app = ui::App::create(&err);
    if (!app) {
        std::fprintf(stderr, "msga: %s\n", err.c_str());
        return 1;
    }
    plat::App &pa = app->platform();
    // A demo run has its own channel, one per process: it neither hands off to
    // the user's msga nor takes its launches, and overlapping demo runs (the
    // socket is in $XDG_RUNTIME_DIR, which isolateDemoState leaves alone so
    // that audio still plays) don't hand off to each other.
#ifdef MSGA_DEMO
    const std::string instance =
        demo.empty() ? std::string(identity::instanceKey()) : demoInstanceKey();
#else
    const std::string instance(identity::instanceKey());
#endif
    // The app's ids (app/identity.h), which msga.desktop, the Start-menu
    // shortcut and the bundle carry: shells find the window's, the notifications'
    // and the launcher badge's entry by them (Linux: app_id "msga", WM_CLASS
    // "msga", "MSGA"; elsewhere com.nisdos.msga).
    const char *appId = identity::appId();
    // Windows: the "MSGA" Start-menu entry (with the AUMID), always
    // (not for a demo run). Notifications are scoped to the instance, so a
    // demo run never posts into or catches the real app's (macOS).
    pa.setAppInfo({identity::kName, appId, {}, demo.empty(), instance});
    // A second launch hands its arguments to the running one (which raises its
    // window on InstanceActivated) and exits.
    std::vector<std::string>   args(argv + 1, argv + argc);
    // macOS: a click on one of our notifications sometimes starts a fresh
    // process instead of waking the running msga, and only this process's
    // delegate gets the click. A port whose OS starts the app for a click on
    // a notification it left behind (launchedFromNotification) the same.
    // Catch it before the single-instance check and carry it along: to the
    // running msga as an argument only this produces (never a msga:// URL,
    // which any web page can launch us with), or to ourselves once the Store
    // is up. Only on a launch the notification made, so a normal start never
    // waits.
    std::optional<plat::Event> clicked;
    std::vector<plat::Event>   missedEvents; // replayed once the real onEvent exists, below
#if defined(__APPLE__) || defined(MSGA_PORT)
    if (demo.empty() && pa.launchedFromNotification()) {
        app->onEvent = [&](const plat::Event &e) {
            if (e.type == plat::EventType::NotificationActivated && !clicked)
                clicked = e;
            else
                // Not ours to handle yet (e.g. a deferred GetURL/OpenUrls
                // for an OAuth callback, see cocoa_services.mm's onUrls()):
                // kept for the real onEvent below.
                missedEvents.push_back(e);
        };
        for (int i = 0; i < 15 && !clicked; ++i)
            app->pump(20);
        app->onEvent = nullptr;
        if (clicked)
            args.push_back(notificationClickArg(clicked->id, clicked->action));
    }
#endif
    if (!pa.claimSingleInstance(instance, args)) {
        // The running msga does the work: say so, or a --log file stays empty.
        LOG_WARN("app", "msga is already running: handed over to it (quit it to log this run)");
        return 0;
    }
    // A crash now prints a stack trace (stderr + crash.log, the file earlier
    // versions wrote too) instead of a bare "Segmentation fault", then still core-dumps.
    crash::install(identity::crashLogPath(pa));
    // Dev builds only: the main-thread hang watchdog (crash_handler.h), its
    // heartbeat started below. AddressSanitizer makes everything ~5-10x
    // slower, so ASan builds get a roomier window and only genuine hangs fire.
#if defined(__SANITIZE_ADDRESS__)
    const bool watchdog = crash::startWatchdog(20000);
#else
    const bool watchdog = crash::startWatchdog(5000);
#endif

    const std::string settingsPath = shell::Settings::defaultPath(pa);
    const std::string notifyPath = identity::configDir(pa).empty()
                                       ? std::string()
                                       : file::join(identity::configDir(pa), "notifications.json");
    shell::Settings   settings   = shell::Settings::load(settingsPath);
    // Before any UI text exists: strings are translated when a view is built,
    // so a changed language applies at the next start. Its table is one
    // downloaded earlier (below); English until there is one.
    const std::string i18nDir =
        identity::dataDir(pa).empty() ? std::string() : file::join(identity::dataDir(pa), "i18n");
    app_i18n::registerLanguages(i18nDir);
    if (settings.language == "system" || !i18n::setLanguage(settings.language))
        i18n::setPreferredLanguage(pa.preferredLanguages());
    // Dates follow the setting at once (Shell::applySettings re-applies it);
    // Japanese writes the 24-hour clock by default.
    base::setDateLanguage(settings.language);
    if (!settings.use24hSaved)
        settings.use24h = std::strcmp(base::dateLanguage(), "ja") == 0;
    app->setThemeMode(
        theme == "dark"    ? ui::ThemeMode::Dark
        : theme == "light" ? ui::ThemeMode::Light
                           : settings.theme
    );
    app->setUserTextScale(settings.fontScale());
    text::setUiFamily(settings.uiFont);
    settings.applyPalettes();

    // The demo workspace, or the signed-in one (Accounts points the screens'
    // backend at it, ctx.backend).
    model::Store         store;
    model::NullBackend   noWorkspace(store);
    model::Backend      *backend = &noWorkspace;
    net::Client          client(pa);
    // Pictures and the update's download on a worker pool of their own, so
    // a screenful of avatars never holds up the workspace's API calls.
    net::Client          transfers(pa);
    // The language's table, downloaded again by each new version.
    app_i18n::Downloader translations(pa, transfers, i18nDir, MSGA_VERSION);
#ifdef MSGA_SELF_UPDATE
    // The update check (msga.app's manifest; the shell drives it).
    update::Updater updater(pa, transfers, MSGA_VERSION);
#endif
    // Avatars, files, emoji and previews from URLs, cached on disk.
    screens::RemoteImages remote(pa, &transfers, screens::RemoteImages::defaultDir(pa));
    // The rest of the cache limit: the inline player's
    // audio and the opened HTML files are evicted with the pictures; the
    // workspaces' data and icons only count toward the limit.
    if (const std::string cache = identity::cacheDir(pa); !cache.empty())
        remote.coverDirs(
            {file::join(cache, "audio"), file::join(cache, "files")},
            {cache::WorkspaceCache::root(pa), file::join(cache, "workspace-icons")}
        );
#ifdef MSGA_DEMO
    // A Slack fixture runs on the fake backend; a Claude Code one
    // (claude-code.json) on the real Claude Code workspace, whose `claude` is
    // the fixture's stand-in (demo/claude_demo.h).
    std::optional<fake::FakeBackend> demoBackend;
    std::unique_ptr<claude::Backend> demoClaude;
    std::string                      demoStart;
    if (!demo.empty() && demo::isClaudeFixture(demo)) {
        demo::ClaudeDemo cd;
        if (!demo::prepareClaudeDemo(demo, pa, settings, &cd, &err)) {
            std::fprintf(stderr, "msga --demo: %s\n", err.c_str());
            return 2;
        }
        store.workspaceName = "Claude Code";
        demoClaude =
            std::make_unique<claude::Backend>(store, pa, claude::Credentials{cd.claudePath});
        backend   = demoClaude.get();
        demoStart = cd.startSession;
    } else if (!demo.empty()) {
        demoBackend.emplace(store, pa);
        demoBackend->setFixture(demo, 0);
        backend                 = &*demoBackend;
        // The message toolbar's one-click reactions (off by default), so the
        // recording shows them. The state is fresh per run (isolateDemoState).
        settings.quickReactions = 1;
    }
    const bool demoMode = demoBackend || demoClaude;
#else
    const bool demoMode = false;
#endif
#ifdef MSGA_HAVE_MESSAGES
    screens::ImageCache  images(pa);
    screens::ImageCache &imageRef = images;
    images.setRemote(&remote);
#else
    // The messages screens (and their ImageCache) are not linked yet and
    // nothing dereferences this until they are.
    alignas(16) static char noCache[16];
    screens::ImageCache    &imageRef = *reinterpret_cast<screens::ImageCache *>(noCache);
#endif
    screens::Context   ctx{*app, store, *backend, imageRef, {}, {}, {}, {}, {}};
    // The AI providers (Settings → AI assistance; the shell keeps them in step).
    llm::Service       ai(pa);
    // The inline audio player: one clip at a time, across conversations.
    media::AudioPlayer audio(pa);
    // What every window's screens share (multi-window: the other windows'
    // Contexts get the same).
    const auto         shareServices = [&](screens::Context &c) {
        c.remote = &remote;
        c.ai     = &ai;
        c.audio  = &audio;
    };
    shareServices(ctx);
#ifdef MSGA_DEMO
    if (demoBackend) // the fixture's canned answers stand in for an AI server
        ai.setStandIn(
            llm::fromSettings("demo", "Lumen AI", "demo:", "", "lumen-1", ""),
            [&fb = *demoBackend](std::string_view request) {
                return std::string(fb.aiReply(request));
            }
        );
#endif

    // What every msga window is (multi-window: the other windows too).
    const auto baseWindowDesc = [&] {
        plat::WindowDesc d;
        d.title   = "MSGA";
        d.appId   = appId;
        d.wmClass = "MSGA"; // WM_CLASS res_class: the application name
#ifdef MSGA_FREEDESKTOP
        // The logo for the X11 _NET_WM_ICON, at 16 to 256 px.
        for (int n : {16, 20, 24, 32, 48, 64, 128, 256}) {
            gfx::Bitmap  b(n, n);
            gfx::Painter p(b.view(), 1.f);
            gfx::drawIcon(p, gfx::Icon::Logo, {0, 0, float(n), float(n)}, 0xffffffffU);
            d.icon.push_back(shell::toPlatImage(b));
        }
#endif
        d.minSize     = shell::Shell::kMinWindowSize; // fitToScreen lowers it on small screens
        d.decorations = plat::Decorations::Custom;
        return d;
    };
    plat::WindowDesc desc = baseWindowDesc();
    desc.size             = {settings.width, settings.height};
    if (settings.hasPosition)
        desc.position = plat::Point{double(settings.x), double(settings.y)};
    // Hidden in the tray from the start: not for a launch that brings
    // something to show (a link, an OAuth callback, a notification's click).
    const bool startHidden = (startMinimized || settings.startInTray) && settings.useTray &&
                             !demoMode && urls.empty() && !clicked;
    desc.visible           = !startHidden;
    ui::Window win(desc);
    if (settings.maximized && !startHidden)
        win.native().setMaximized(true);

    shell::Shell sh(ctx, win, settings, settingsPath, notifyPath);
    // A window of its own, as Mac apps have (multi-window: everywhere, one
    // for the app).
    sh.settingsInWindow = true;
    // A restart (an applied update, new Slack app keys) runs with the same
    // arguments, minus a one-off deep link, OAuth callback, notification click,
    // --start-minimized (a restart follows a choice made in the window) or
    // --import-theme and its theme (saved by then).
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string &a = args[i];
        if (a == shell::Shell::kImportThemeFlag)
            ++i;
        else if (
            !linkArg(a) && !str::startsWith(a, kNotificationClickArg) &&
            a != shell::Shell::kStartMinimizedFlag
        )
            sh.restartArgs.push_back(a);
    }
    if (!importTheme.empty())
        sh.importTheme(importTheme);
    if (startHidden)
        sh.startHidden(settings.maximized);
    if (!demoMode)
        sh.setTranslations(&translations);
#ifdef MSGA_SELF_UPDATE
    // In a Flatpak (FlatPark's, which runs this release binary) Flatpak
    // updates msga: its /app is read-only anyway.
    if (!demoMode && !identity::flatpak())
        sh.setUpdater(&updater);
#endif
#ifdef MSGA_DEMO
    const std::string           tourPath = demo::tourPathFromArgs(argc, argv);
    std::unique_ptr<demo::Tour> tour;
#endif
    win.onCloseRequested = [&] {
        if (!sh.hideToTray())
            sh.quit();
    };
    sh.onQuit = [&] { app->quit(); };

#ifdef MSGA_DEV_DIAG
    // The app's own holders of memory, next to the process numbers: a cache
    // that grows past its budget, or a Store that keeps growing, shows here
    // before it does in a profiler.
    auto appStats = [&]() -> std::string {
        const model::Store &st       = ctx.store;
        size_t              messages = 0;
        for (model::ConvRef c = 0; c < st.conversationCount(); ++c)
            messages += st.conversation(c).messages.size();
        char buf[256];
        std::snprintf(
            buf,
            sizeof buf,
            "images %zu KB in %zu, avatars %zu KB in %zu, convs %zu, messages %zu, users %zu",
#ifdef MSGA_HAVE_MESSAGES
            images.bytes() / 1024,
            images.entryCount(),
#else
            size_t(0),
            size_t(0),
#endif
            sh.avatars().bytes() / 1024,
            sh.avatars().size(),
            st.conversationCount(),
            messages,
            st.userCount()
        );
        return buf;
    };
#endif

    // Multi-window (EXPERIMENTAL POC): the other windows, each with its own
    // screens' Context and (not primary) Shell; Accounts says which
    // workspaces they show. Before `accounts`: it lets go of them first.
    struct ExtraWindow {
        std::unique_ptr<screens::Context> ctx;
        std::unique_ptr<ui::Window>       win;
        std::unique_ptr<shell::Shell>     sh;
    };
    std::map<uint32_t, ExtraWindow> extraWindows;
    bool settingsFollowing = false; // the other windows applying one window's settings
    std::optional<shell::Accounts> accounts;
    const auto openSlack = [&](const std::string &url, const std::string &token = {}) {
        if ((accounts && accounts->handleUrl(url)) || sh.openLink(url)) {
            LOG_DEBUG("shell", "Handled Slack deep link");
            sh.restore(token);
            return true;
        }
        return false;
    };
    app->onEvent = [&](const plat::Event &e) {
        // Apple Events deliver slack:// URLs independently of argv. Linux
        // and Windows launch the executable with the URL (handled below).
        if (e.type == plat::EventType::OpenUrls)
            for (const std::string &url : e.strings) {
                if (str::startsWith(url, "msga://")) {
                    if (accounts)
                        accounts->handleUrl(url);
#if defined(__APPLE__) || defined(MSGA_PORT)
                } else if (shell::isSlackUrl(url)) {
                    openSlack(url, e.activationToken);
#endif
                }
            }
        if (accounts && e.type == plat::EventType::NetworkChanged)
            accounts->networkChanged(e.online);
        sh.handleAppEvent(e);
        if (e.type == plat::EventType::MonitorsChanged) // every window stays on a screen
            for (auto &[id, x] : extraWindows)
                x.sh->handleAppEvent(e);
        // A second (short-lived) process's notification click, handed over
        // as its argument (see the probe above): after the raise above.
        if (e.type == plat::EventType::InstanceActivated)
            for (const std::string &s : e.strings) {
                uint64_t    id = 0;
                std::string action;
                if (parseNotificationClick(s, &id, &action))
                    sh.activateNotification(id, action, e.activationToken);
                else if (
                    !str::startsWith(s, "msga://") && linkArg(s) && !openSlack(s, e.activationToken)
                )
                    pa.openUrl(s);
            }
    };

    if (!demoMode) {
        // The OAuth redirect (msga://oauth/callback) comes back to us; on
        // Linux through the launcher entry (msga.desktop).
        shell::installDesktopEntry(pa);
        accounts.emplace(
            ctx,
            sh,
            win,
            settings,
            [&sh] { sh.saveSettingsSoon(); },
            noWorkspace,
            client,
            auth::WorkspaceStore::defaultPath(pa)
        );
        shell::Accounts &acc  = *accounts;
        // Every window's shell talks to the one Accounts.
        const auto       wire = [&](shell::Shell &s) {
#ifdef __EMSCRIPTEN__ // the page signs in, before the app starts (web/shell.html)
            s.onAddWorkspace = [&win](ui::PointF) {
                shell::showMessage(
                    win,
                    "Add workspace",
                    "The web version opens one workspace at a time. To use another one, close this "
                    "tab and connect again."
                );
            };
#else
            s.onAddWorkspace = [&acc, self = &s](ui::PointF at) { acc.promptAdd(at, self); };
#endif
            s.addChoices                  = [&acc] { return acc.addChoices(); };
            s.onAddService                = [&acc, self = &s](int id) { acc.addFrom(id, self); };
            s.menus().hooks.signOut       = [&acc](const std::string &key) { acc.signOut(key); };
            s.menus().hooks.muteWorkspace = [&acc](const std::string &key, bool on) {
                acc.setMuted(key, on);
            };
#if !defined(__EMSCRIPTEN__) && !defined(MSGA_MOBILE) // one window is the whole screen there
            s.menus().hooks.moveWorkspace = [&acc](const std::string &key, int window) {
                acc.moveWorkspace(key, window);
            };
#endif
            s.windowOf            = [&acc](const std::string &key) { return acc.windowOf(key); };
            s.windowList          = [&acc] { return acc.windowList(); };
            s.onSwitchWorkspace   = [&acc](const std::string &key) { acc.switchTo(key); };
            s.onReorderWorkspaces = [&acc](const std::vector<std::string> &keys) {
                acc.reorder(keys);
            };
            s.onImportSlackSession = [&acc] { acc.importSession(); };
            s.onReconnectWorkspace = [&acc, self = &s] { acc.reconnectSlack(self); };
            s.onConvertToSession   = [&acc] { acc.convertToSession(); };
            s.oauthSlackWorkspaces = [&acc] { return acc.oauthSlackWorkspaces(); };
            s.claudeHost           = [&acc](std::string *dest, std::string *msga) {
                return acc.claudeHost(dest, msga);
            };
            s.setClaudeHost = [&acc](const std::string &dest, const std::string &msga) {
                acc.setClaudeHost(dest, msga);
            };
            // A workspace in another window: its notification clicks and
            // quick-switcher picks open there.
            s.windowFor = [&acc, self = &s](const std::string &key) -> shell::Shell * {
                shell::Shell *o = acc.shellOf(key);
                return o == self ? nullptr : o;
            };
            // Settings are app-wide: a change in one window, every window.
            s.onSettingsApplied = [&sh, &extraWindows, &settingsFollowing, self = &s] {
                if (settingsFollowing) // one of those: not round again
                    return;
                settingsFollowing = true;
                if (self != &sh)
                    sh.applySettings();
                for (auto &[id, x] : extraWindows)
                    if (x.sh.get() != self)
                        x.sh->applySettings();
                settingsFollowing = false;
            };
        };
        wire(sh);
        // The main window notifies for all: not about what another shows.
        sh.readingElsewhere = [&extraWindows](const model::Store &st, model::ConvRef conv) {
            for (auto &[id, x] : extraWindows)
                if (x.sh->readingNow(st, conv))
                    return true;
            return false;
        };
        acc.makeWindow = [&, wire](uint32_t id) -> shell::Accounts::Window {
            ExtraWindow x;
            // In place: its slots can't be copied.
            x.ctx.reset(
                new screens::Context{*app, store, noWorkspace, imageRef, {}, {}, {}, {}, {}}
            );
            shareServices(*x.ctx);
            plat::WindowDesc d                  = baseWindowDesc();
            d.size                              = {1000, 700};
            // Where it was last (Settings::windowGeometry), else cascaded off
            // the main window.
            const std::optional<bool> maximized = settings.restoreWindowPlace(id, d);
            if (!maximized && settings.hasPosition)
                d.position = plat::Point{
                    double(settings.x + 40 * int(id)), double(settings.y + 40 * int(id))
                };
            x.win = std::make_unique<ui::Window>(d);
            if (maximized.value_or(false))
                x.win->native().setMaximized(true);
            x.sh = std::make_unique<shell::Shell>(*x.ctx, *x.win, settings, settingsPath, "", &sh);
            x.sh->settingsInWindow = true;
            wire(*x.sh);
            // Its Quit (or an update's restart) is the app's: the main
            // window saves everything first.
            x.sh->restartArgs = sh.restartArgs;
            x.sh->onQuit      = [&] { sh.quit(); };

            x.win->onCloseRequested = [&acc, id] { acc.closeWindow(id); };
            const shell::Accounts::Window w{x.sh.get(), x.ctx.get(), x.win.get()};
            extraWindows[id] = std::move(x);
            return w;
        };
        acc.destroyWindow = [&extraWindows](uint32_t id) { extraWindows.erase(id); };
        // The app menu's in-window actions: the window in use, else the one
        // used last.
        sh.menuTarget     = [&sh, &win, &extraWindows]() -> shell::Shell     *{
            std::vector<shell::WindowFocus> f{{win.isActive(), sh.focusedAt()}};
            std::vector<shell::Shell *>     shells{&sh};
            for (const auto &[id, x] : extraWindows) {
                f.push_back({x.win->isActive(), x.sh->focusedAt()});
                shells.push_back(x.sh.get());
            }
            return shells[shell::menuTargetWindow(f)];
        };
        // The other windows' places, saved with the main window's.
        sh.beforeSave = [&settings, &extraWindows] {
            settings.windowGeometry.clear();
            for (const auto &[id, x] : extraWindows)
                settings.saveWindowPlace(id, x.win->native());
        };
        acc.start();
        for (const std::string &url : urls) {
            if (str::startsWith(url, "msga://"))
                acc.handleUrl(url);
            else if (!openSlack(url))
                pa.openUrl(url);
        }
        // Whatever the probe above wasn't ready to handle yet (see
        // missedEvents), now that the real onEvent exists.
        for (const plat::Event &e : missedEvents)
            app->onEvent(e);
        // The probe's click with no msga running to hand it to: ours. After
        // acc.start(), so the active workspace's Store is there to resolve
        // it in; posted, as a window only comes forward once the loop runs.
        if (clicked)
            pa.post([&sh, id = clicked->id, action = clicked->action] {
                sh.activateNotification(id, action);
            });
    }
#ifdef MSGA_DEMO
    else {
        fake::FakeBackend *fb = demoBackend ? &*demoBackend : nullptr;
        model::Backend    &db = fb ? static_cast<model::Backend &>(*fb) : *demoClaude;
        // No accounts in a demo: say so rather than ignore the button.
        sh.onAddWorkspace     = [&win](ui::PointF) {
            shell::showMessage(
                win, "Add workspace", "This is a demo. Workspaces can't be added to it."
            );
        };
        if (demoClaude) { // as Accounts does for a workspace
            demoClaude->onError  = [&sh](const std::string &message) { sh.showError(message); };
            demoClaude->onUnsent = [&sh, &db](
                                       model::ConvRef                  conv,
                                       model::Ts                       thread,
                                       const std::string              &text,
                                       const std::vector<std::string> &files
                                   ) {
                sh.giveBackUnsent(sh.drafts().scope(), db.store(), conv, thread, text, files);
            };
        }
        const double t0 = app->nowMs();
        sh.setSignedIn(true); // the workspace opening: the first-load state until connected
        // t0 by value: connect answers after this block has ended.
        db.connect([&, fb, t0](bool ok, const std::string &why) {
            if (!ok) {
                std::fprintf(stderr, "msga: %s\n", why.c_str());
                app->quit();
                return;
            }
            model::ConvRef start =
                fb ? fb->fixture().startConversation : store.findConversation(demoStart);
            if (!openId.empty())
                if (model::ConvRef c = store.findConversation(openId); c != model::kNoConv)
                    start = c;
            if (!ui::kMobile || !openId.empty()) // a phone starts on the channel list
                sh.open(start);
            if (!threadText.empty())
                if (model::Ts root = fake::findTs(store, start, threadText))
                    sh.openThread(start, root);
            sh.setLive(true);
            std::fprintf(
                stderr, "msga: connected in %.0f ms, rss %ld KB\n", app->nowMs() - t0, diag::rssKb()
            );
            if (!tourPath.empty()) {
                demo::TourScript script;
                std::string      err;
                if (!demo::loadTour(tourPath, &script, &err)) {
                    std::fprintf(stderr, "msga --demo-tour: %s\n", err.c_str());
                    exitCode = 2;
                    app->quit();
                    return;
                }
                tour = std::make_unique<demo::Tour>(ctx, sh, win, fb, std::move(script));
                tour->start();
            }
#ifdef MSGA_HAVE_MESSAGES
            if (debugScroll > 0) {
                screens::DebugScrollHooks hooks{
                    [&](model::ConvRef c) { sh.open(c); },
                    [&](model::ConvRef c, model::Ts t) { sh.openThread(c, t); },
                    [&] { sh.closeThread(); },
                };
                app->addTimer(400, false, [&, hooks, debugScroll] {
                    screens::debugScrollTour(ctx, win, hooks, debugScroll, [&](int bad) {
                        exitCode = bad ? 3 : 0;
                        app->quit();
                    });
                });
            }
#endif
            if (browseAll) {
                // Every conversation in turn (a frame or two each), then back.
                auto step = std::make_shared<prim::Fn<void(model::ConvRef)>>();
                *step     = [&, step, start](model::ConvRef c) {
                    if (c >= store.conversationCount()) {
                        sh.open(start);
                        // The function holds itself (step): let it go once
                        // it has returned, or the cycle leaks.
                        app->addTimer(0, false, [step] { *step = nullptr; });
                        app->addTimer(300, false, [] {
                            std::fprintf(
                                stderr,
                                "msga: after browsing all conversations, rss %ld KB\n",
                                diag::rssKb()
                            );
                        });
                        return;
                    }
                    sh.open(c);
                    app->addTimer(120, false, [step, c] { (*step)(c + 1); });
                };
                app->addTimer(500, false, [step] { (*step)(0); });
            }
            if (soakRounds > 0)
                app->addTimer(500, false, [&, start] {
                    demo::runSoak(ctx, sh, start, soakRounds, appStats, [&] { sh.quit(); });
                });
        });
    }
#endif
    if (exitAfter > 0)
        app->addTimer(exitAfter, false, [&] { sh.quit(); });
    // Pet the hang watchdog from the event loop: while the loop pumps, this
    // re-arms its deadline every second; if the loop wedges, it fires.
    if (watchdog)
        app->addTimer(1000, true, [] { crash::heartbeat(); });
#if defined(__SANITIZE_ADDRESS__) && !defined(_WIN32) && !defined(MSGA_PORT)
    std::signal(SIGINT, [](int) { gQuitSignal = 1; });
    std::signal(SIGTERM, [](int) { gQuitSignal = 1; });
    app->addTimer(250, true, [&] {
        if (gQuitSignal)
            sh.quit();
    });
#endif
#ifdef MSGA_DEV_DIAG
    auto printStats = [&](const char *why) {
        std::fprintf(
            stderr,
            "msga memstats (%s): %s; %s\n",
            why,
            diag::formatMem(diag::sampleMem()).c_str(),
            appStats().c_str()
        );
        std::fflush(stderr);
    };
#if !defined(_WIN32) && !defined(MSGA_PORT)
    std::signal(SIGUSR1, [](int) { gStatsSignal = 1; });
    app->addTimer(250, true, [&] {
        if (!gStatsSignal)
            return;
        gStatsSignal = 0;
        printStats("SIGUSR1");
        diag::checkLeaksNow();
    });
#endif
    if (const char *every = std::getenv("MSGA_MEMSTATS"); every && std::atoi(every) > 0)
        app->addTimer(std::atoi(every) * 1000, true, [&] { printStats("periodic"); });
#endif
    app->run();
    return exitCode;
}
