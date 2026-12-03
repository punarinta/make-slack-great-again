// The MCP server's write gates (Settings → System → MCP server). Gate text is
// "" / "false" / "0" / "no" for off; "true" / "1" / "yes" for on everywhere;
// a comma list ("C1,C2") is a channel allowlist; a "!"-prefixed list ("!C3")
// is a channel denylist. The read-only tools carry
// no gate (tools::Row::gate == "") and are always advertised.
//
// `enabledTools`, when non-empty, is an explicit allowlist that pins the whole
// surface down: only the named tools survive, read-only ones included.
#pragma once

#include <string>
#include <string_view>

namespace mcp {

class Gates {
public:
    // Gate policy text, one per write group (the tools::Row::gate keys).
    std::string addMessage;        // "add-message"
    std::string reaction;          // "reaction"
    std::string mark;              // "mark"
    std::string attachment;        // "attachment"
    std::string channelMembership; // "channel-membership"
    std::string usergroupsWrite;   // "usergroups-write"
    std::string savedWrite;        // "saved-write"
    // Optional explicit tool allowlist (comma separated); "" = no pinning.
    std::string enabledTools;

    // True when `toolName` may be advertised and run: a read-only tool is
    // always enabled, a gated tool needs its group on, and a non-empty
    // `enabledTools` allowlist must also name it.
    bool toolEnabled(std::string_view toolName) const;

    // True when `channelId` passes `group`'s policy: on-everywhere, in the
    // allowlist, or not in the denylist. A group with no policy allows all.
    bool channelAllowed(std::string_view group, std::string_view channelId) const;

    // True when `group`'s policy is on at all (true/1/yes or a list), whatever
    // channels it names. `usergroups_me`'s join/leave use this: the group is a
    // plain on/off switch there, not a per-channel policy.
    bool groupEnabled(std::string_view group) const;
};

} // namespace mcp
