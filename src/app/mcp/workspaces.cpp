#include "app/mcp/workspaces.h"

#include <algorithm>
#include <cctype>

namespace mcp {

namespace {

bool iequals(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) ==
                      std::tolower(static_cast<unsigned char>(y));
           });
}

} // namespace

const Workspace *matchWorkspace(const std::vector<Workspace> &all, std::string_view selector) {
    if (selector.empty())
        return nullptr;
    for (const Workspace &w : all)
        if (w.key == selector || w.teamId == selector)
            return &w;
    for (const Workspace &w : all)
        if (iequals(w.slug, selector))
            return &w;
    for (const Workspace &w : all)
        if (iequals(w.name, selector))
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
