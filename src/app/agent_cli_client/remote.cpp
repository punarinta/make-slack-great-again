#include "app/agent_cli_client/client.h"
#include "app/agent_cli_client/cache.h"
#include "app/agent_cli_client/catalog.h"
#include "base/process.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace cli {
namespace {
constexpr std::string_view sshHello = "MSGA1";
const int noNativeRead              = 95; // Private SSH protocol only, never a public command exit.
bool      aliasChar(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}
} // namespace
std::optional<Reply> desktopHost(std::string &host) {
    if (std::getenv("MSGA_SSH_HOST")) {
        host = base::env("MSGA_SSH_HOST");
    } else {
        auto base = base::env("XDG_CONFIG_HOME");
        if (base.empty())
            base = base::env("HOME") + "/.config";
        Fd fd(open(
            (base + "/msga-slack/ssh-host").c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW
        ));
        if (!fd && errno == ENOENT) {
            host.clear();
            return {};
        }
        struct stat info{};
        if (!privateFd(fd.get(), false) || fstat(fd.get(), &info) || info.st_size > 256)
            return error(10, "invalid-ssh-host-file");
        char          data[257]{};
        const ssize_t size = read(fd.get(), data, sizeof data);
        if (size < 0 || size != info.st_size)
            return error(10, "invalid-ssh-host-file");
        host.assign(data, size_t(size));
        const auto first = host.find_first_not_of(" \r\n\t");
        host             = first == host.npos
                               ? ""
                               : host.substr(first, host.find_last_not_of(" \r\n\t") - first + 1);
    }
    if (!host.empty() &&
        (!aliasChar(host.front()) || !std::all_of(host.begin() + 1, host.end(), [](char c) {
            return aliasChar(c) || c == '.' || c == '@' || c == '-';
        })))
        return error(2, "invalid-ssh-alias");
    return {};
}
Remote::~Remote() {
    close();
}
void Remote::close() {
    _input.reset();
    _output.reset();
    if (_pid > 0) {
        kill(_pid, SIGTERM);
        while (waitpid(_pid, nullptr, 0) < 0 && errno == EINTR) {
        }
        _pid = -1;
    }
}
namespace {
bool openPipe(int (&ends)[2]) {
#ifdef __linux__
    return pipe2(ends, O_CLOEXEC) == 0;
#else
    if (pipe(ends) != 0)
        return false;
    if (fcntl(ends[0], F_SETFD, FD_CLOEXEC) != 0 || fcntl(ends[1], F_SETFD, FD_CLOEXEC) != 0) {
        ::close(ends[0]);
        ::close(ends[1]);
        return false;
    }
    return true;
#endif
}
} // namespace

