// The gate policy parser and the two predicates the server reads.
#include "app/mcp/gates.h"

#include "app/mcp/tools.h"
#include "base/str.h"

#include <cstdint>
#include <string_view>
#include <vector>

namespace mcp {

namespace {

// A parsed gate policy. `Off` is the default (and what a read-only group
// resolves to); a mixed allow+deny list is invalid and fails safe to Off.
struct Policy {
    enum Kind : uint8_t { Off, All, Allow, Deny } kind = Off;
    std::vector<std::string_view> ids; // the allowlist or denylist entries
};

Policy parsePolicy(std::string_view raw) {
    Policy                 p;
    const std::string_view t = str::trim(raw);
    if (t.empty() || str::iequals(t, "false") || t == "0" || str::iequals(t, "no") ||
        str::iequals(t, "off"))
        return p; // Off
    if (str::iequals(t, "true") || t == "1" || str::iequals(t, "yes") || str::iequals(t, "on")) {
        p.kind = Policy::All;
        return p;
    }

    bool anyAllow = false;
    bool anyDeny  = false;
    for (std::string_view part : str::split(t, ',')) {
        const std::string_view entry = str::trim(part);
        if (entry.empty())
            continue;
        if (entry.front() == '!') {
            const std::string_view id = str::trim(entry.substr(1));
            if (id.empty())
                continue; // a bare "!" is not an entry
            anyDeny = true;
            p.ids.push_back(id);
        } else {
            anyAllow = true;
            p.ids.push_back(entry);
        }
    }
    if (anyAllow && anyDeny) {
        // Mixing the two is a configuration error; fail safe to Off.
        p.ids.clear();
        return p;
    }
    p.kind = anyDeny ? Policy::Deny : anyAllow ? Policy::Allow : Policy::Off;
    return p;
}

bool contains(const std::vector<std::string_view> &ids, std::string_view id) {
    for (std::string_view e : ids)
        if (e == id)
            return true;
    return false;
}

// The policy text for a group key (tools::Row::gate); "" for a read-only or
// unknown group.
std::string_view policyText(const Gates &g, std::string_view group) {
    if (group == "add-message")
        return g.addMessage;
    if (group == "reaction")
        return g.reaction;
    if (group == "mark")
        return g.mark;
    if (group == "attachment")
        return g.attachment;
    if (group == "channel-membership")
        return g.channelMembership;
    if (group == "usergroups-write")
        return g.usergroupsWrite;
    if (group == "saved-write")
        return g.savedWrite;
    return {};
}

// Groups whose effect is workspace-wide, so a per-channel list cannot scope
// them; only on-everywhere enables them (a hand-edited list fails closed).
bool workspaceWide(std::string_view group) {
    return group == "usergroups-write";
}

// Whether `enabledTools` (a comma list) names `toolName`; empty entries are
// ignored.
bool inEnabledTools(std::string_view enabledTools, std::string_view toolName) {
    for (std::string_view part : str::split(enabledTools, ','))
        if (str::trim(part) == toolName)
            return true;
    return false;
}

} // namespace

bool Gates::toolEnabled(std::string_view toolName) const {
    const tools::Row *row = tools::find(toolName);
    if (!row)
        return false;
    // A gated tool needs its group on; a read-only tool (gate "") is exempt.
    if (row->gate[0] != '\0') {
        const Policy p = parsePolicy(policyText(*this, row->gate));
        if (p.kind == Policy::Off)
            return false;
        // A workspace-wide group cannot be scoped by a channel list.
        if (workspaceWide(row->gate) && p.kind != Policy::All)
            return false;
    }
    // A non-empty allowlist intersects: a tool it does not name is off. This
    // is deliberately strict: a gated tool needs both its group on and a place
    // in the list, so the allowlist can narrow the surface, never widen it.
    if (!str::trim(enabledTools).empty() && !inEnabledTools(enabledTools, toolName))
        return false;
    return true;
}

bool Gates::channelAllowed(std::string_view group, std::string_view channelId) const {
    const Policy p = parsePolicy(policyText(*this, group));
    switch (p.kind) {
    case Policy::Off: // an off group allows no channel (defense in depth)
        return false;
    case Policy::All:
        return true;
    case Policy::Allow:
        return contains(p.ids, channelId);
    case Policy::Deny:
        return !contains(p.ids, channelId);
    }
    return false;
}

bool Gates::groupEnabled(std::string_view group) const {
    const Policy p = parsePolicy(policyText(*this, group));
    if (p.kind == Policy::Off)
        return false;
    // A workspace-wide group is on only when it is on-everywhere.
    if (workspaceWide(group) && p.kind != Policy::All)
        return false;
    return true;
}

bool Gates::groupUnrestricted(std::string_view group) const {
    return parsePolicy(policyText(*this, group)).kind == Policy::All;
}

} // namespace mcp
