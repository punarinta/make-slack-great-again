#include "app/agent_cli_client/client.h"
#include "app/agent_cli_client/environment.h"
#include "app/agent_cli_client/unicode.h"

#include <algorithm>
#include <charconv>
#include <fcntl.h>
#if defined(__linux__)
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "base/host.h"
#include "base/process.h"
#ifdef __linux__
#include "freedesktop/instance_socket.h"
#endif

namespace cli {
std::optional<Command> fastCommand(const Args &words) {
    if (words.empty())
        return {};
    Command cmd{};
    size_t  i = 1;
    if (words[0] == "status")
        cmd.kind = Command::Status;
    else if (words[0] == "workspaces")
        cmd.kind = Command::Workspaces;
    else if (words.size() >= 2 && words[0] == "files" && words[1] == "download") {
        cmd.kind = Command::Download;
        i        = 2;
    } else
        return {};
    bool live = false;
    while (i < words.size()) {
        const std::string_view word = words[i++];
        if (word == "--live" && cmd.kind == Command::Status) {
            live = true;
            continue;
        }
        const auto  eq  = word.find('=');
        const auto  key = word.substr(0, eq);
        std::string value;
        if (eq != word.npos)
            value = word.substr(eq + 1);
        else if (i < words.size() && (words[i] == "-" || !words[i].starts_with('-')))
            value = words[i++];
        else
            return {};
        if (key == "--workspace" && cmd.kind != Command::Workspaces)
            cmd.workspace = std::move(value);
        else if (key == "--timeout") {
            int        seconds = 0;
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), seconds);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() ||
                seconds <= 0)
                return {};
            cmd.timeout = std::min(seconds, 3600);
        } else if (cmd.kind == Command::Download && key == "--file-id")
            cmd.file = std::move(value);
        else if (cmd.kind == Command::Download && (key == "--out" || key == "--output"))
            cmd.out = std::move(value);
        else
            return {}; // Includes startup, cache access, aliases and every mutation.
    }
    if ((cmd.kind == Command::Status && !live) ||
        (cmd.kind == Command::Download &&
         (cmd.out.empty() || cmd.out == "-" || !validId(cmd.file, "F"))))
        return {};
    cmd.arguments = words;
    return cmd;
}
std::optional<Reply> Desktop::query(std::string_view request, Deadline until, bool canReplay) {
#ifndef __linux__
    return submitJob(*this, std::string(request), until, false, true);
#else
    const auto legacy = [&]() -> std::optional<Reply> {
        if (!canReplay || desktopExecutable().empty())
            return {};
        auto reply = submitJob(*this, std::string(request), until, false, true);
        return reply;
    };
    if (_socket && idlePeerClosed(_socket.get()))
        _socket.reset();
    const bool  reused = bool(_socket);
    std::string payload;
    for (int attempt = 0;; ++attempt) {
        if (!_socket) {
#if defined(MSGA_FLATPAK)
            const char *key = "com.nisdos.msga";
#else
            const char *key = base::host::inFlatpak() ? "com.nisdos.msga" : "msga";
#endif
            _socket.reset(plat::linux_instance::connectExisting(key));
            if (!_socket)
                return canReplay ? legacy() : error(11, "desktop-did-not-claim-request");
            fcntl(_socket.get(), F_SETFL, O_NONBLOCK);
        }
        if (writeFrame(_socket.get(), "MSGC", request, until) &&
            readFrame(_socket.get(), "MSGR", maxReply, payload, until))
            break;
        _socket.reset();
        if (!canReplay || Clock::now() >= until)
            return error(15, "desktop-result-unavailable");
        if (!reused || attempt)
            return legacy(); // An older desktop closes unrecognized read-only frames.
    }
    json::Document doc;
    if (!decodeEnvelope(std::move(payload), doc))
        return error(16, "invalid-desktop-reply");
    return Reply(int(doc.root()["code"].exactInteger()), json::write(doc.root()["result"]));
#endif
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
std::optional<Reply> Desktop::run(const Command &cmd, Deadline until) {
    json::Document           workspaces;
    std::vector<json::Value> selected;
    if (cmd.workspace.empty() || !validId(cmd.workspace, "TE")) {
        auto reply = query("{\"action\":\"workspaces\"}", until);
        if (!reply)
            return {};
        if (reply->code)
            return reply;
        if (!workspaces.parse(std::move(reply->result)) ||
            !workspaces.root()["workspaces"].isArray())
            return error(16, "failed-to-list-workspaces");
        for (auto team : workspaces.root()["workspaces"])
            if (team.isObject() && validId(team["id"].str(), "TE"))
                selected.push_back(team);
        if (!cmd.workspace.empty()) {
            const auto key   = casefold(cmd.workspace);
            const auto exact = std::ranges::find_if(selected, [&](json::Value row) {
                return casefold(row["id"].str()) == key;
            });
            if (exact != selected.end())
                selected = {*exact};
            else
                std::erase_if(selected, [&](json::Value row) {
                    const auto host = row["host"].str();
                    return casefold(row["name"].str()) != key &&
                           host.substr(0, host.find('.')) != key;
                });
            if (selected.empty())
                return error(13, "workspace-not-found");
            if (selected.size() > 1) {
                json::Writer detail;
                detail.beginObject()
                    .key("error")
                    .value("ambiguous-workspace")
                    .key("candidates")
                    .beginArray();
                for (const auto row : selected)
                    detail.value(row);
                return Reply(14, detail.endArray().endObject().take());
            }
        }
        if (cmd.kind == Command::Workspaces) {
            json::Writer out;
            out.beginObject().key("workspaces").beginArray();
            for (auto team : selected)
                out.value(team);
            return Reply(0, out.endArray().endObject().take());
        }
    } else {
        json::Writer row;
        row.beginObject()
            .key("id")
            .value(cmd.workspace)
            .key("name")
            .value("")
            .key("host")
            .value("");
        workspaces.parse(row.endObject().take());
        selected.push_back(workspaces.root());
    }
    if (cmd.kind == Command::Download) {
        if (selected.empty())
            return error(12, "no-workspaces");
        if (selected.size() > 1) {
            std::vector<json::Value> active;
            for (auto team : selected)
                if (team["active"].boolean())
                    active.push_back(team);
            if (active.size() == 1)
                selected = std::move(active);
            else {
                json::Writer w;
                w.beginObject()
                    .key("error")
                    .value("ambiguous-workspace")
                    .key("candidates")
                    .beginArray();
                for (auto team : selected)
                    w.value(team);
                return Reply(14, w.endArray().endObject().take());
            }
        }
        // Negotiate with a read before publishing a claim. A legacy primary never sees
        // a job; a dropped reply to a claim on a modern connection must not cause a replay.
#ifdef __linux__
        if ((!_socket || idlePeerClosed(_socket.get())) && base::env("MSGA_EXECUTABLE").empty()) {
            auto probe = query("{\"action\":\"workspaces\"}", until);
            if (!probe || probe->code)
                return probe;
        }
#endif
        return fetchDownload(*this, json::owned(selected[0]["id"]), cmd, until);
    }
    json::Writer result;
    result.beginObject()
        .key("source")
        .value("live")
        .key("msga_running")
        .value(true)
        .key("workspaces")
        .beginArray();
    for (auto team : selected)
        result.value(team["id"]);
    result.endArray().key("workspace_details").beginArray();
    for (auto team : selected) {
        json::Writer request;
        request.beginObject().key("action").value("status").key("workspace").value(team["id"]);
        auto reply = query(request.endObject().take(), until);
        if (!reply)
            return {};
        json::Document identity;
        identity.parse(std::move(reply->result));
        if (reply->code) {
            if (identity.root().has("error"))
                return Reply(reply->code, json::write(identity.root()));
            return commandError(reply->code, identity.root());
        }
        if (identity.root()["workspace"].str() != team["id"].str() ||
            identity.root()["status"].str() != "done")
            return error(16, "unexpected-desktop-result");
        result.beginObject();
        for (auto field : team)
            if (field.key() != "identity")
                result.key(field.key()).value(field);
        result.key("identity").value(identity.root()).endObject();
    }
    return Reply(selected.empty() ? 12 : 0, result.endArray().endObject().take());
}
} // namespace cli
