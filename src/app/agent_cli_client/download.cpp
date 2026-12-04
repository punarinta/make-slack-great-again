#include "app/agent_cli_client/client.h"
#include "app/agent_cli_client/environment.h"
#include "app/agent_cli_client/file_access.h"
#include "base/process.h"
#include "base/file.h"
#include "base/crypto.h"
#include "app/agent_cli/notify.h"
#include "app/identity.h"
#include "plat/instance.h"

#include <algorithm>
#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <sys/stat.h>
#include <thread>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#include "base/winstr.h"
#else
#include <unistd.h>
#endif

namespace cli {
namespace {
constexpr const char *jobFiles[] = {
    "request.json",
    "processing.json",
    "response.part",
    "response.json",
    "attachment.part",
    "attachment.bin",
    "canceled"
};

void pruneAbandoned(const std::string &root) {
    // An active job's lease is at most an hour. Leave unfamiliar files alone.
    std::vector<file::DirEntry> entries;
    file::listDir(root, &entries);
    const int64_t cutoff = int64_t(time(nullptr)) - 7200;
    for (const auto &entry : entries) {
        if (!entry.isDir || entry.mtime >= cutoff || entry.name.size() != 32 ||
            entry.name.find_first_not_of("0123456789abcdef") != std::string::npos)
            continue;
        const auto path = file::join(root, entry.name);
        if (!privateDirectory(path))
            continue;
        std::vector<file::DirEntry> parts;
        if (!file::listDir(path, &parts) || std::ranges::any_of(parts, [](const auto &part) {
                return part.isDir || std::ranges::find(jobFiles, part.name) == std::end(jobFiles);
            }))
            continue;
        for (const auto &part : parts)
            file::remove(file::join(path, part.name));
        file::remove(path);
    }
}

class Job {
public:
    ~Job() {
#ifdef _WIN32
        if (!_created)
            return;
        for (const auto *name : jobFiles)
            file::remove(file::join(_path, name));
        RemoveDirectoryW(base::widePath(_path).c_str());
#else
        if (_dir) {
            // Never follow an entry supplied by the peer. An open spool survives unlink.
            for (const auto *name : jobFiles)
                unlinkat(_dir.get(), name, 0);
        }
        if (_created)
            unlinkat(_root.get(), id.c_str(), AT_REMOVEDIR);
#endif
    }
    bool prepare() {
        const auto cache = cacheDirectory();
        if (!file::makeDirs(cache))
            return false;
        const auto parent = file::join(cache, "agent-cli");
#ifdef _WIN32
        if (!file::makeDirs(parent) || !privateDirectory(parent))
            return false;
        pruneAbandoned(parent);
        id = crypto::randomHex(16);
        if (id.empty())
            return false;
        _path    = file::join(parent, id);
        _created = CreateDirectoryW(base::widePath(_path).c_str(), nullptr) != 0;
        return _created;
#else
        if (mkdir(parent.c_str(), 0700) && errno != EEXIST)
            return false;
        _root.reset(open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (!privateFd(_root.get(), true))
            return false;
        pruneAbandoned(parent);
        id = crypto::randomHex(16);
        if (id.empty() || mkdirat(_root.get(), id.c_str(), 0700))
            return false;
        _created = true;
        _dir.reset(
            openat(_root.get(), id.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)
        );
        return privateFd(_dir.get(), true);
#endif
    }
    bool publish(const std::string &request, Deadline until) const {
#ifdef _WIN32
        auto reply = openNewFile(file::join(_path, "response.part"));
        auto input = openNewFile(file::join(_path, "request.json"));
#else
        const int flags = O_WRONLY | O_EXCL | O_CREAT | O_CLOEXEC | O_NOFOLLOW;
        Fd        reply(openat(_dir.get(), "response.part", flags, 0600));
        Fd        input(openat(_dir.get(), "request.json", flags, 0600));
#endif
        return reply && input && writeExact(input.get(), request.data(), request.size(), until);
    }
    Fd readFile(const char *name, size_t limit, size_t &size) const {
#ifdef _WIN32
        auto       fd     = openPrivateFile(file::join(_path, name));
        const auto length = fd ? _filelengthi64(fd.get()) : -1;
#else
        Fd          fd(openat(_dir.get(), name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
        struct stat info{};
        const auto  length =
            privateFd(fd.get(), false) && fstat(fd.get(), &info) == 0 ? info.st_size : -1;
#endif
        if (length < 0 || uint64_t(length) > limit)
            return Fd();
        size = size_t(length);
        return fd;
    }
    std::string id;

private:
#ifdef _WIN32
    std::string _path;
#else
    Fd _root, _dir;
#endif
    bool _created = false;
};
std::optional<Reply> exchangeJob(
    Desktop        &desktop,
    const Job      &job,
    json::Value     args,
    Deadline        until,
    json::Document &response,
    bool            change,
    bool            notifier = false
) {
    const auto remaining = std::chrono::ceil<std::chrono::seconds>(until - Clock::now()).count();
    if (remaining <= 0)
        return error(15, "deadline-expired-before-request");
    json::Writer request;
    request.beginObject()
        .key("v")
        .value(1)
        .key("expires")
        .value(int64_t(time(nullptr)) + remaining)
        .key("args")
        .value(args)
        .endObject();
    if (request.str().size() > maxRequest)
        return error(2, "request-too-large");
    if (!job.publish(request.str(), until))
        return error(16, "request-could-not-be-written");

    size_t length = 0;
    Fd     reply;
    if (notifier) {
        // The running desktop takes the opaque ID on its instance channel.
        // MSGA_EXECUTABLE names another program to deliver it instead.
        const auto notice     = std::string(agent_cli::kNotifyArg) + job.id;
        const auto executable = base::env("MSGA_EXECUTABLE");
        bool       timedOut   = false;
        if (executable.empty()) {
            if (!plat::forwardToInstance(identity::instanceKey(), {notice}))
                return error(change ? 31 : 11, "desktop-did-not-claim-request");
        } else {
            const auto budget = std::max<int64_t>(
                1,
                std::min<int64_t>(
                    8000,
                    std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now())
                        .count()
                )
            );
            const auto process =
                base::run(executable, {notice}, {.timeoutMs = int(budget), .here = true});
            if (!process.started)
                return error(11, "desktop-did-not-claim-request");
            if (!process.timedOut && process.code != 0)
                return error(change ? 31 : 11, "desktop-did-not-claim-request");
            timedOut = process.timedOut;
        }
        while (Clock::now() < until) {
            reply = job.readFile("response.json", maxReply, length);
            if (reply)
                break;
            if (timedOut)
                return error(change ? 31 : 15, "desktop-result-unavailable");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!reply)
            return error(change ? 31 : 15, "desktop-result-unavailable");
    } else {
        json::Writer claim;
        claim.beginObject().key("action").value("claim").key("id").value(job.id).endObject();
        auto ack = desktop.query(claim.str(), until, false);
        if (!ack || ack->code)
            return change ? error(31, "desktop-result-unavailable")
                          : (ack ? std::move(*ack) : error(15, "desktop-result-unavailable"));
        json::Document info;
        if (!info.parse(std::move(ack->result)) || info.root()["status"].str() != "done")
            return error(change ? 31 : 16, "invalid-desktop-reply");
        reply = job.readFile("response.json", maxReply, length);
    }
    std::string wire(length, '\0');
    if (!reply || !readExact(reply.get(), wire.data(), wire.size(), until) ||
        !decodeEnvelope(std::move(wire), response))
        return error(change ? 31 : 16, "invalid-desktop-reply");
    return {};
}

} // namespace

std::optional<Reply>
submitJob(Desktop &desktop, std::string request, Deadline until, bool change, bool notifier) {
    // An older primary rejects the read-only negotiation before any action is
    // dispatched. A missing reply after a claim never triggers a second send.
    if (!notifier && !desktop.hasSocket()) {
        if (!Desktop::streams() || !base::env("MSGA_EXECUTABLE").empty())
            notifier = true;
        else {
            auto probe = desktop.query("{\"action\":\"workspaces\"}", until);
            if (!probe || probe->code)
                return probe;
            notifier = !desktop.hasSocket();
        }
    }
    json::Document args;
    if (!args.parse(std::move(request)) || !args.root().isObject())
        return error(2, "invalid-desktop-command");
    Job job;
    if (!job.prepare())
        return error(12, "local-command-directory-must-be-private");
    json::Document response;
    if (auto failure = exchangeJob(desktop, job, args.root(), until, response, change, notifier))
        return failure;
    return Reply(
        int(response.root()["code"].exactInteger()), json::write(response.root()["result"])
    );
}

std::optional<Reply>
fetchDownload(Desktop &desktop, const std::string &workspace, const Command &cmd, Deadline until) {
    Job job;
    if (!job.prepare())
        return error(12, "local-command-directory-must-be-private");
    json::Writer args;
    args.beginObject()
        .key("workspace")
        .value(workspace)
        .key("action")
        .value("files download")
        .key("file")
        .value(cmd.file)
        .key("binary")
        .value(true)
        .endObject();
    json::Document request, doc;
    request.parse(args.take());
    const bool notifier = !desktop.hasSocket();
    if (auto failure = exchangeJob(desktop, job, request.root(), until, doc, false, notifier))
        return failure;
    const int  code   = int(doc.root()["code"].exactInteger());
    const auto result = doc.root()["result"];
    if (code) {
        if (code == 2 && result["reason"].str() == "invalid_catalog_request") {
            // The older desktop confirmed that it rejected the transfer before a GET.
            if (cmd.out.empty())
                return {};
            json::Writer retry;
            retry.beginObject()
                .key("workspace")
                .value(workspace)
                .key("action")
                .value("files download")
                .key("file")
                .value(cmd.file)
                .endObject();
            auto response = submitJob(desktop, retry.take(), until);
            if (!response)
                return error(15, "desktop-result-unavailable");
            json::Document body;
            if (!body.parse(std::move(response->result)))
                return error(16, "invalid-file-response");
            if (response->code)
                return body.root().has("error") ? Reply(response->code, json::write(body.root()))
                                                : commandError(response->code, body.root());
            return saveLegacyDownload(body.root(), cmd, until);
        }
        return commandError(code, result);
    }
    if (!validDownload(result, cmd.file, workspace))
        return error(16, "invalid-file-response");
    size_t spoolSize = 0;
    Fd     spool     = job.readFile("attachment.bin", maxAttachment, spoolSize);
    if (!spool || int64_t(spoolSize) != result["size"].exactInteger())
        return error(16, "invalid-attachment-spool");
    Reply found(0, json::write(result));
    found.attachment = std::move(spool);
    return found;
}
} // namespace cli
