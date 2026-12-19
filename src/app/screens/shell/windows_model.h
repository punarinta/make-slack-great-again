// Multi-window (EXPERIMENTAL POC): the rules over which workspace lives in
// which window, as pure functions — no ui:: and no live window — so they
// are testable on their own. Accounts and main hold the windows; these
// decide.
//
// Window ids: 0 is the main window, 1… the others. A workspace not listed
// in WindowHomes lives in the main window.
#pragma once

#include "app/auth/workspaces.h"
#include "plat/plat.h"

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include "prim/fn.h"

namespace shell {

using WindowHomes = std::unordered_map<std::string, uint32_t>; // key → window

// Settings::windowWorkspaces ("<window> <key>") read back; entries whose
// key `exists` rejects (signed out meanwhile) and malformed ones are left
// out.
WindowHomes parseWindowHomes(
    const std::vector<std::string> &entries, prim::FnRef<bool(const std::string &key)> exists
);
// …and written, sorted (a stable file).
std::vector<std::string> formatWindowHomes(const WindowHomes &homes);

uint32_t              windowOf(const WindowHomes &homes, const std::string &key);
// The other windows that hold a workspace, ascending (no 0).
std::vector<uint32_t> windowsInUse(const WindowHomes &homes);
// The lowest other-window id that isn't `open` (1 when none are).
uint32_t              lowestFreeWindow(const std::vector<uint32_t> &open);

// The first workspace in `window`, in the rail's order, that `usable`
// accepts (its service is in this build), other than `except`; "" none.
std::string firstInWindow(
    const std::vector<auth::WorkspaceRecord>           &records,
    const WindowHomes                                  &homes,
    uint32_t                                            window,
    prim::FnRef<bool(const auth::WorkspaceRecord &rec)> usable,
    const std::string                                  &except = {}
);
// The names of the workspaces in `window`, "Acme, Beta".
std::string namesInWindow(
    const std::vector<auth::WorkspaceRecord> &records, const WindowHomes &homes, uint32_t window
);
// A window's title: "MSGA" with one window, else "MSGA — Acme, Beta".
std::string windowTitle(const std::string &names, size_t windowCount);
// The "Move to window" menu's label for another window: "Window 2: Acme".
std::string windowMenuLabel(uint32_t window, const std::string &names);

// One window's rail reordered to `keys`: the whole order, with those keys
// taking the places they held among all of them (the others don't move).
std::vector<std::string>
mergeWindowOrder(std::vector<std::string> all, const std::vector<std::string> &keys);

// Where the app menu's in-window actions go. [0] is the main window.
struct WindowFocus {
    bool     active    = false; // has the keyboard now
    uint64_t focusedAt = 0;     // when it last had it (monotonic)
};
// A focused other window, else the main one if focused, else the one
// focused last (the main one on a tie).
size_t menuTargetWindow(const std::vector<WindowFocus> &windows);

// Where one of the app's own windows of `size` opens (the alert, Settings):
// centred across and 1/`down` of the way down, over `over` (the window in
// use, when it is on screen), else the primary monitor's work area.
// nullopt: no monitors known (the OS places it).
std::optional<plat::Point> ownWindowPosition(
    const std::optional<plat::Rect>  &over,
    const std::vector<plat::Monitor> &monitors,
    plat::Size                        size,
    int                               down = 3
);

// Settings::windowGeometry: each other window's place, "<window> <x> <y>
// <w> <h> <maximized 0|1>" (logical).
struct WindowPlace {
    int  x = 0, y = 0, w = 0, h = 0;
    bool maximized = false;
};
std::optional<WindowPlace>
findWindowPlace(const std::vector<std::string> &entries, uint32_t window);
std::string formatWindowPlace(uint32_t window, const WindowPlace &p);

} // namespace shell
