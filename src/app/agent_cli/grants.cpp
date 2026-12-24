#include "app/agent_cli/grants.h"
#include "app/agent_cli/notify.h"

#include "base/file.h"
#include "prim/fn.h"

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

// What an applied request changes; empty for an unknown action.
std::string_view changed(json::Value request) {
    constexpr struct {
        std::string_view actions, field;
    } targets[] = {
        {"|send|edit|draft create|draft update|draft delete|reaction add|reaction remove|"
         "channel mark|channel join|channel leave|",
         "channel"},
        {"|groups join|groups leave|groups update|groups members|", "group"},
        {"|saved update|saved add|saved remove|", "item"},
    };
    const auto name = "|" + std::string(request["action"].str()) + "|";
    for (const auto &target : targets)
        if (target.actions.find(name) != std::string_view::npos)
            return request[target.field].str();
    // The whole workspace's: its grant lists the word "workspace".
    return name == "|groups create|" || name == "|saved clear-completed|" ? "workspace" : "";
}

// `rule` is true, a list of IDs or {"deny": [IDs]}.
bool inScope(json::Value rule, const prim::Fn<bool(std::string_view id)> &named) {
    if (rule.isBool())
        return rule.boolean();
    const bool deny    = rule.isObject() && rule.size() == 1 && rule["deny"].isArray();
    const auto entries = deny ? rule["deny"] : rule;
    if (!entries.isArray())
        return false;
    bool match = false;
    for (const auto entry : entries) {
        if (entry.str().empty())
            return false;
        match = match || named(entry.str());
    }
    return match != deny;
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

json::Value Grants::changes(std::string_view action) const {
    return _usable ? _rules.root()["workspaces"][_workspace][action] : json::Value();
}

bool Grants::permits(json::Value request) const {
    const auto action = request["action"].str();
    if (!enabled(action))
        return false;
    if (!request["apply"].boolean() && !request["send"].boolean())
        return true;
    const auto target = changed(request);
    return !target.empty() &&
           inScope(changes(action), [&](std::string_view id) { return id == target; });
}

bool Grants::mayDownload(json::Value file) const {
    return inScope(downloads(), [&](std::string_view id) {
        return id == file["id"].str() || shared(file, id);
    });
}

int64_t Grants::downloadLimit() const {
    const auto value = setting("download_limit_mib");
    const auto mib   = value.isInt() ? value.integer() : 0;
    return (mib < 1 || mib > kMaxDownloadBytes / kMiB ? 5 : mib) * kMiB;
}

} // namespace agent_cli
