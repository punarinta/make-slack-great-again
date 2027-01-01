#include "screens/shell/windows_model.h"

#include "base/i18n.h"
#include "prim/sort.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace shell {

WindowHomes parseWindowHomes(
    const std::vector<std::string> &entries, prim::FnRef<bool(const std::string &key)> exists
) {
    WindowHomes homes;
    for (const std::string &e : entries) {
        const size_t sp = e.find(' ');
        if (sp == std::string::npos || sp == 0)
            continue;
        const uint32_t    id  = uint32_t(std::strtoul(e.c_str(), nullptr, 10));
        const std::string key = e.substr(sp + 1);
        if (id && !key.empty() && exists(key))
            homes[key] = id;
    }
    return homes;
}

std::vector<std::string> formatWindowHomes(const WindowHomes &homes) {
    std::vector<std::string> out;
    out.reserve(homes.size());
    for (const auto &[key, id] : homes)
        out.push_back(std::to_string(id) + " " + key);
    prim::sort(out.begin(), out.end());
    return out;
}

uint32_t windowOf(const WindowHomes &homes, const std::string &key) {
    const auto it = homes.find(key);
    return it == homes.end() ? 0 : it->second;
}

std::vector<uint32_t> windowsInUse(const WindowHomes &homes) {
    std::vector<uint32_t> ids;
    for (const auto &[key, id] : homes)
        if (id != 0)
            ids.push_back(id);
    prim::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
}

uint32_t lowestFreeWindow(const std::vector<uint32_t> &open) {
    uint32_t id = 1;
    while (std::find(open.begin(), open.end(), id) != open.end())
        ++id;
    return id;
}

std::string firstInWindow(
    const std::vector<auth::WorkspaceRecord>           &records,
    const WindowHomes                                  &homes,
    uint32_t                                            window,
    prim::FnRef<bool(const auth::WorkspaceRecord &rec)> usable,
    const std::string                                  &except
) {
    for (const auth::WorkspaceRecord &r : records) {
        std::string k = r.key();
        if (k != except && windowOf(homes, k) == window && usable(r))
            return k;
    }
    return {};
}

std::string namesInWindow(
    const std::vector<auth::WorkspaceRecord> &records, const WindowHomes &homes, uint32_t window
) {
    std::string out;
    for (const auth::WorkspaceRecord &r : records) {
        const std::string k = r.key();
        if (windowOf(homes, k) != window)
            continue;
        if (!out.empty())
            out += ", ";
        out += r.displayName.empty() ? k : r.displayName;
    }
    return out;
}

std::string windowTitle(const std::string &names, size_t windowCount) {
    if (windowCount <= 1 || names.empty())
        return "MSGA";
    return "MSGA \xE2\x80\x94 " + names; // an em dash
}

std::string windowMenuLabel(uint32_t window, const std::string &names) {
    return i18n::arg(i18n::tr("Window %1"), std::to_string(window)) + ": " + names;
}

std::vector<std::string>
mergeWindowOrder(std::vector<std::string> all, const std::vector<std::string> &keys) {
    size_t next = 0;
    for (std::string &k : all)
        if (next < keys.size() && std::find(keys.begin(), keys.end(), k) != keys.end())
            k = keys[next++];
    return all;
}

size_t menuTargetWindow(const std::vector<WindowFocus> &windows) {
    for (size_t i = 1; i < windows.size(); ++i)
        if (windows[i].active)
            return i;
    size_t last = 0;
    for (size_t i = 1; i < windows.size(); ++i)
        if (windows[i].focusedAt > windows[last].focusedAt)
            last = i;
    return !windows.empty() && windows[0].active ? 0 : last;
}

std::optional<plat::Point> ownWindowPosition(
    const std::optional<plat::Rect>  &over,
    const std::vector<plat::Monitor> &monitors,
    plat::Size                        size,
    int                               down
) {
    std::optional<plat::Rect> area = over;
    if (!area)
        for (const plat::Monitor &m : monitors)
            if (!area || m.primary)
                area = m.workArea;
    if (!area)
        return std::nullopt;
    return plat::Point{
        double(area->x + std::max(0, (area->w - size.w) / 2)),
        double(area->y + std::max(0, (area->h - size.h) / std::max(1, down)))
    };
}

std::optional<WindowPlace>
findWindowPlace(const std::vector<std::string> &entries, uint32_t window) {
    for (const std::string &g : entries) {
        unsigned    n = 0;
        WindowPlace p;
        int         m = 0;
        if (std::sscanf(g.c_str(), "%u %d %d %d %d %d", &n, &p.x, &p.y, &p.w, &p.h, &m) == 6 &&
            n == window && p.w > 0 && p.h > 0) {
            p.maximized = m != 0;
            return p;
        }
    }
    return std::nullopt;
}

std::string formatWindowPlace(uint32_t window, const WindowPlace &p) {
    char buf[96];
    std::snprintf(
        buf, sizeof buf, "%u %d %d %d %d %d", window, p.x, p.y, p.w, p.h, p.maximized ? 1 : 0
    );
    return buf;
}

} // namespace shell
