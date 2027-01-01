// The shell's persisted preferences: window geometry, the theme and the
// Settings dialog's choices (app/screens/settings), in
// <configDir>/settings.json (app/identity.h; tests and the demo recorder
// point HOME/XDG_CONFIG_HOME at a throwaway directory), written owner-only.
// The secrets — API keys, the Slack app secret and token, the GIPHY key —
// are not in the file but in the secret store (base/secret.h), unless that
// store refuses them.
//
// Plain values are listed in tables in settings.cpp (JSON key → member), so
// a new setting is one line there and one member here.
#pragma once

#include "ui/ui.h"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "prim/fn.h"

namespace shell {

// An AI provider (Settings → AI assistance). The two presets always exist
// (id "anthropic", "openai"); a preset is connected once it has a key.
// Custom OpenAI-compatible servers have an id "custom-N" and a URL.
struct AiProvider {
    std::string id, name, url, key, model, sttModel;
    bool        preset() const { return id == "anthropic" || id == "openai"; }
    bool        connected() const { return preset() ? !key.empty() : !url.empty(); }
};

struct Settings {
    Settings(); // the two AI presets

    int           width = 1200, height = 800; // logical
    bool          hasPosition = false;
    int           x = 0, y = 0;
    bool          maximized   = false;
    ui::ThemeMode theme       = ui::ThemeMode::System;
    int           threadWidth = 360;  // thread panel width, px
    bool          useTray     = true; // the tray icon; the window's close hides it there
    bool          showRail    = true; // the workspace rail; the footer's toggle hides it

    // ── Appearance ──────────────────────────────────────────────────────────
    int                      paletteLight = 0, paletteDark = 1; // ui::Palette per content mode
    ui::CustomPalette        custom;
    std::string              uiFont; // font family (text::setUiFamily); empty = the default
    int                      fontSize    = 1;   // 0 small, 1 medium, 2 large, 3 custom (fontScale)
    int                      fontPercent = 100; // custom: % of medium
    std::string              language    = "system"; // "system", "en", "ja" (app_i18n::known)
    // The system language whose download offer was turned down (asked once).
    std::string              declinedLanguage;
    bool                     use24h = false, threadsInline = false, linkPreviews = true;
    // use24h came from the file; without it the clock follows the language
    // (Japanese convention is 24-hour).
    bool                     use24hSaved    = false;
    bool                     ctrlEnterSends = false, spellCheck = false;
    // The composer reads *x* as Markdown's italic, **x** as bold (shell::
    // markdownFormatting); what is sent is mrkdwn either way.
    bool                     markdownFormatting = false;
    // Text smileys become emoji as they are typed ("it works :)" shows "it
    // works 🙂" once the word ends), the pairs being smileyMap: one to a line,
    // the smiley, then the emoji — its shortcode or the character
    // (mrkdwn/smileys.h). Empty: the usual set.
    bool                     smileyToEmoji      = true;
    std::string              smileyMap;
    // The spell checker's languages (the spell backend's
    // codes, "en_US" / "en-US"); empty = the system language's.
    std::vector<std::string> spellLanguages;
    int                      relevantDays = 14; // sidebar: conversations active in the last N days
    // People's names: 0 as set in the service, 1 full names, 2 display names
    // (model::Backend::NamesMode).
    int                      names        = 0;
    bool                     showAgentsApps = true, unreadsOnly = false;
    // Slack Connect channels and DMs in their own External connections
    // section; off, they stay in Channels / Direct messages.
    bool                     externalSection                    = true;
    // Direct messages/Sessions and External connections above Starred,
    // custom sections and Channels; off, the existing order is unchanged.
    bool                     directAndExternalFirst             = false;
    // "Show only unread conversations" also hides the read ones in the
    // user's own sections / in Starred (off: those are always listed).
    bool                     unreadsOnlyAppliesToCustomSections = false;
    bool                     unreadsOnlyAppliesToStarred        = false;
    bool                     animateEmoji = true, animateMedia = true;
    // A GIF too long to keep decoded plays a frame at a time from its file
    // (more CPU, so off by default); off, it shows its first frame.
    bool                     playLargeGifs  = false;
    // The message toolbar's one-click reactions: 0 off, 1 the most used (the
    // emoji picker's Frequently used), 2 quickReactionNames.
    int                      quickReactions = 0;
    std::vector<std::string> quickReactionNames;
    bool                     customTrayIcon = false;
    // Claude Code workspaces: the footer's zen toggle (hide the tool-call
    // cards), per workspace: the keys of the
    // workspaces with it on ("claude-code:local", auth::WorkspaceRecord::key).
    std::vector<std::string> zenWorkspaces;
    // Multi-window (EXPERIMENTAL POC): "<window> <workspace key>" for each
    // workspace not in the main window (window 1, 2, …).
    std::vector<std::string> windowWorkspaces;
    // Multi-window: each other window's place, "<window> <x> <y> <w> <h>
    // <maximized 0|1>" (logical), as it was when the app last saved.
    std::vector<std::string> windowGeometry;
    std::string              trayIconPath; // the picture for the custom tray icon

