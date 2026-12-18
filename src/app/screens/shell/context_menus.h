// The shell's context menus — sidebar conversations and section headers, an
// agent workspace's session "+" and teammates, and the workspace tile on the
// rail — and what their items do.
//
// Items, order and wording are fixed per menu (channel, group DM, DM,
// teammate, workspace and agent session). Every
// state change goes through the Backend (or the
// Store for app-local state), copies through plat's clipboard. The menus are
// data first (…Items) and actions second (run), so tests check both without
// a pointer.
#pragma once

#include "screens/common/context.h"
#include "screens/shell/sidebar.h"
#include "ui/ui.h"

#include "prim/fn.h"
#include <string>
#include <utility>
#include <vector>

namespace shell {

class Shell;

class Menus {
public:
    // A workspace on the rail. Its menu acts on it by key; `active` is the
    // one the Store holds (its name and mute state are read from there).
    // `store`: its Store while it runs (active or not), else null.
    struct Workspace {
        std::string                                   key, name;
        bool                                          muted  = false;
        bool                                          active = true;
        const model::Store                           *store  = nullptr;
        // Multi-window (experimental): the window it is in (0: the main
        // one) and the other windows there are, with their labels.
        uint32_t                                      window = 0;
        std::vector<std::pair<uint32_t, std::string>> windows;
    };
    // What the accounts controller does (unset: the items show disabled).
    // `key` is the workspace's; "" = the active one.
    struct Hooks {
        prim::Fn<void(const std::string &key)>             changeWorkspaceIcon;
        prim::Fn<void(const std::string &key)>             signOut;
        prim::Fn<void(const std::string &key, bool muted)> muteWorkspace; // saved
        // Multi-window (experimental): the workspace to another window
        // (`window`: -1 a new one, 0 the main one, else that one).
        prim::Fn<void(const std::string &key, int window)> moveWorkspace;
    };

    enum Id : int {
        // Conversations (target: ConvRef)
        kStar = 20,
        kUnstar,
        kNotifyAll,
        kNotifyMentions,
        kNotifyMute, // "Mute and hide"
        kMute,       // DMs
        kUnmute,
        kRename, // group DMs, agent sessions
        kLeave,
        kStopSession,
        kNewSection,        // "Move to section" → "New section…"
        kRemoveFromSection, // "Remove from <section>"
        // The workspace (no target)
        kWorkspaceAdmin = 40,
        kChangeIcon,
        kMuteWorkspace,
        kUnmuteWorkspace,
        kSignOut,
        kMoveToWindowMenu, // "Move to window" → …
        kMoveToNewWindow,
        kMoveToMainWindow,
        kMoveToWindow = 50, // → window n (1…kMoveWindows): kMoveToWindow + n
        // An agent workspace's Sessions "+" / "Add sessions" (no target)
        kFindSession  = 60,
        kCreateSession,
        kCreateUnsafeSession,
        // A teammate's row in the Team section (target: its role id)
        kEditTeammate = 70,
        kRestoreTeammate,
        kRemoveTeammate,
        // A section header in the sidebar (target: the section's id, "" for
        // one of the built-in sections)
        kCreateSection = 80,
        kRenameSection,
        kDeleteSection,
        kSectionUp,
        kSectionDown,
        kSortDefault, // the section's sort (SectionSort)
        kSortAlpha,
        kSortRecent,
        kUnreadsFirst,
        kMentionsFirst,
        // "Move to section" → the n-th section (target: ConvRef)
        kMoveToSection = 200,
    };
    // "Move to window" offers windows 1…this by name (later ones only as
    // New window or Main window); the ids stop short of kFindSession.
    static constexpr int kMoveWindows = 9;
    static_assert(kMoveToWindow + kMoveWindows < kFindSession);

    Menus(Shell &shell, screens::Context &ctx, ui::Window &win);
    Hooks hooks;

    std::vector<ui::MenuItem> chatItems(model::ConvRef c) const;
    // The active workspace's menu, or `w`'s (a rail tile's).
    std::vector<ui::MenuItem> workspaceItems() const;
    std::vector<ui::MenuItem> workspaceItems(const Workspace &w) const;
    // An agent session's "+" menu, and a teammate's menu.
    std::vector<ui::MenuItem> sessionItems() const;
    std::vector<ui::MenuItem> teammateItems(const model::Backend::AgentRole &mate) const;
    // A sidebar section header's menu (its More actions): `section` is a
    // custom section's id, "" a built-in section (Channels, Direct
    // messages…); `sort` is the section's, ticked in the menu.
    std::vector<ui::MenuItem> sectionItems(const std::string &section, SectionSort sort) const;
    void                      runSection(int id, const std::string &section);
    // The sort a sort item picks (`sort` unchanged for any other item).
    static SectionSort        sortAfter(int id, SectionSort sort);
    // `target` is the ConvRef the item's menu was built for (0: workspace).
    void                      run(int id, uint32_t target);
    void                      runTeammate(int id, const std::string &role);

    void showChat(model::ConvRef c, ui::PointF at);
    void showWorkspace(ui::PointF at);
    void showWorkspace(const Workspace &w, ui::PointF at);
    void showSessions(ui::PointF at);
    void showTeammate(const std::string &role, ui::PointF at);
    // onSort: a sort item was picked (the new sort).
    void showSection(
        const std::string          &section,
        SectionSort                 sort,
        ui::PointF                  at,
        prim::Fn<void(SectionSort)> onSort
    );

private:
    ui::Menu *show(std::vector<ui::MenuItem> items, uint32_t target, ui::PointF at);
    void      sectionMoves(std::vector<ui::MenuItem> &items, const model::Conversation &cv) const;

    Shell            &_shell;
    screens::Context &_ctx;
    ui::Window       &_win;
    Workspace         _ws; // the workspace menu's (key "" = the active one)
};

} // namespace shell
