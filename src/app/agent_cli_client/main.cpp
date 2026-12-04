#include "app/agent_cli_client/client.h"
#include "base/process.h"

#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <unistd.h>

namespace cli {
namespace {
std::string helperPath() {
    const std::string exe  = base::executablePath();
    const auto        base = exe.substr(0, exe.rfind('/'));
    const std::string home = base::env("HOME");
    for (const auto &path :
         {base + "/libexec/msga/msga-slack.py",
          base + "/" MSGA_HELPER_RELATIVE,
          home + "/.agents/skills/msga-slack/scripts/msga.py"})
        if (access(path.c_str(), R_OK) == 0)
            return path;
    return {};
}
std::optional<Reply>
runFast(Desktop &desktop, Remote &remote, const Args &args, const std::string &host) {
    auto command = fastCommand(args);
    if (!command)
        return {};
    const auto until = Clock::now() + std::chrono::seconds(command->timeout);
    if (!host.empty())
        return remote.run(host, *command, until);
    auto reply = desktop.run(*command, until);
    if (reply && reply->attachment) {
        const int fd = reply->attachment.get();
        return saveDownload(std::move(*reply), fd, command->out, until, true);
    }
    return reply;
}
Reply portable(const Args &args, std::string input, bool session) {
    const auto helper = helperPath();
    if (helper.empty())
        return error(10, "portable-cli-helper-not-installed");
    if (!session) {
        std::vector<const char *> argv{"python3", helper.c_str()};
        for (const auto &word : args)
            argv.push_back(word.c_str());
        argv.push_back(nullptr);
        execvp(argv[0], const_cast<char *const *>(argv.data()));
        return error(10, "python3-unavailable");
    }
    Args command{helper};
    command.insert(command.end(), args.begin(), args.end());
    base::RunOptions options;
    options.here      = true;
    options.input     = std::move(input);
    options.timeoutMs = 3615000;
    auto process      = base::run(base::findExecutable("python3"), command, options);
    if (!process.started || process.timedOut)
        return error(10, "portable-cli-helper-unavailable");
    json::Document data;
    if (data.parse(process.output))
        return {process.code, json::write(data.root())};
    // Help, CSV and argparse errors are text results in a JSONL session.
    return {process.code, json::Writer().value(process.output).take()};
}
int emit(const Reply &reply) {
    // As in the portable CLI, status with no accounts is a valid result and exits 12.
    json::Document doc;
    doc.parse(reply.result);
    std::FILE *out = !reply.remoteResult && doc.root().has("error") ? stderr : stdout;
    std::fwrite(reply.result.data(), 1, reply.result.size(), out);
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
    if (auto reply = runFast(desktop, remote, args, host))
        return std::move(*reply);
    return portable(args, json::owned(stdinValue), true);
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
    signal(SIGPIPE, SIG_IGN);
    if (argc == 2 && std::string_view(argv[1]) == "--agent-session-v1")
        return serveRemote();
    const Args args(argv + 1, argv + argc);
    if (args == Args{"session", "--help"} || args == Args{"session", "-h"}) {
        std::fputs(
            "Usage: msga-slack session\n"
            "Send a JSON argv array per line, or an object with argv and stdin.\n"
            "Each reply contains the command's exit code and result. EOF ends the session.\n"
            "Example: [\"workspaces\"]\n",
            stdout
        );
        return 0;
    }
    const bool isSession = args == Args{"session"};
    if (!isSession && !fastCommand(args))
        return emit(portable(args, {}, false));
    std::string host;
    if (auto failure = desktopHost(host))
        return emit(*failure);
    Desktop desktop;
    Remote  remote;
    if (isSession)
        return session(desktop, remote, host);
    if (auto reply = runFast(desktop, remote, args, host))
        return emit(*reply);
    return emit(portable(args, {}, false));
}
