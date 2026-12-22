#include "app/agent_cli/notify.h"
#include "app/agent_cli_client/catalog.h"
#include "app/agent_cli_client/client.h"
#include "app/agent_cli_client/environment.h"
#include "app/agent_cli_client/input.h"
#include "app/identity.h"
#include "base/crypto.h"
#include "base/file.h"
#include "base/time.h"
#include "plat/instance.h"

#include <algorithm>
#include <thread>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace cli {
std::optional<Command> fastCommand(const Args &words) {
    if (words.empty())
        return {};
    Command cmd{};
    if (words[0] == "status")
        cmd.kind = Command::Status;
    else if (words[0] == "workspaces")
        cmd.kind = Command::Workspaces;
    else
        return {};
    bool live = false;
    for (size_t i = 1; i < words.size(); ++i) {
        const std::string_view word = words[i];
        if (word == "--live" && cmd.kind == Command::Status) {
            live = true;
            continue;
        }
        const auto       eq  = word.find('=');
        const auto       key = word.substr(0, eq);
        std::string_view value;
        if (!optionValue(words, i, eq, value))
            return {};
        if (key == "--workspace" && cmd.kind != Command::Workspaces)
            cmd.workspace = value;
        else if (key == "--timeout") {
            int seconds = 0;
            if (!parseInteger(value, seconds) || seconds <= 0)
                return {};
            cmd.timeout = std::min(seconds, 3600);
        } else
            return {}; // Includes startup, cache access, and aliases.
    }
    if (cmd.kind == Command::Status && !live)
        return {};
    cmd.arguments = words;
    return cmd;
}
namespace {
constexpr size_t maxReply = 10 * 1024 * 1024;

// One request's private directory, gone with this object.
class Job {
public:
    ~Job() {
        if (!_path.empty())
            file::removeTree(_path);
#ifndef _WIN32
        if (_lock >= 0)
            ::close(_lock);
#endif
    }
    bool prepare() {
        const auto cache = cacheDirectory(), root = file::join(cache, "agent-cli");
        if (!file::makeDirs(cache) || (!makeDir(root) && !file::exists(root)) ||
            !agent_cli::privatePath(root, true))
            return false;
        // What a killed caller left behind. A request lives an hour at most.
        std::vector<file::DirEntry> entries;
        file::listDir(root, &entries);
        for (const auto &entry : entries)
            if (agent_cli::validRequestId(entry.name) && entry.mtime < base::nowSecs() - 7200)
                file::removeTree(file::join(root, entry.name));
        id              = crypto::randomHex(16);
        const auto path = file::join(root, id);
        if (id.empty() || !makeDir(path))
            return false;
        _path = path;
        return true;
    }
    bool publish(const std::string &request) {
        if (!file::writeAtomic(file::join(_path, "response.part"), "", 0600, false) ||
            !file::writeAtomic(requestFile(), request, 0600, false))
            return false;
#ifndef _WIN32
        // The desktop drops the request once this process, and so this lock, is gone.
        _lock = ::open(requestFile().c_str(), O_RDONLY | O_CLOEXEC);
        return _lock >= 0 && ::flock(_lock, LOCK_EX | LOCK_NB) == 0;
#else
        return true;
#endif
    }
    // Taken back before the desktop claimed it.
    bool withdraw() const { return file::remove(requestFile()); }
    // The desktop puts a finished reply in place whole.
    bool reply(std::string &bytes) const {
        const auto path = file::join(_path, "response.json");
        return file::exists(path) && file::readRange(path, 0, maxReply + 1, &bytes);
    }
    std::string id;

private:
    static bool makeDir(const std::string &path) {
#ifdef _WIN32
        return file::makeDirs(path);
#else
        return file::makeDir(path, 0700);
#endif
    }
    std::string requestFile() const { return file::join(_path, "request.json"); }

    std::string _path;
    int         _lock = -1;
};

// The desktop serves a few launches at a time and turns more away, so callers
// started together wait their turn for about a second.
bool announce(const std::string &id, Deadline until) {
    const auto key = identity::instanceKey();
    for (int wait = 10;; wait *= 2) {
        if (plat::forwardToInstance(key, {std::string(agent_cli::kNotifyArg) + id}))
            return true;
        if (wait > 640 || Clock::now() >= until || !plat::instanceRunning(key))
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(wait));
    }
}
} // namespace

Reply askDesktop(std::string_view args, Deadline until, bool change) {
    const auto left = std::chrono::ceil<std::chrono::seconds>(until - Clock::now()).count();
    if (left <= 0)
        return error(15, "deadline-expired-before-request");
    const auto request = R"({"v":1,"expires":)" + std::to_string(base::nowSecs() + left) +
                         R"(,"args":)" + std::string(args) + "}";
    if (request.size() > agent_cli::kMaxRequest)
        return error(2, "request-too-large");
    Job job;
    if (!job.prepare())
        return error(12, "local-command-directory-must-be-private");
    if (!job.publish(request))
        return error(16, "request-could-not-be-written");
    if (!announce(job.id, until))
        return error(change && !job.withdraw() ? 31 : 11, "desktop-not-available");
    std::string bytes;
    while (!job.reply(bytes)) {
        if (Clock::now() >= until)
            return error(change ? 31 : 15, "desktop-result-unavailable");
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    json::Document doc;
    const auto     root =
        bytes.size() <= maxReply && doc.parse(std::move(bytes)) ? doc.root() : json::Value();
    if (root["v"].integer() != 1 || !root["code"].isInt() || !root["result"].isObject())
        return error(change ? 31 : 16, "invalid-desktop-reply");
    return {int(root["code"].integer()), json::write(root["result"])};
}
Reply commandError(int code, json::Value data) {
    const auto state = code == 31 ? "unknown" : code == 32 ? "done_unverified" : "not_done";
    if (data["status"].str() != state)
        return error(16, "invalid-desktop-result");
    json::Writer w;
    w.beginObject().key("error").value(data["reason"].str("desktop-command-failed"));
    for (auto field : data)
        if (field.key() != "error" && field.key() != "untrusted_slack_content")
            w.key(field.key()).value(field);
    w.key("untrusted_slack_content").value(true);
    return {code, w.endObject().take()};
}
Reply desktopError(int code, json::Value data) {
    return data.has("error") ? Reply(code, json::write(data)) : commandError(code, data);
}
Reply runDesktop(const Command &cmd, Deadline until) {
    json::Document           listed;
    std::vector<json::Value> selected;
    if (validId(cmd.workspace, "TE")) {
        listed.parse(R"({"id":")" + cmd.workspace + R"(","name":"","host":""})");
        selected = {listed.root()};
    } else if (auto failure = listWorkspaces(cmd.workspace, nullptr, until, listed, selected))
        return std::move(*failure);
    json::Writer result;
    result.beginObject();
    if (cmd.kind == Command::Workspaces) {
        result.key("workspaces").beginArray();
        for (auto team : selected)
            result.value(team);
        return {0, result.endArray().endObject().take()};
    }
    result.key("source").value("live").key("msga_running").value(true).key("workspaces");
    result.beginArray();
    for (auto team : selected)
        result.value(team["id"]);
    result.endArray().key("workspace_details").beginArray();
    for (auto team : selected) {
        json::Document identity;
        if (auto failure = signedIn(team["id"].str(), until, identity))
            return std::move(*failure);
        result.beginObject();
        for (auto field : team)
            result.key(field.key()).value(field);
        result.key("identity").value(identity.root()).endObject();
    }
    return {selected.empty() ? 12 : 0, result.endArray().endObject().take()};
}
} // namespace cli