    // ── Composer state ──────────────────────────────────────────────────────
    std::vector<std::string>                emojiRecent;       // picked emoji names, newest first
    std::map<std::string, int, std::less<>> emojiUsage;        // counts for picker searches
    std::map<std::string, int, std::less<>> mentionUsage;      // @ list picks, by user id
    int                                     emojiSkinTone = 0; // 0 default, 2-6
    std::string                             lastAttachDir;     // the attach chooser's last folder

    // ── Notifications ───────────────────────────────────────────────────────
    bool        notifications = true;
    int         notifyLevel   = 0; // 0 all new messages, 1 DMs and mentions only
    // The app icon badge (Dock, taskbar, launcher): 0 all unread messages (a
    // dot when there is no DM or mention to count), 1 DMs and mentions only.
    int         badgeLevel    = 1;
    // The workspace icons' dots on the rail: 0 all unread messages (blue for
    // anything the sidebar paints unread), 1 by notification level (blue
    // only for channels at "All new messages"). Red, DMs and mentions, either way.
    int         railDotLevel  = 1;
    bool        notifyHuddles = true, boldMentionsOnly = true, notifySound = true;
    // Off: no OS notification at all, only the sound (when that's on).
    bool        notifyPopups        = true;
    // On: a conversation (a thread on its own) alerts once, then stays
    // quiet until it's read (or kNotifyOnceExpirySecs passes).
    bool        notifyOnceUntilRead = false;
    // On (Wayland): clicking a notification focuses msga where it already is
    // instead of recreating its toplevel, which the compositor would open on
    // the current workspace (Window::activateInPlace).
    bool        notifyKeepInPlace   = false;
    // On: a new DM, mention or reply in a followed thread flags the unfocused
    // window (Window::requestAttention). Off by default: GNOME notifies twice.
    bool        requestAttention    = false;
    std::string soundId             = "bundled:notify";

    // ── AI assistance ───────────────────────────────────────────────────────
    std::vector<AiProvider> ai;            // presets first
    std::string             aiDefault;     // the provider the assistant uses
    std::string             aiLanguage;    // "" = follow the app language
    std::string             voiceGlossary; // one term per line
    bool                    voiceCleanup = true;
    // Ask agent's own commands, "Name: Bash command" a line.
    std::string             externalAgents;

