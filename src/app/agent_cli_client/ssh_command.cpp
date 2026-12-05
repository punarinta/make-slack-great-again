#include "app/agent_cli_client/client.h"
#include "app/agent_cli_client/input.h"

#include "base/process.h"

#include <algorithm>

namespace cli {
namespace {

using View = std::string_view;

std::string quote(View argument) {
    std::string quoted = "'";
    for (const auto ch : argument) {
        if (ch == '\'')
            quoted += "'\\''";
        else
            quoted += ch;
    }
    return quoted + "'";
}

} // namespace

std::optional<Reply>
remoteCommand(const std::string &host, const Command &command, Deadline until) {
    Args        args;
    std::string file, blocks, body;
    bool        apply = false;
    for (size_t i = 0; i < command.arguments.size(); ++i) {
        const View arg = command.arguments[i];
        if (arg == "--") {
            args.insert(args.end(), command.arguments.begin() + i, command.arguments.end());
            break;
        }
        const auto eq  = arg.find('=');
        const auto key = arg.substr(0, eq);
        if (key == "--file" || key == "--blocks-file") {
            if (eq == View::npos && i + 1 == command.arguments.size())
                return error(2, "missing-file-argument");
            const View value = eq == View::npos ? View(command.arguments[++i]) : arg.substr(eq + 1);
            (key == "--file" ? file : blocks) = value;
        } else if (command.kind == Command::Download && (key == "--out" || key == "--output")) {
            if (eq == View::npos) {
                if (i + 1 == command.arguments.size())
                    return error(2, "missing-output");
                ++i;
            }
            args.emplace_back("--output=-");
        } else {
            // These are the explicit action switches parsed by the native CLI.
            apply |= arg == "--send" || arg == "--apply";
            args.emplace_back(arg);
        }
    }
    if (file == "-" && blocks == "-")
        return error(2, "stdin-used-twice");
    if (auto failure = readBody(file, command.input, body))
        return failure;
    if (!blocks.empty()) {
        std::string source;
        if (auto failure = readBody(blocks, command.input, source))
            return failure;
        json::Document doc;
        if (!doc.parse(std::move(source)))
            return error(2, "invalid-blocks-json");
        auto data = doc.root();
        if (data.isObject()) {
            for (const auto value : data)
                if (value.key() != "blocks" && value.key() != "text")
                    return error(2, "ambiguous-slack-message-input");
            const auto fallback = data["text"];
            if (fallback.exists() && !fallback.isString())
                return error(2, "invalid-blocks-fallback-text");
            if (!body.empty() && !fallback.str().empty())
                return error(2, "ambiguous-slack-message-input");
            if (body.empty())
                body = fallback.str();
            data = data["blocks"];
        }
        if (!data.isArray() || !data.size())
            return error(2, "blocks-must-be-a-nonempty-array-of-objects");
        for (const auto block : data)
            if (!block.isObject())
                return error(2, "blocks-must-be-a-nonempty-array-of-objects");
        json::Writer payload;
        payload.beginObject().key("blocks").value(data).key("text").value(body);
        body = payload.endObject().take();
        args.emplace_back("--blocks-file");
        args.emplace_back("-");
    } else if (!file.empty()) {
        args.emplace_back("--file");
        args.emplace_back("-");
    }

    auto ssh = base::findExecutable("ssh");
    if (ssh.empty())
        return error(10, "remote-helper-unavailable");
    std::string shell = "env MSGA_SSH_HOST= msga-slack";
    for (const auto &arg : args) {
        shell += ' ';
        shell += quote(arg);
    }
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now()).count();
    if (remaining <= 0)
        return error(15, "deadline-expired-before-request");
    auto process = base::run(
        ssh,
        {"-T",
         "-oBatchMode=yes",
         "-oStrictHostKeyChecking=yes",
         "-oConnectTimeout=8",
         "--",
         host,
         shell},
        {.input = std::move(body), .timeoutMs = int(remaining) + 15000, .here = true}
    );
    if (!process.started)
        return error(10, "remote-helper-unavailable");
    if (process.timedOut)
        return error(apply ? 31 : 10, "remote-helper-unavailable");
    if (command.kind == Command::Workspaces && process.code == 2) {
        // Pre-discovery versions reject this verb before contacting Slack.
        constexpr View rejection =
            "msga-slack: error: argument cmd: invalid choice: 'workspaces' (choose from ";
        const auto diagnostics = View(process.output);
        const auto at          = diagnostics.find(rejection);
        if (at != View::npos && (at == 0 || diagnostics[at - 1] == '\n') &&
            diagnostics.find('{') == View::npos) {
            auto previous      = command;
            previous.kind      = Command::Status;
            previous.arguments = {"status", "--live"};
            previous.arguments.insert(previous.arguments.end(), args.begin() + 1, args.end());
            auto old = remoteCommand(host, previous, until);
            if (!old || (old->code != 0 && old->code != 12))
                return old;
            json::Document list;
            if (!list.parse(old->result) || list.root()["source"].str() != "live" ||
                !list.root()["workspace_details"].isArray())
                return error(10, "invalid-remote-result");
            json::Writer out;
            out.beginObject().key("workspaces").beginArray();
            for (const auto row : list.root()["workspace_details"]) {
                if (!row.isObject() || !validId(row["id"].str(), "TE"))
                    return error(10, "invalid-remote-result");
                out.beginObject();
                for (const auto field : row)
                    if (field.key() != "identity")
                        out.key(field.key()).value(field);
                out.endObject();
            }
            return Reply(0, out.endArray().endObject().take());
        }
    }
    const int statuses[] = {0, 2, 10, 11, 12, 13, 14, 15, 16, 21, 22, 30, 31, 32, 33, 34};
    if (std::ranges::find(statuses, process.code) == std::end(statuses))
        return error(apply ? 31 : 10, "ssh-outcome-unknown");
    json::Document result;
    if (!process.code && command.arguments.size() > 1 && command.arguments[0] == "directory" &&
        (process.output.starts_with("id,name,topic,purpose,memberCount,cursor\n") ||
         process.output.starts_with(
             "UserID,UserName,RealName,DisplayName,Email,Title,DMChannelID\n"
         ))) {
        Reply csv(0, std::move(process.output));
        csv.raw = true;
        return csv;
    }
    if (!result.parse(std::move(process.output)) || !result.root().isObject())
        return error(apply ? 31 : 10, "invalid-remote-result");
    if (!process.code && command.kind == Command::Download)
        return saveLegacyDownload(result.root(), command, until);
    Reply reply(process.code, json::write(result.root()));
    reply.remoteResult = true;
    return reply;
}

} // namespace cli
