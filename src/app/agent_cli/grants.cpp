#include "app/agent_cli/grants.h"
#include "app/agent_cli/notify.h"

#include "base/file.h"

namespace agent_cli {
namespace {

bool shared(json::Value file, std::string_view id) {
    for (const char *key : {"channels", "groups", "ims"})
        for (const auto channel : file[key])
            if (channel.str() == id)
                return true;
    for (const char *key : {"public", "private"})
        if (file["shares"][key].has(id))
            return true;
    return false;
}

} // namespace

Grants::Grants(const std::string &configDir, std::string_view workspace) : _workspace(workspace) {
    const auto  path = file::join(configDir, "agent-cli-permissions.json");
    std::string text;
    _usable = !file::exists(path) ||
              (privatePath(path, false) && file::readRange(path, 0, 65537, &text) &&
               text.size() <= 65536 && _rules.parse(std::move(text)) &&
               _rules.root()["v"].integer() == 1 && _rules.root()["workspaces"].isObject());
}

json::Value Grants::setting(std::string_view key) const {
    if (!_usable)
        return {};
    const auto all = _rules.root()["workspaces"];
    const auto own = all[_workspace][key];
    return own.exists() ? own : all["*"][key];
}

bool Grants::enabled(std::string_view action) const {
    const auto actions = _rules.root()["workspaces"][_workspace]["enabled_actions"];
    if (!_usable || !actions.exists())
        return _usable;
    for (const auto item : actions)
        if (item.str() == action)
            return true;
    return false;
}

bool Grants::mayDownload(json::Value file) const {
    const auto rule = downloads();
    if (rule.isBool())
        return rule.boolean();
    const bool deny    = rule.isObject() && rule.size() == 1 && rule["deny"].isArray();
    const auto entries = deny ? rule["deny"] : rule;
    if (!entries.isArray())
        return false;
    bool match = false;
    for (const auto entry : entries) {
        const auto id = entry.str();
        if (id.empty())
            return false;
        match = match || id == file["id"].str() || shared(file, id);
    }
    return match != deny;
}

int64_t Grants::downloadLimit() const {
    const auto value = setting("download_limit_mib");
    const auto mib   = value.isInt() ? value.integer() : 0;
    return (mib < 1 || mib > kMaxDownloadBytes / kMiB ? 5 : mib) * kMiB;
}

} // namespace agent_cli