    // ── Storage / System ────────────────────────────────────────────────────
    int         cacheLimitMb = 250;
    std::string downloadsDir; // save dialogs start here; "" = the system's Downloads
    bool        autoUpdates     = true;
    int64_t     lastUpdateCheck = 0; // unix seconds, 0 = never
    bool        minimizeToTray  = false;
    // Start hidden in the tray (also the --start-minimized option).
    bool        startInTray     = false;
    int         presence        = 0;    // 0 while running, 1 while using, 2 official apps
    bool        slackSession    = true; // false = app keys (OAuth + Socket Mode)
    std::string slackClientId, slackClientSecret, slackAppToken, giphyKey;
    // The sidebar's visit stamps: conversation id →
    // when it was last opened here (epoch secs); "Clear state" empties it.
    std::vector<std::pair<std::string, int64_t>> visitedAt;
    // The sidebar sections' sorts (SectionSort::encode, plain ones left
    // out), per workspace (auth::WorkspaceRecord::key) and section
    // (Sidebar::sectionKey).
    struct SectionSortPref {
        std::string workspace, section, sort;
    };
    std::vector<SectionSortPref> sidebarSorts;
    bool                         trayMonochrome = true; // the custom tray icon turned monochrome
    // Collapsed sidebar sections (sectionKey), per workspace. Only collapsed
    // sections are stored.
    struct SectionCollapsedPref {
        std::string workspace, section;
    };
    std::vector<SectionCollapsedPref> sidebarCollapsed;

    // ── Claude Code ─────────────────────────────────────────────────────────
    // The folder the last session started in (claudeCode/lastDir; "" = home),
    // the recently used ones, newest first (claudeCode/recentDirs, see
    // recent_folders.h), and each teammate's own pick (claudeCode/lastDir/<id>).
    struct RecentDir {
        std::string path;
        int64_t     usedAt = 0; // epoch seconds
    };
    std::string                                      claudeLastDir;
    std::vector<RecentDir>                           claudeRecentDirs;
    std::vector<std::pair<std::string, std::string>> claudeTeammateDirs; // role id → folder

    float              fontScale() const; // App::setUserTextScale
    // The palettes and custom palette into the toolkit (ui::setPalette …).
    void               applyPalettes() const;
    bool               zenMode(std::string_view workspaceKey) const;
    void               setZenMode(const std::string &workspaceKey, bool on);
    AiProvider        *provider(std::string_view id);
    const AiProvider  *provider(std::string_view id) const;
    // The language AI features answer in: the one picked, else the app
    // language's — the OS locale's language for "system", so "sv" for a
    // Swedish desktop.
    std::string        effectiveAiLanguage() const;
    // The GIPHY key searches use: the user's own, else the build's
    // (MSGA_GIPHY_KEY in credentials.cmake; "" when the build has none).
    std::string        effectiveGiphyKey() const;
    static std::string buildGiphyKey();

    // The three one-click reactions the toolbar shows (none when off), topped
    // up with :white_check_mark: :eyes: :raised_hands:. With `usable`, only
    // the names it accepts (the open workspace's emoji) are taken.
    using EmojiFilter = prim::Fn<bool(std::string_view)>;
    std::vector<std::string> oneClickReactions(const EmojiFilter &usable = {}) const;
    // Keeps each of `before`'s names that `names` still has in its place, the
    // rest filling the freed places in order: the toolbar's buttons don't
    // move under the pointer when one use reorders the most used.
    static void keepPlaces(const std::vector<std::string> &before, std::vector<std::string> &names);

    // Missing or broken files leave the defaults.
    static Settings     load(const std::string &path);
    bool                save(const std::string &path) const; // atomic, owner-only, now
    // save() with the file written on a worker: the text is made here (the
    // secrets that changed go to the store first), and the writes to one
    // path land in call order, a later save() included: an older text never
    // replaces a newer one. A warning in the log when it fails.
    void                saveInBackground(plat::App &app, const std::string &path) const;
    // The file's text (the secrets that changed go to the store on the way).
    std::string         toFile() const;
    // <configDir>/settings.json, or "" when the OS gives no config dir.
    static std::string  defaultPath(plat::App &app);
    // Multi-window: window `id`'s saved place (windowGeometry) into `d`'s
    // size and position. nullopt: none saved; else whether it was
    // maximised. A place on a monitor since gone is the shell's to pull
    // back (Shell::fitToScreen).
    std::optional<bool> restoreWindowPlace(uint32_t id, plat::WindowDesc &d) const;
    // Window `id`'s place as it is now (a fullscreen one is left out).
    void                saveWindowPlace(uint32_t id, const plat::Window &w);
};

} // namespace shell
