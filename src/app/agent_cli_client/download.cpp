#include "app/agent_cli_client/client.h"
#include "base/process.h"
#include "base/file.h"
#include "base/crypto.h"

#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace cli {
Reply commandError(int code, json::Value result);
namespace {
class Job {
public:
    ~Job() {
        if (_dir) {
            // Never follow an entry supplied by the peer. An open spool survives unlink.
            for (const char *name :
                 {"request.json",
                  "processing.json",
                  "response.part",
                  "response.json",
                  "attachment.part",
                  "attachment.bin"})
                unlinkat(_dir.get(), name, 0);
        }
        if (_created)
            unlinkat(_root.get(), id.c_str(), AT_REMOVEDIR);
    }
    bool prepare() {
        std::string cache = base::env("MSGA_CACHE_DIR");
        if (cache.empty()) {
            auto xdg = base::env("XDG_CACHE_HOME");
            cache    = file::join(
                xdg.empty() ? file::join(base::env("HOME"), ".cache") : xdg, "msga/MSGA"
            );
        }
        if (!file::makeDirs(cache))
            return false;
        const auto parent = file::join(cache, "agent-cli");
        if (mkdir(parent.c_str(), 0700) && errno != EEXIST)
            return false;
        _root.reset(open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        id = crypto::randomHex(16);
        if (!privateFd(_root.get(), true) || id.empty() || mkdirat(_root.get(), id.c_str(), 0700))
            return false;
        _created = true;
        _dir.reset(
            openat(_root.get(), id.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)
        );
        return privateFd(_dir.get(), true);
    }
    bool publish(const std::string &request, Deadline until) const {
        const int flags = O_WRONLY | O_EXCL | O_CREAT | O_CLOEXEC | O_NOFOLLOW;
        Fd        reply(openat(_dir.get(), "response.part", flags, 0600));
        Fd        input(openat(_dir.get(), "request.json", flags, 0600));
        return reply && input && writeExact(input.get(), request.data(), request.size(), until);
    }
    Fd readFile(const char *name, size_t limit, size_t &size) const {
        Fd          fd(openat(_dir.get(), name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
        struct stat info{};
        if (!privateFd(fd.get(), false) || fstat(fd.get(), &info) || info.st_size < 0 ||
            uint64_t(info.st_size) > limit)
            return Fd();
        size = size_t(info.st_size);
        return fd;
    }
    std::string id;

private:
    Fd   _root, _dir;
    bool _created = false;
};
} // namespace
std::optional<Reply>
fetchDownload(Desktop &desktop, const std::string &workspace, const Command &cmd, Deadline until) {
    Job job;
    if (!job.prepare())
        return error(12, "local-command-directory-must-be-private");
    json::Writer request;
    const auto   remaining = std::chrono::ceil<std::chrono::seconds>(until - Clock::now()).count();
    request.beginObject()
        .key("v")
        .value(1)
        .key("expires")
        .value(int64_t(time(nullptr)) + remaining)
        .key("args")
        .beginObject()
        .key("workspace")
        .value(workspace)
        .key("action")
        .value("files download")
        .key("file")
        .value(cmd.file)
        .key("binary")
        .value(true)
        .endObject()
        .endObject();
    if (!job.publish(request.str(), until))
        return error(16, "request-could-not-be-written");
    json::Writer claim;
    claim.beginObject().key("action").value("claim").key("id").value(job.id).endObject();
    auto ack = desktop.query(claim.str(), until, false);
    if (!ack)
        return error(15, "desktop-result-unavailable");
    if (ack->code)
        return ack;
    json::Document info;
    if (!info.parse(std::move(ack->result)) || info.root()["status"].str() != "done")
        return error(16, "invalid-desktop-reply");
    size_t         length = 0;
    Fd             reply  = job.readFile("response.json", maxReply, length);
    std::string    wire(length, '\0');
    json::Document doc;
    if (!reply || !readExact(reply.get(), wire.data(), wire.size(), until) ||
        !decodeEnvelope(std::move(wire), doc))
        return error(16, "invalid-desktop-reply");
    const int  code   = int(doc.root()["code"].exactInteger());
    const auto result = doc.root()["result"];
    if (code) {
        if (code == 2 && result["reason"].str() == "invalid_catalog_request")
            return {}; // Older attachment protocol rejected this read before a GET.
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
