#include "app/mcp/workspaces.h"

#include "base/str.h"

namespace mcp {

const Workspace *matchWorkspace(const std::vector<Workspace> &all, std::string_view selector) {
    if (selector.empty())
        return nullptr;
    for (const Workspace &w : all)
        if (w.key == selector || w.teamId == selector)
            return &w;
    for (const Workspace &w : all)
        if (str::iequals(w.slug, selector))
            return &w;
    for (const Workspace &w : all)
        if (str::iequals(w.name, selector))
            return &w;
    return nullptr;
}

std::string slugFromUrl(std::string_view workspaceUrl) {
    const size_t scheme = workspaceUrl.find("://");
    if (scheme == std::string_view::npos)
        return {};
    std::string_view host  = workspaceUrl.substr(scheme + 3);
    const size_t     slash = host.find('/');
    if (slash != std::string_view::npos)
        host = host.substr(0, slash);
    const size_t dot = host.find('.');
    if (dot == std::string_view::npos || dot == 0)
        return {};
    return std::string(host.substr(0, dot));
}

} // namespace mcp