bool Remote::connect(const std::string &host) {
    int toChild[2], fromChild[2];
    if (!openPipe(toChild))
        return false;
    Fd in(toChild[0]), writer(toChild[1]);
    if (!openPipe(fromChild))
        return false;
    Fd reader(fromChild[0]), out(fromChild[1]);
    _pid = fork();
    if (_pid < 0)
        return false;
    if (_pid == 0) {
        if (dup2(in.get(), STDIN_FILENO) < 0 || dup2(out.get(), STDOUT_FILENO) < 0)
            _exit(127);
        // An older remote CLI prints argparse help when it sees this version probe.
        // The normal Python SSH path handles its public diagnostics.
        Fd quiet(open("/dev/null", O_WRONLY));
        if (quiet)
            dup2(quiet.get(), STDERR_FILENO);
        execlp(
            "ssh",
            "ssh",
            "-T",
            "-oBatchMode=yes",
            "-oStrictHostKeyChecking=yes",
            "-oConnectTimeout=8",
            "--",
            host.c_str(),
            "env MSGA_SSH_HOST= msga-slack --agent-session-v1",
            nullptr
        );
        _exit(127);
    }
    _input  = std::move(writer);
    _output = std::move(reader);
    fcntl(_input.get(), F_SETFL, O_NONBLOCK);
    fcntl(_output.get(), F_SETFL, O_NONBLOCK);
    return true;
}
std::optional<Reply> Remote::run(const std::string &host, const Command &cmd, Deadline until) {
    if (_unsupported || (!cmd.workspace.empty() && !validId(cmd.workspace, "TE")))
        return {};
    if (_output && idlePeerClosed(_output.get()))
        close();
    const bool   reused = bool(_input);
    // Only fixed read verbs and exact identifiers cross SSH. In particular the destination stays
    // here.
    json::Writer request;
    const char  *verb = cmd.kind == Command::Workspaces ? "workspaces"
                        : cmd.kind == Command::Status   ? "status"
                        : cmd.kind == Command::Cached   ? "cache"
                        : cmd.kind == Command::Catalog  ? "catalog"
                                                        : "download";
    request.beginObject()
        .key("cmd")
        .value(verb)
        .key("workspace")
        .value(cmd.workspace)
        .key("timeout")
        .value(cmd.timeout);
    if (cmd.kind == Command::Download)
        request.key("file").value(cmd.file);
    if (cmd.kind == Command::Cached || cmd.kind == Command::Catalog) {
        request.key("argv").beginArray();
        for (const auto &arg : cmd.arguments)
            request.value(arg);
        request.endArray();
    }
    request.endObject();
    std::string payload;
    for (int attempt = 0;; ++attempt) {
        if (!_input) {
            if (!connect(host))
                return {};
            // Recognize the persistent bridge before sending the first request.
            // Older versions still accept ordinary one-shot commands over SSH.
            char hello[sshHello.size()];
            const auto handshake = std::min(until, Clock::now() + std::chrono::seconds(8));
            if (!readExact(_output.get(), hello, sizeof hello, handshake) ||
                std::string_view(hello, sizeof hello) != sshHello) {
                close();
                _unsupported = !_supported;
                if (Clock::now() >= until)
                    return error(10, "remote-helper-unavailable");
                return {};
            }
            _supported = true;
        }
        if (writeFrame(_input.get(), "MSGC", request.str(), until) &&
            readFrame(_output.get(), "MSGR", maxReply, payload, until))
            break;
        close();
        if ((cmd.kind == Command::Cached || cmd.kind == Command::Catalog) && Clock::now() < until)
            return {};
        if (cmd.kind == Command::Download || Clock::now() >= until || !reused || attempt)
            return error(10, "remote-helper-unavailable");
    }
    json::Document doc;
    if (!decodeEnvelope(std::move(payload), doc)) {
        close();
        return error(10, "invalid-remote-result");
    }
    const auto result = doc.root()["result"];
    const int  code   = int(doc.root()["code"].exactInteger());
    if (code == noNativeRead)
        return {};
    Reply reply(code, json::write(result));
    if (!code && cmd.kind == Command::Catalog && result["csv"].isString()) {
        reply.raw    = true;
        reply.result = result["csv"].str();
    }
    reply.remoteResult = true;
    if (code || cmd.kind != Command::Download)
        return reply;
    if (!validDownload(result, cmd.file, cmd.workspace)) {
        close();
        return error(16, "invalid-file-response");
    }
    auto saved = saveDownload(std::move(reply), _output.get(), cmd.out, until, false);
    if (saved.code)
        close(); // Unread binary bytes must never be parsed as a future JSON frame.
    return saved;
}
int serveRemote() {
    if (!writeExact(
            STDOUT_FILENO, sshHello.data(), sshHello.size(), Clock::now() + std::chrono::seconds(10)
        ))
        return 10;
    Desktop desktop;
    for (;;) {
        std::string payload;
        if (!readFrame(
                STDIN_FILENO, "MSGC", maxRequest, payload, Clock::now() + std::chrono::hours(24)
            ))
            return 0;
        json::Document doc;
        if (!doc.parse(std::move(payload)))
            return 2;
        const auto msg  = doc.root();
        const auto verb = msg["cmd"].str();
        if (verb == "cache" || verb == "catalog") {
            const auto argv = msg["argv"];
            Args       args;
            if (!argv.isArray())
                return 2;
            for (const auto value : argv) {
                if (!value.isString() || value.str().find(char(0)) != std::string_view::npos)
                    return 2;
                args.emplace_back(value.str());
            }
            auto catalog = verb == "catalog" ? catalogCommand(args) : std::nullopt;
            if (catalog && catalog->mutation)
                return 2;
            const auto until = Clock::now() + std::chrono::seconds(catalog ? catalog->timeout : 10);
            auto       reply =
                catalog ? runCatalog(desktop, *catalog, until)
                        : (verb == "cache" && !args.empty() && args[0] != "open" ? runCached(args)
                                                                                 : std::nullopt);
            if (reply && reply->raw) {
                // A raw result can be used by the shell without confusing the
                // framed JSON envelope.
                json::Writer wrapper;
                wrapper.beginObject().key("csv").value(reply->result).endObject();
                reply->result = wrapper.take();
            }
            if (!writeFrame(
                    STDOUT_FILENO,
                    "MSGR",
                    reply ? envelope(*reply, true)
                          : envelope(error(noNativeRead, "native-read-unavailable"), true),
                    until
                ))
                return 10;
            continue;
        }
        if ((verb != "workspaces" && verb != "status" && verb != "download") ||
            !msg["workspace"].isString() || !msg["timeout"].isInt() ||
            msg["timeout"].exactInteger() < 1 || msg["timeout"].exactInteger() > 3600)
            return 2;
        Command cmd{
            verb == "workspaces" ? Command::Workspaces
            : verb == "status"   ? Command::Status
                                 : Command::Download,
            json::owned(msg["workspace"]),
            json::owned(msg["file"]),
            {},
            int(msg["timeout"].exactInteger())
        };
        if ((!cmd.workspace.empty() && !validId(cmd.workspace, "TE")) ||
            (cmd.kind == Command::Download && !validId(cmd.file, "F")))
            return 2;
        const auto until = Clock::now() + std::chrono::seconds(cmd.timeout);
        auto       reply = desktop.run(cmd, until);
        if (!reply)
            reply = error(noNativeRead, "native-read-unavailable");
        if (!writeFrame(STDOUT_FILENO, "MSGR", envelope(*reply, true), until))
            return 10;
        if (reply->attachment) {
            json::Document meta;
            char           extra;
            if (!meta.parse(reply->result) ||
                !streamBytes(
                    reply->attachment.get(),
                    STDOUT_FILENO,
                    size_t(meta.root()["size"].exactInteger()),
                    until
                ) ||
                read(reply->attachment.get(), &extra, 1) != 0 ||
                !writeExact(STDOUT_FILENO, sshFileEnd.data(), sshFileEnd.size(), until))
                return 10;
        }
    }
}
} // namespace cli
