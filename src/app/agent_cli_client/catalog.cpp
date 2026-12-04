#include "app/agent_cli_client/catalog.h"
#include "app/agent_cli_client/cache.h"
#include "app/agent_cli_client/history.h"
#include "app/agent_cli_client/input.h"
#include "app/agent_cli_client/environment.h"
#include "app/agent_cli_client/file_access.h"

#include "base/file.h"
#include "base/str.h"
#include <fcntl.h>

#include "app/agent_cli_client/unicode.h"

#include <algorithm>
#include <charconv>
#include <map>
#include <set>
#include <span>

namespace cli {
namespace {

using View = std::string_view;

struct Schema {
    View action, fields;
    bool positionalQuery = false;
    bool defaultLimit    = true;
};

constexpr Schema options[] = {
    {"directory channels", "cursor limit", false, false},
    {"directory users", "cursor limit", false, false},
    {"channels list", "cursor limit query type sort query_targets"},
    {"channels mine", "cursor limit query type"},
    {"users search", "cursor limit query", true},
    {"unreads", "cursor limit include_messages mentions_only include_muted types max_messages"},
    {"saved list", "cursor limit include_messages type max_messages"},
    {"groups list", "cursor limit query include_users include_disabled include_count"},
    {"groups mine", "cursor limit query include_users include_disabled include_count"},
    {"files list", "cursor limit channel type"},
    {"files info", "file", false, false},
    {"files download", "file", false, false},
    {"draft list", "channel", false, false},
    {"draft show", "id", false, false},
    {"draft create", "channel thread expect_user allow_broadcast apply input_file", false, false},
    {"draft update",
     "channel thread expect_user id expect_updated allow_broadcast apply input_file",
     false,
     false},
    {"draft delete", "channel thread expect_user id expect_updated apply", false, false},
    {"send",
     "channel thread expect_user allow_broadcast send input_file blocks_file content_type",
     false,
     false},
    {"reaction add", "channel ts emoji apply", false, false},
    {"reaction remove", "channel ts emoji apply", false, false},
    {"channel join", "channel apply", false, false},
    {"channel leave", "channel apply", false, false},
    {"channel mark", "channel ts apply", false, false},
    {"saved update", "item ts mark date_due apply", false, false},
    {"saved clear-completed", "apply", false, false},
    {"groups join", "group apply", false, false},
    {"groups leave", "group apply", false, false},
    {"groups create", "name handle description channels apply", false, false},
    {"groups update", "group name handle description channels apply", false, false},
    {"groups members", "group users apply", false, false},
    {"search",
     "query cursor limit filter_in_channel filter_in_im_or_mpim filter_users_with "
     "filter_users_from filter_date_before filter_date_after filter_date_on "
     "filter_date_during filter_threads_only",
     true},
};

const Schema *schema(View action) {
    const auto it = std::ranges::find(options, action, &Schema::action);
    return it == std::end(options) ? nullptr : it;
}

bool contains(View fields, View key) {
    for (size_t start = 0; start < fields.size();) {
        const size_t end = fields.find(' ', start);
        if (fields.substr(start, end == View::npos ? end : end - start) == key)
            return true;
        if (end == View::npos)
            break;
        start = end + 1;
    }
    return false;
}

View optionName(View field) {
    if (field == "file")
        return "input_file";
    if (field == "to")
        return "channel";
    if (field == "file_id")
        return "file";
    if (field == "filter")
        return "type";
    if (field == "channel_types")
        return "types";
    if (field == "max_messages_per_channel" || field == "max_messages_per_item")
        return "max_messages";
    if (field == "in")
        return "filter_in_channel";
    if (field == "in_dm")
        return "filter_in_im_or_mpim";
    if (field == "with_user")
        return "filter_users_with";
    if (field == "from_user")
        return "filter_users_from";
    if (field == "before")
        return "filter_date_before";
    if (field == "after")
        return "filter_date_after";
    if (field == "on")
        return "filter_date_on";
    if (field == "during")
        return "filter_date_during";
    if (field == "threads_only")
        return "filter_threads_only";
    return field;
}

bool numeric(View input, int64_t &value) {
    const auto parsed = std::from_chars(input.data(), input.data() + input.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == input.data() + input.size();
}

bool positive(View input, int64_t &value) {
    return numeric(input, value) && value > 0;
}

struct Parsed {
    std::string    action, workspace;
    int            timeout = 120;
    json::Document fields;
    bool           allPages = false, change = false, preview = false, csv = false;
};

std::optional<Parsed> parse(const Args &args) {
    if (args.empty())
        return {};
    std::string action = args.front();
    size_t      first  = 1;
    if (action != "search" && action != "unreads" && action != "send") {
        if (args.size() < 2)
            return {};
        action += " " + args[1];
        first = 2;
    }
    const auto *definition = schema(action);
    if (!definition)
        return {};
    bool       live = false, positional = false, done = false, stdoutDownload = false;
    bool       haveLimit = false, haveCursor = false, haveCount = false, haveMessages = false;
    Parsed     result{.action = action};
    const bool writes =
        contains(definition->fields, "apply") || contains(definition->fields, "send");
    const bool   drafts = action.starts_with("draft ");
    json::Writer fields;
    fields.beginObject();
    std::set<std::string, std::less<>> written;
    for (size_t i = first; i < args.size(); ++i) {
        const View word = args[i];
        if (!done && word == "--") {
            done = true;
            continue;
        }
        if (done || !word.starts_with('-') || word.empty()) {
            if (!definition->positionalQuery || positional)
                return {};
            fields.key("query").value(word);
            positional = true;
            continue;
        }
        if (word == "--live" && action == "search") {
            live = true;
            continue;
        }
        if (!word.starts_with("--"))
            return {};
        const auto  eq = word.find('=');
        std::string cliKey(word.substr(2, eq == View::npos ? eq : eq - 2));
        std::replace(cliKey.begin(), cliKey.end(), '-', '_');
        const bool negative = cliKey.starts_with("no_");
        if (negative)
            cliKey.erase(0, 3);
        const View key = optionName(cliKey);
        if (contains(
                "include_messages include_count include_users include_disabled mentions_only "
                "include_muted filter_threads_only apply send allow_broadcast",
                key
            ) &&
            contains(definition->fields, key)) {
            if (eq != View::npos ||
                (negative && key != "include_messages" && key != "include_count") ||
                !written.emplace(key).second)
                return {};
            fields.key(key).value(!negative);
            haveMessages |= key == "include_messages";
            haveCount |= key == "include_count";
            result.change |= key == "apply" || key == "send";
            continue;
        }
        if (negative ||
            (eq == View::npos &&
             (i + 1 == args.size() || (args[i + 1] != "-" && args[i + 1].starts_with('-')))))
            return {};
        const View value = eq == View::npos ? View(args[++i]) : word.substr(eq + 1);
        if (key == "workspace")
            result.workspace = value;
        else if (key == "timeout") {
            int64_t count = 0;
            if (!positive(value, count))
                return {};
            result.timeout = int(std::min<int64_t>(count, 3600));
        } else if (action == "files download" && (key == "output" || key == "out")) {
            if (value != "-")
                return {};
            stdoutDownload = true;
        } else if (key == "format" && action.starts_with("directory ")) {
            if (value != "json" && value != "csv")
                return {};
            result.csv = value == "csv";
        } else if (
            contains(definition->fields, key) && !written.contains(key) &&
            !(key == "query" && definition->positionalQuery)
        ) {
            written.emplace(key);
            if (key == "limit" || key == "max_messages") {
                int64_t count = 0;
                if (!positive(value, count))
                    return {};
                fields.key(key).value(count);
                haveLimit |= key == "limit";
            } else if (key == "date_due") {
                int64_t epoch = 0;
                if (!numeric(value, epoch))
                    return {};
                fields.key(key).value(epoch);
            } else if (key == "channels" || key == "users") {
                fields.key(key).beginArray().value(value);
                if (eq == View::npos)
                    while (i + 1 < args.size() &&
                           !(args[i + 1] != "-" && args[i + 1].starts_with('-')))
                        fields.value(args[++i]);
                fields.endArray();
            } else {
                if ((key == "ts" || key == "thread") && !slackTimestamp(value))
                    return {};
                if (key == "content_type" && value != "text/plain" && value != "text/markdown")
                    return {};
                if (key == "sort" && value != "name" && value != "popularity")
                    return {};
                if (action == "saved list" && key == "type" &&
                    !contains("saved completed archived", value))
                    return {};
                haveCursor |= key == "cursor" && !value.empty();
                fields.key(key).value(value);
            }
        } else
            return {};
    }
    if (action == "search") {
        if (!live)
            return {};
        if (!positional)
            fields.key("query").value("");
    }
    if ((action.starts_with("reaction ") &&
         (!written.contains("emoji") || !written.contains("ts"))) ||
        ((action.starts_with("reaction ") || action.starts_with("channel ") || action == "send" ||
          action == "draft create" || action == "draft update" || action == "draft delete") &&
         !written.contains("channel")) ||
        ((action == "draft show" || action == "draft update" || action == "draft delete") &&
         !written.contains("id")) ||
        ((action == "draft create" || action == "draft update") &&
         !written.contains("input_file")) ||
        ((action == "draft update" || action == "draft delete") &&
         !written.contains("expect_updated")) ||
        (action == "saved update" && (!written.contains("item") || !written.contains("ts"))) ||
        (action.starts_with("groups ") && contains(definition->fields, "group") &&
         !written.contains("group")) ||
        (action == "groups create" && !written.contains("name")) ||
        (action == "groups members" && !written.contains("users")) ||
        ((drafts || writes) && result.workspace.empty()))
        return {};
    result.preview = writes && !result.change;
    if ((action == "users search" && !positional) ||
        (action == "files download" && !stdoutDownload) ||
        (action.starts_with("files ") && action != "files list" && !written.contains("file")))
        return {};
    if (definition->defaultLimit && !haveLimit)
        fields.key("limit").value(20);
    if (action.starts_with("directory ") && !haveLimit) {
        fields.key("limit").value(999);
        result.allPages = !haveCursor;
    }
    if ((action == "unreads" || action == "saved list") && !haveMessages)
        fields.key("include_messages").value(false);
    if ((action == "groups list" || action == "groups mine") && !haveCount)
        fields.key("include_count").value(true);
    result.fields.parse(fields.endObject().take());
    return result;
}

} // namespace

std::optional<Reply> selectLiveWorkspace(
    Desktop &desktop, View workspace, Deadline until, std::string &team, const MessageLink *link
) {
    const auto mismatch = [] {
        json::Writer w;
        w.beginObject()
            .key("error")
            .value("permalink-workspace-not-verified")
            .key("hint")
            .value("Check the selected workspace or use read --live.")
            .endObject();
        return Reply(13, w.take());
    };
    if (validId(workspace, "TE")) {
        if (link && !link->team.empty() && link->team != workspace)
            return mismatch();
        if (link && link->team.empty()) {
            json::Writer status;
            status.beginObject().key("action").value("status").key("workspace").value(workspace);
            auto response = desktop.query(status.endObject().take(), until);
            if (!response)
                return error(95, "native-read-unavailable");
            json::Document identity;
            if (!identity.parse(std::move(response->result)))
                return error(16, "invalid-desktop-reply");
            if (response->code)
                return identity.root().has("error")
                           ? Reply(response->code, json::write(identity.root()))
                           : commandError(response->code, identity.root());
            if (identity.root()["workspace"].str() != workspace ||
                identity.root()["workspace_host"].str() != link->host ||
                identity.root()["status"].str() != "done")
                return mismatch();
        }
        team = workspace;
        return {};
    }
    auto answer = desktop.query(R"({"action":"workspaces"})", until);
    if (!answer)
        return error(95, "native-read-unavailable");
    if (answer->code)
        return answer;
    json::Document doc;
    if (!doc.parse(std::move(answer->result)) || !doc.root()["workspaces"].isArray())
        return error(16, "failed-to-list-workspaces");
    std::vector<json::Value> rows, names;
    const auto               selector    = casefold(workspace);
    const auto               matchesLink = [&](json::Value row) {
        return !link || (link->team.empty() ? row["host"].str() == link->host
                                            : row["id"].str() == link->team);
    };
    for (const auto row : doc.root()["workspaces"]) {
        const auto id = row["id"].str();
        if (!validId(id, "TE") || !matchesLink(row))
            continue;
        if (selector.empty())
            rows.push_back(row);
        else if (casefold(id) == selector) {
            team = id;
            return {};
        } else {
            const auto host = row["host"].str();
            if (casefold(row["name"].str()) == selector ||
                host.substr(0, host.find('.')) == selector)
                names.push_back(row);
        }
    }
    const auto known = rows;
    if (!selector.empty())
        rows = std::move(names);
    if (rows.empty() && link)
        return mismatch();
    if (rows.empty() && !selector.empty()) {
        // Name what the caller can choose from, so that no listing call is needed.
        json::Writer w;
        w.beginObject().key("error").value("workspace-not-found").key("candidates").beginArray();
        for (const auto row : known)
            w.value(row);
        return Reply(13, w.endArray().endObject().take());
    }
    if (rows.empty())
        return error(12, "no-workspaces");
    if (rows.size() > 1 && selector.empty()) {
        std::vector<json::Value> active;
        for (const auto row : rows)
            if (row["active"].boolean())
                active.push_back(row);
        if (active.size() == 1)
            rows = std::move(active);
    }
    if (rows.size() != 1) {
        json::Writer w;
        w.beginObject().key("error").value("ambiguous-workspace").key("candidates").beginArray();
        for (const auto row : rows)
            w.value(row);
        return Reply(14, w.endArray().endObject().take());
    }
    team = rows[0]["id"].str();
    return {};
}

std::optional<Reply> liveExchange(
    Desktop        &desktop,
    View            team,
    std::string     command,
    Deadline        until,
    json::Document &doc,
    bool            preview,
    bool            change
) {
    auto answer = submitJob(desktop, std::move(command), until, change);
    if (!answer)
        return error(95, "native-read-unavailable");
    if (!doc.parse(std::move(answer->result)))
        return error(change ? 31 : 16, "invalid-desktop-reply");
    if (answer->code) {
        if (doc.root().has("error"))
            return Reply(answer->code, json::write(doc.root()));
        return commandError(answer->code, doc.root());
    }
    if (doc.root()["workspace"].str() != team ||
        doc.root()["status"].str() != (preview ? "dry_run" : "done"))
        return error(change || preview ? 31 : 16, "unexpected-desktop-result");
    return {};
}

std::optional<Command> catalogCommand(const Args &args) {
    auto command = parse(args);
    if (!command)
        return historyCommand(args);
    return Command{
        .kind      = Command::Catalog,
        .timeout   = command->timeout,
        .arguments = args,
        .mutation  = command->change || command->preview || command->action.starts_with("draft ")
    };
}

std::optional<Reply> runCatalog(Desktop &desktop, const Command &command, Deadline until) {
    const auto parsed = parse(command.arguments);
    if (!parsed)
        return runHistory(desktop, command, until);
    if (command.mutation && (!validId(parsed->workspace, "TE") ||
                             ((parsed->action == "send" || parsed->action.starts_with("draft ")) &&
                              !parsed->workspace.starts_with('T'))))
        return error(2, "exact-team-id-required");
    std::string team;
    if (auto failure = selectLiveWorkspace(desktop, parsed->workspace, until, team))
        return failure->code == 95 ? std::nullopt : std::move(failure);
    const auto               fields = parsed->fields.root();
    json::Document           doc;
    std::string              body, blocksText, peer, channel, item;
    json::Document           blockInput;
    json::Value              blocks;
    std::vector<std::string> channels, users;
    if (command.mutation) {
        const auto filename  = fields["input_file"].str();
        const auto blockFile = fields["blocks_file"].str();
        if (filename == "-" && blockFile == "-")
            return error(2, "stdin-used-twice");
        if (auto failure = readBody(filename, command.input, body))
            return failure;
        if (auto failure = readBody(blockFile, command.input, blocksText))
            return failure;
        if (!blocksText.empty()) {
            if (!blockInput.parse(std::move(blocksText)))
                return error(2, "invalid-blocks-json");
            blocks = blockInput.root();
            if (blocks.isObject()) {
                for (const auto value : blocks)
                    if (value.key() != "text" && value.key() != "blocks")
                        return error(2, "ambiguous-slack-message-input");
                const auto fallback = blocks["text"];
                if (!body.empty() && !fallback.str().empty())
                    return error(2, "ambiguous-slack-message-input");
                if (fallback.exists() && !fallback.isString())
                    return error(2, "invalid-blocks-fallback-text");
                if (body.empty())
                    body = fallback.str();
                blocks = blocks["blocks"];
            }
            if (!blocks.isArray() || !blocks.size())
                return error(2, "blocks-must-be-a-nonempty-array-of-objects");
            for (const auto value : blocks)
                if (!value.isObject())
                    return error(2, "blocks-must-be-a-nonempty-array-of-objects");
        }
        if (parsed->action == "send" && body.empty() && !blocks.exists())
            return error(2, "send-needs-text-or-blocks");
        if (const auto target = fields["channel"].str(); !target.empty()) {
            if (auto failure = resolveLiveTarget(desktop, team, target, until, channel, peer))
                return failure->code == 95 ? error(11, "desktop-result-unavailable")
                                           : std::move(*failure);
            if (!peer.empty() && fields["expect_user"].exists() &&
                fields["expect_user"].str() != peer)
                return error(2, "dm-peer-mismatch");
        }
        if (const auto selected = fields["item"].str();
            selected.starts_with('#') || selected.starts_with('@')) {
            std::string ignored;
            if (auto failure = resolveLiveTarget(desktop, team, selected, until, item, ignored))
                return failure->code == 95 ? error(11, "desktop-result-unavailable")
                                           : std::move(*failure);
        }
        for (const auto key : {"channels", "users"}) {
            auto &items = View(key) == "channels" ? channels : users;
            for (const auto entry : fields[key]) {
                std::string id, ignored;
                if (auto failure = resolveLiveTarget(
                        desktop, team, entry.str(), until, id, ignored, View(key) == "users"
                    ))
                    return failure->code == 95 ? error(11, "desktop-result-unavailable")
                                               : std::move(*failure);
                items.push_back(std::move(id));
            }
        }
    }
    const auto fetch = [&](View cursor) -> std::optional<Reply> {
        json::Writer w;
        w.beginObject().key("workspace").value(team).key("action").value(parsed->action);
        for (const auto value : fields) {
            const auto key = value.key();
            if (key == "input_file" || key == "blocks_file" || (!cursor.empty() && key == "cursor"))
                continue;
            if (key == "channel" && !channel.empty())
                w.key(key).value(channel);
            else if (key == "item" && !item.empty())
                w.key(key).value(item);
            else if (key == "channels" || key == "users") {
                w.key(key).beginArray();
                for (const auto &id : key == "channels" ? channels : users)
                    w.value(id);
                w.endArray();
            } else if (key != "expect_user" || peer.empty())
                w.key(key).value(value);
        }
        if (!peer.empty() &&
            (parsed->action == "send" || contains(schema(parsed->action)->fields, "expect_user")))
            w.key("expect_user").value(peer);
        if (!body.empty())
            w.key("text").value(body);
        if (blocks.exists())
            w.key("blocks").value(blocks);
        if (!cursor.empty())
            w.key("cursor").value(cursor);
        return liveExchange(
            desktop, team, w.endObject().take(), until, doc, parsed->preview, parsed->change
        );
    };
    if (auto failure = fetch({})) {
        if (failure->code != 95)
            return failure;
        if (command.mutation)
            return error(11, "desktop-result-unavailable");
        return {};
    }
    json::Writer out;
    out.beginObject();
    const View key = parsed->allPages ? View(parsed->action).substr(10) : View{};
    for (const auto value : doc.root())
        if (value.key() != "untrusted_slack_content" &&
            (!parsed->allPages || (value.key() != key && value.key() != "next_cursor")))
            out.key(value.key()).value(value);
    if (parsed->allPages) {
        std::set<std::string> seen;
        out.key(key).beginArray();
        for (;;) {
            for (const auto row : doc.root()[key])
                out.value(row);
            const auto cursor = json::owned(doc.root()["next_cursor"]);
            if (cursor.empty())
                break;
            if (!seen.insert(cursor).second)
                return error(16, "repeated-directory-cursor");
            if (auto failure = fetch(cursor))
                return failure->code == 95 ? error(15, "desktop-result-unavailable")
                                           : std::move(*failure);
        }
        out.endArray().key("next_cursor").value("");
    }
    out.key("untrusted_slack_content").value(true);
    auto result = out.endObject().take();
    if (!parsed->csv)
        return Reply(0, std::move(result));
    json::Document data;
    data.parse(std::move(result));
    const bool     channelCsv   = parsed->action == "directory channels";
    constexpr View roomFields[] = {"id", "name", "topic", "purpose", "member_count", "cursor"};
    constexpr View userFields[] = {
        "id", "name", "real_name", "display_name", "email", "title", "dm_channel_id"
    };
    const auto  columns = channelCsv ? std::span(roomFields, std::size(roomFields))
                                     : std::span(userFields, std::size(userFields));
    std::string csv = channelCsv ? "id,name,topic,purpose,memberCount,cursor\n"
                                 : "UserID,UserName,RealName,DisplayName,Email,Title,DMChannelID\n";
    const auto  rows  = data.root()[channelCsv ? "channels" : "users"];
    size_t      index = 0;
    for (const auto row : rows) {
        ++index;
        for (size_t i = 0; i < columns.size(); ++i) {
            if (i)
                csv += ',';
            const auto key    = columns[i];
            const auto value  = row[key];
            const auto cell   = key == "cursor" && index == rows.size()
                                    ? json::owned(data.root()["next_cursor"])
                                : value.isInt() ? std::to_string(value.exactInteger())
                                                : json::owned(value);
            const bool escape = cell.find_first_of(",\n\r\"") != std::string::npos;
            if (escape)
                csv += '"';
            for (const auto symbol : cell) {
                if (symbol == '"')
                    csv += '"';
                csv += symbol;
            }
            if (escape)
                csv += '"';
        }
        csv += '\n';
    }
    Reply converted(0, std::move(csv));
    converted.raw = true;
    return converted;
}

std::optional<Reply> capabilities(const Args &args) {
    if (args.size() < 2 || args[0] != "capabilities")
        return {};
    View team;
    if (args.size() == 2 && View(args[1]).starts_with("--workspace="))
        team = View(args[1]).substr(12);
    else if (args.size() == 3 && args[1] == "--workspace")
        team = args[2];
    else
        return {};
    if (!validId(team, "TE"))
        return error(2, "exact-team-id-required");
    const auto     path = file::join(configDirectory(), "agent-cli-permissions.json");
    json::Document rules;
    if (file::exists(path)) {
        Fd fd = openPrivateFile(path);
        if (!fd)
            return error(30, "invalid-cli-permission-file");
        auto snapshot = privateSnapshot(fd.get(), 65536);
        if (!snapshot)
            return error(30, "invalid-cli-permission-file");
        auto text = std::move(*snapshot);
        if (!rules.parse(std::move(text)) || rules.root()["v"].exactInteger() != 1 ||
            !rules.root()["workspaces"].isObject())
            return error(30, "invalid-cli-permission-file");
    }
    std::map<View, bool> actions{{"status", false}, {"read", false}};
    for (const auto &definition : options)
        actions[definition.action] = contains(definition.fields, "apply") ||
                                     contains(definition.fields, "send") ||
                                     definition.action == "files download";
    const auto   workspace = rules.root()["workspaces"][team];
    const auto   enabled   = workspace["enabled_actions"];
    json::Writer w;
    w.beginObject().key("workspace").value(team).key("actions").beginArray();
    for (const auto &[action, guarded] : actions) {
        if (enabled.exists() && !enabled.isNull()) {
            bool found = false;
            if (enabled.isArray())
                for (const auto item : enabled)
                    found |= item.str() == action;
            if (!found)
                continue;
        }
        w.beginObject().key("action").value(action);
        if (guarded) {
            auto grant = workspace[action];
            if (!grant.exists() && action == "files download")
                grant = rules.root()["workspaces"]["*"][action];
            w.key("grant");
            if (grant.exists())
                w.value(grant);
            else
                w.value(false);
        }
        w.endObject();
    }
    return Reply(0, w.endArray().endObject().take());
}

std::string catalogHelp(View action) {
    const auto *definition = schema(action);
    if (!definition)
        return {};
    std::string usage = "Usage: msga-slack " + std::string(action);
    if (definition->positionalQuery)
        usage += action == "search" ? " [QUERY]" : " QUERY";
    usage += " [--workspace TEAM] [--timeout SECONDS] [--start-app]\n";
    for (auto field : str::split(definition->fields, ' ')) {
        if (field.empty() || (field == "query" && definition->positionalQuery))
            continue;
        if (field == "channel" && (action.starts_with("draft ") || action == "send"))
            field = "to";
        else if (field == "file")
            field = "file_id";
        else if (field == "input_file")
            field = "file";
        else if (field == "types")
            field = "channel_types";
        else if (field == "type" && action == "saved list")
            field = "filter";
        else if (field == "max_messages")
            field = action == "unreads" ? "max_messages_per_channel" : "max_messages_per_item";
        else if (field == "filter_in_channel")
            field = "in";
        else if (field == "filter_in_im_or_mpim")
            field = "in_dm";
        else if (field == "filter_users_with")
            field = "with_user";
        else if (field == "filter_users_from")
            field = "from_user";
        else if (field == "filter_threads_only")
            field = "threads_only";
        else if (field.starts_with("filter_date_"))
            field.remove_prefix(12);
        std::string name(field);
        std::replace(name.begin(), name.end(), '_', '-');
        usage += "  --" + name;
        if (!contains(
                "apply send allow_broadcast include_messages include_count include_users "
                "include_disabled mentions_only include_muted threads_only",
                field
            ))
            usage += " VALUE";
        usage += '\n';
    }
    if (action.starts_with("directory "))
        usage += "  --format json|csv\n";
    if (action == "files download")
        usage += "  --out PATH (or - for base64 JSON)\n";
    if (action == "search")
        usage += "  --live (ask Slack even when the cache has matches)\n"
                 "  --allow-stale (cache only)\n"
                 "  --json (full records), --format csv, --fields ts,author,text\n"
                 "Prints one line per message. Dates are YYYY-MM-DD. --in takes '#channel'\n"
                 "or a channel ID.\n";
    return usage;
}

} // namespace cli
