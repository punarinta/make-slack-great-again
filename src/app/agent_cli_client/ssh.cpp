#include "app/agent_cli_client/ssh.h"

#include "app/agent_cli/notify.h"
#include "app/agent_cli_client/download.h"
#include "app/agent_cli_client/input.h"
#include "base/file.h"
#include "base/process.h"
#include "base/str.h"

#include <algorithm>
#include <cstdlib>

namespace cli {
namespace {

base::RunResult
overSsh(const char *program, Args args, const std::string &input, int timeoutSeconds) {
    const auto path = base::findExecutable(program);
    if (path.empty())
        return {};
    args.insert(
        args.begin(), {"-oBatchMode=yes", "-oStrictHostKeyChecking=yes", "-oConnectTimeout=8"}
    );
    return base::run(
        path,
        args,
        {.input       = input,
         .mergeStderr = false,
         .timeoutMs   = timeoutSeconds * 1000 + 15000, // the remote command ends first
         .here        = true}
    );
}

// Copies a file the remote command just saved to a private place here, then to `out`.
Reply fetch(const std::string &host, json::Value details, const std::string &out, int timeout) {
    const auto from = details["path"].str();
    const auto dir  = newPrivateDirectory("agent-cli", 7200);
    if (!from.starts_with('/') || dir.empty())
        return error(16, "invalid-file-response");
    const auto copy = file::join(dir, agent_cli::kAttachment);
    const auto scp =
        overSsh("scp", {"-q", "--", str::concat({host, ":", from}), copy}, {}, timeout);
    auto reply = scp.code ? error(10, "remote-file-unavailable") : saveFile(details, copy, out);
    file::removeTree(dir);
    return reply;
}

} // namespace

std::optional<Reply> desktopHost(std::string &host) {
    if (std::getenv("MSGA_SSH_HOST"))
        host = base::env("MSGA_SSH_HOST");
    else {
        const auto config = base::env("XDG_CONFIG_HOME");
        const auto path   = file::join(
            config.empty() ? file::join(base::homeDir(), ".config") : config, "msga-slack/ssh-host"
        );
        if (!file::exists(path))
            return {};
        if (!agent_cli::privatePath(path, false) || !file::readRange(path, 0, 256, &host))
            return error(10, "invalid-ssh-host-file");
        host = str::trim(host);
    }
    const auto valid = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '-' || c == '.' || c == '@';
    };
    // It must never read as an option of ssh.
    if (!std::ranges::all_of(host, valid) || oneOf(std::string_view(host).substr(0, 1), "- . @"))
        return error(2, "invalid-ssh-alias");
    return {};
}

using View = std::string_view;

Reply runOverSsh(
    const std::string &host, Args args, int timeout, const std::optional<std::string> &input
) {
    const bool   download = args[0] == "files" && std::ranges::find(args, "download") != args.end();
    bool         change = false, copyHere = download;
    std::string  text, blocks, out;
    json::Writer line;
    line.beginObject().key("argv").beginArray();
    for (size_t i = 0; i < args.size(); ++i) {
        const View arg = args[i];
        if (arg == "--") {
            for (; i < args.size(); ++i)
                line.value(args[i]);
            break;
        }
        const auto eq     = arg.find('=');
        const auto key    = arg.substr(0, eq);
        const bool output = download && oneOf(key, "--out --output");
        if (output || oneOf(key, "--file --input-file --blocks-file")) {
            View value;
            if (!optionValue(args, i, eq, value))
                return error(2, "invalid-arguments");
            (output ? out : key == "--blocks-file" ? blocks : text) = value;
            continue;
        }
        change = change || oneOf(arg, "--send --apply");
        line.value(arg);
    }
    if (out == "-") {
        copyHere = false;
        line.value("--out=-");
    }
    Message message;
    if (auto failure = message.read(text, blocks, input))
        return std::move(*failure);
    std::string body = std::move(message.body);
    if (message.blocks.exists()) {
        json::Writer both;
        both.beginObject().key("blocks").value(message.blocks).key("text").value(body);
        body = both.endObject().take();
        line.value("--blocks-file=-");
    } else if (!text.empty())
        line.value("--file=-");
    line.endArray().key("stdin").value(body).endObject();

    // An empty MSGA_SSH_HOST there keeps the command from hopping on.
    const auto ran = overSsh(
        "ssh",
        {"-T", "--", host, "env MSGA_SSH_HOST= msga-slack session"},
        line.take() + "\n",
        timeout
    );
    json::Document answer;
    // A change without a clear answer may have been made.
    if (ran.code || !answer.parse(std::string(ran.output)) || !answer.root()["code"].isInt())
        return error(change && ran.started ? 31 : 10, "remote-helper-unavailable");
    const auto result = answer.root()["result"];
    Reply      reply(int(answer.root()["code"].integer()), json::write(result));
    if (result.isString()) { // CSV
        reply.result = result.str();
        reply.raw    = true;
    }
    return copyHere && !reply.code ? fetch(host, result, out, timeout) : reply;
}

} // namespace cli
