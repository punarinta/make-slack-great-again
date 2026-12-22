// What the user lets the command line do: agent-cli-permissions.json in MSGA's config
// directory. Without that file every read and preview is allowed, no change and no download.
#pragma once

#include "base/json.h"

#include <string>
#include <string_view>

namespace agent_cli {

constexpr int64_t kMiB              = 1024 * 1024;
constexpr int64_t kMaxDownloadBytes = 1024 * kMiB; // Slack's own limit for one file

class Grants {
public:
    // Reads the file afresh; usable() is false when it is damaged or others can write it.
    Grants(const std::string &configDir, std::string_view workspace);

    bool        usable() const { return _usable; }
    // "enabled_actions" can narrow the actions.
    bool        enabled(std::string_view action) const;
    // Previews need no grant. A change needs the workspace's own one for exactly this
    // action and conversation, group or saved item, or for "workspace".
    bool        permits(json::Value request) const;
    json::Value changes(std::string_view action) const;
    // The grant for downloads, the workspace's own before the one under "*".
    json::Value downloads() const { return setting("files download"); }
    // Slack's own description of a file must match the grant, by its ID or a share.
    bool        mayDownload(json::Value file) const;
    // "download_limit_mib", 1 to 1024; otherwise 5 MiB.
    int64_t     downloadLimit() const;

private:
    json::Value setting(std::string_view key) const;

    json::Document _rules;
    std::string    _workspace;
    bool           _usable;
};

} // namespace agent_cli
