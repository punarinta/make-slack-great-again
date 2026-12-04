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
    // Advertise schemas without their prose descriptions (see tools::schemaJson):
    // a harness that loads every schema up front can pair this with a skill
    // that explains the tools instead, and spend far fewer prompt tokens.
    bool        compactSchemas = false;

    // True when `toolName` may be advertised and run: a read-only tool is
    // always enabled, a gated tool needs its group on, and a non-empty
    // `enabledTools` allowlist must also name it.
    bool toolEnabled(std::string_view toolName) const;

    // True when `channelId` passes `group`'s policy: on-everywhere, in the
    // allowlist, or not in the denylist. An off group (or one with no policy)
    // allows no channel.
    bool channelAllowed(std::string_view group, std::string_view channelId) const;

    // True when `group`'s policy is on at all, whatever channels it names.
    // A workspace-wide group (usergroups-write) is on only when it is
    // on-everywhere: a channel list cannot scope it, so a list reads as off.
    bool groupEnabled(std::string_view group) const;

    // True when `group`'s policy is on-everywhere (true/1/yes/on) and so
    // unrestricted. `saved_clear_completed`, which names no channel, needs
    // this: a list leaves it enabled but unscoped.
    bool groupUnrestricted(std::string_view group) const;
};

} // namespace mcp
