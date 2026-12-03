#include "app/agent_cli/request.h"
#include "app/agent_cli/notify.h"

#include "base/file.h"
#include "base/time.h"

#include <cstdio>
#include <algorithm>
#include <vector>
#ifdef _WIN32
#include "base/winstr.h"
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace agent_cli {
namespace {
bool privatePath(const std::string &path, bool directory) {
#ifdef _WIN32
    // The account's LocalAppData/profile ACL protects the request and config.
    const DWORD attrs = GetFileAttributesW(base::widePath(path).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_REPARSE_POINT) &&
           bool(attrs & FILE_ATTRIBUTE_DIRECTORY) == directory;
#else
    struct stat s{};
    return ::lstat(path.c_str(), &s) == 0 && s.st_uid == ::geteuid() && !(s.st_mode & 0077) &&
           (directory ? S_ISDIR(s.st_mode) : S_ISREG(s.st_mode));
#endif
}

bool claim(const std::string &from, const std::string &to) {
#ifdef _WIN32
    return MoveFileW(base::widePath(from).c_str(), base::widePath(to).c_str()) != 0;
#else
    return ::rename(from.c_str(), to.c_str()) == 0;
#endif
}

// Scope real writes by the resource whose state they change. Whole-workspace
// operations need the literal "workspace" entry. Unknown actions fail closed.
std::string_view writeTarget(json::Value r) {
    const auto action = r["action"].str();
    if (action == "send" || action == "draft create" || action == "draft update" ||
        action == "draft delete" || action == "reaction add" || action == "reaction remove" ||
        action == "channel mark" || action == "channel join" || action == "channel leave")
        return r["channel"].str();
    if (action == "groups join" || action == "groups leave" || action == "groups update" ||
        action == "groups members")
        return r["group"].str();
    if (action == "saved update")
        return r["item"].str();
    if (action == "groups create" || action == "saved clear-completed")
        return "workspace";
    return {};
}

bool readRules(const std::string &configDir, json::Document &doc) {
    const auto path = file::join(configDir, "agent-cli-permissions.json");
    if (configDir.empty() || !file::exists(path))
        return true; // The default permits reads and previews.
    std::string text;
    return privatePath(path, false) && file::readRange(path, 0, 65537, &text) &&
           text.size() <= 65536 && doc.parse(std::move(text)) && doc.root()["v"].integer() == 1 &&
           doc.root()["workspaces"].isObject();
}

bool actionEnabled(json::Value workspace, std::string_view action) {
    const auto actions = workspace["enabled_actions"];
    if (!actions.exists())
        return true;
    if (actions.isArray())
        for (const auto item : actions)
            if (item.isString() && item.str() == action)
                return true;
    return false;
}

bool scopeAllowed(json::Value rule, const std::vector<std::string_view> &targets) {
    if (rule.isBool())
        return rule.boolean();
    const bool deny    = rule.isObject() && rule.size() == 1 && rule["deny"].isArray();
    const auto entries = deny ? rule["deny"] : rule;
    if (!entries.isArray())
        return false;
    bool match = false;
    for (const auto id : entries) {
        if (!id.isString() || id.str().empty())
            return false;
        if (std::find(targets.begin(), targets.end(), id.str()) != targets.end())
            match = true;
    }
    return deny ? !match : match;
}
} // namespace

std::shared_ptr<Request> takeRequest(const std::string &cacheDir, std::string_view id) {
    if (cacheDir.empty() || !validRequestId(id))
        return {};
    const auto root  = file::join(cacheDir, "agent-cli");
    const auto dir   = file::join(root, id);
    const auto inbox = file::join(dir, "request.json");
    const auto taken = file::join(dir, "processing.json");
    if (!privatePath(root, true) || !privatePath(dir, true) || !privatePath(inbox, false) ||
        !claim(inbox, taken))
        return {};
    auto req       = std::make_shared<Request>();
    req->directory = dir;
    std::string body;
    if (!file::readRange(taken, 0, 96 * 1024 + 1, &body) || body.size() > 96 * 1024 ||
        !req->document.parse(std::move(body)) || req->document.root()["v"].integer() != 1 ||
        !req->document.root()["args"].isObject())
        return {};
    // The in-flight marker contains no message text after the desktop has read it.
    if (!file::overwrite(taken, ""))
        return {};
    req->deadline = req->document.root()["expires"].integer();
    return req->active() ? req : nullptr;
}

bool Request::active() const {
    const auto now = base::nowSecs();
    return deadline >= now && deadline <= now + 3601 && privatePath(directory, true) &&
           privatePath(file::join(directory, "processing.json"), false);
}

void Request::finish(const Result &result) const {
    if (!active())
        return;
    json::Document parsed;
    if (!parsed.parse(result.json))
        return;
    json::Writer out;
    out.beginObject()
        .key("v")
        .value(int64_t(1))
        .key("code")
        .value(int64_t(result.code))
        .key("result")
        .value(parsed.root())
        .endObject();
    const auto part = file::join(directory, "response.part");
    if (privatePath(part, false) && file::overwrite(part, out.take()))
        claim(part, file::join(directory, "response.json"));
}

bool permitted(const std::string &configDir, json::Value request) {
    json::Document rules;
    if (!readRules(configDir, rules))
        return false;
    const auto workspace = rules.root()["workspaces"][request["workspace"].str()];
    const auto action    = request["action"].str();
    if (!actionEnabled(workspace, action))
        return false;
    if (!request["apply"].boolean() && !request["send"].boolean())
        return true;
    const auto target = writeTarget(request);
    return !target.empty() && scopeAllowed(workspace[action], {target});
}

bool permittedFile(const std::string &configDir, json::Value request, json::Value file) {
    const auto     id = request["file"].str();
    json::Document rules;
    if (request["action"].str() != "files download" || id.empty() || id != file["id"].str() ||
        !readRules(configDir, rules))
        return false;
    const auto workspace = rules.root()["workspaces"][request["workspace"].str()];
    if (!actionEnabled(workspace, "files download"))
        return false;
    std::vector<std::string_view> targets{id};
    for (const auto key : {"channels", "groups", "ims"})
        for (const auto channel : file[key])
            if (!channel.str().empty())
                targets.push_back(channel.str());
    for (const auto key : {"public", "private"})
        for (const auto share : file["shares"][key])
            targets.push_back(share.key());
    const auto specific = workspace["files download"];
    const auto rule =
        specific.exists() ? specific : rules.root()["workspaces"]["*"]["files download"];
    return scopeAllowed(rule, targets);
}
} // namespace agent_cli
