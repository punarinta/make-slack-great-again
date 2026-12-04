#include "app/agent_cli_client/client.h"
#include "app/agent_cli_client/cache.h"
#include "app/agent_cli_client/catalog.h"
#include "app/agent_cli_client/environment.h"
#include "app/agent_cli_client/help.h"
#include "base/process.h"

#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <thread>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <fcntl.h>
#include <io.h>
#include "base/winstr.h"
#else
#include <unistd.h>
#endif

namespace cli {
namespace {
std::optional<Reply> runFast(
    Desktop                   &desktop,
    Remote                    &remote,
    const Args                &args,
    const std::string         &host,
    std::optional<std::string> input = {}
) {
    if (host.empty())
        if (auto status = capabilities(args))
            return status;
    if (!host.empty() && !args.empty() && args[0] == "capabilities") {
        const Command command{.kind = Command::Cached, .arguments = args};
        return remoteCommand(host, command, Clock::now() + std::chrono::seconds(command.timeout));
    }
    if (cacheCommand(args)) {
        if (host.empty())
            return runCached(args);
        const Command command{.kind = Command::Cached, .arguments = args};
        const auto    until = Clock::now() + std::chrono::seconds(command.timeout);
        if (args[0] != "open")
            if (auto reply = remote.run(host, command, until))
                return reply;
        return remoteCommand(host, command, until);
    }
    if (auto catalog = catalogCommand(args)) {
        const auto until = Clock::now() + std::chrono::seconds(catalog->timeout);
        catalog->input   = std::move(input);
        if (!host.empty()) {
            if (!catalog->mutation)
                if (auto reply = remote.run(host, *catalog, until))
                    return reply;
            return remoteCommand(host, *catalog, until);
        }
        return runCatalog(desktop, *catalog, until);
    }
    auto command = fastCommand(args);
    if (!command)
        return {};
    const auto until = Clock::now() + std::chrono::seconds(command->timeout);
    if (!host.empty()) {
        if (auto reply = remote.run(host, *command, until))
            return reply;
        return remoteCommand(host, *command, until);
    }
    auto reply = desktop.run(*command, until);
    if (reply && reply->attachment) {
        const int fd = reply->attachment.get();
        return saveDownload(std::move(*reply), fd, command->out, until, true);
    }
    return reply ? std::move(reply) : error(11, "desktop-not-available");
}
Reply dispatch(
    Desktop                   &desktop,
    Remote                    &remote,
    const Args                &words,
    const std::string         &host,
    std::optional<std::string> input = {}
) {
    if (auto result = help(words))
        return std::move(*result);
    Args args;
    bool start = false, positional = false;
    for (const auto &word : words) {
        if (word == "--")
            positional = true;
        if (!positional && word == "--start-app")
            start = true;
        else
            args.push_back(word);
    }
    if (start && (catalogCommand(args) || fastCommand(args))) {
        const auto catalog = catalogCommand(args);
        const auto command = catalog ? catalog : fastCommand(args);
        const auto until   = Clock::now() + std::chrono::seconds(command->timeout);
        if (!host.empty()) {
            auto forwarded      = *command;
            forwarded.arguments = words;
            forwarded.input     = std::move(input);
            if (auto reply = remoteCommand(host, forwarded, until))
                return std::move(*reply);
            return error(10, "remote-helper-unavailable");
        }
        if (!desktopRunning()) {
            const auto    exe = desktopExecutable();
            base::Process app;
            if (exe.empty() || !app.start(exe, {}))
                return error(11, "msga-executable-not-found");
            bool ready = false;
            while (Clock::now() < until) {
                if (auto listed = desktop.query(R"({"action":"workspaces"})", until);
                    listed && listed->code == 0) {
                    json::Document data;
                    if (data.parse(std::move(listed->result)) && data.root()["workspaces"].size()) {
                        ready = true;
                        break;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
            }
            if (!ready)
                return error(15, "desktop-start-timeout");
        }
    }
    if (auto reply = runFast(desktop, remote, args, host, input))
        return std::move(*reply);
    if (catalogCommand(args))
        return error(11, "desktop-not-available");
    return error(2, "invalid-arguments");
}

int emit(const Reply &reply) {
    // As in the portable CLI, status with no accounts is a valid result and exits 12.
    json::Document doc;
    const bool     failed = reply.code && !reply.remoteResult && !reply.raw &&
                            doc.parse(reply.result) && doc.root().has("error");
    std::FILE     *out    = failed ? stderr : stdout;
    std::fwrite(reply.result.data(), 1, reply.result.size(), out);
    if (!reply.raw)
        std::fputc('\n', out);
    return reply.code;
}
Reply sessionLine(std::string line, Desktop &desktop, Remote &remote, const std::string &host) {
    json::Document doc;
    if (!doc.parse(std::move(line)))
        return error(2, "invalid-session-command");
    const auto item       = doc.root();
    const auto words      = item.isArray() ? item : item["argv"];
    const auto stdinValue = item["stdin"];
    if (!words.isArray() || words.size() == 0 || (stdinValue.exists() && !stdinValue.isString()))
        return error(2, "invalid-session-command");
    Args args;
    for (const auto word : words) {
        if (!word.isString() || word.str().find('\0') != std::string_view::npos)
            return error(2, "invalid-session-command");
        args.emplace_back(word.str());
    }
    auto reply = dispatch(desktop, remote, args, host, json::owned(stdinValue));
    if (reply.raw)
        reply.result = json::Writer().value(reply.result).take();
    return reply;
}
int session(Desktop &desktop, Remote &remote, const std::string &host) {
    // Bounded input, including malformed clients that never send a newline.
    std::string line;
    bool        overflow = false;
    for (;;) {
        int c = std::fgetc(stdin);
        if (c == '\n' || c == EOF) {
            if (c == EOF && line.empty() && !overflow)
                return 0;
            const auto reply  = overflow ? error(2, "session-command-too-large")
                                         : sessionLine(std::move(line), desktop, remote, host);
            const auto output = envelope(reply);
            if (std::fwrite(output.data(), 1, output.size(), stdout) != output.size() ||
                std::fputc('\n', stdout) == EOF || std::fflush(stdout))
                return 10;
            if (c == EOF)
                return 0;
            line.clear();
            overflow = false;
        } else if (line.size() < maxRequest)
            line += char(c);
        else
            overflow = true;
    }
}
} // namespace
} // namespace cli
int main(int argc, char **argv) {
    using namespace cli;
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    int  count = 0;
    auto wide  = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!wide)
        return 2;
    Args args;
    for (int i = 1; i < count; ++i)
        args.push_back(base::narrow(wide[i]));
    LocalFree(wide);
#else
    signal(SIGPIPE, SIG_IGN);
    const Args args(argv + 1, argv + argc);
#endif
    if (args == Args{"--agent-session-v1"})
        return serveRemote();
    if (auto description = help(args))
        return emit(*description);
    const bool  isSession = args == Args{"session"};
    std::string host;
    if (auto failure = desktopHost(host))
        return emit(*failure);
    Desktop desktop;
    Remote  remote;
    if (isSession)
        return session(desktop, remote, host);
    return emit(dispatch(desktop, remote, args, host));
}
