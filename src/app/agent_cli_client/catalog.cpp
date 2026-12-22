#include "app/agent_cli_client/catalog.h"
#include "app/agent_cli/grants.h"
#include "app/agent_cli_client/cache.h"
#include "app/agent_cli_client/download.h"
#include "app/agent_cli_client/environment.h"
#include "app/agent_cli_client/history.h"
#include "app/agent_cli_client/input.h"

#include "base/str.h"

#include "app/agent_cli_client/unicode.h"

#include <algorithm>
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
    View required        = {};

    // Changes Slack once --apply or --send is given.
    bool writes() const { return oneOf("apply", fields) || oneOf("send", fields); }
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
    {"files info", "file", false, false, "file"},
    {"files download", "file", false, false, "file"},
    {"draft list", "channel", false, false, "workspace"},
    {"draft show", "id", false, false, "workspace id"},
    {"draft create",
     "channel thread expect_user allow_broadcast apply input_file",
     false,
     false,
     "workspace channel input_file"},
    {"draft update",
     "channel thread expect_user id expect_updated allow_broadcast apply input_file",
     false,
     false,
     "workspace channel id expect_updated input_file"},
    {"draft delete",
     "channel thread expect_user id expect_updated apply",
     false,
     false,
     "workspace channel id expect_updated"},
    {"send",
     "channel thread expect_user allow_broadcast send input_file blocks_file content_type",
     false,
     false,
     "workspace channel"},
    {"edit",
     "channel thread ts expect_user allow_broadcast apply input_file blocks_file content_type",
     false,
     false,
     "workspace channel ts"},
    {"reaction add", "channel ts emoji apply", false, false, "workspace channel ts emoji"},
    {"reaction remove", "channel ts emoji apply", false, false, "workspace channel ts emoji"},
    {"channel join", "channel apply", false, false, "workspace channel"},
    {"channel leave", "channel apply", false, false, "workspace channel"},
    {"channel mark", "channel ts apply", false, false, "workspace channel"},
    {"saved update", "item ts mark date_due apply", false, false, "workspace item ts"},
    {"saved add", "item ts apply", false, false, "workspace item ts"},
    {"saved remove", "item ts apply", false, false, "workspace item ts"},
    {"saved clear-completed", "apply", false, false, "workspace"},
    {"groups join", "group apply", false, false, "workspace group"},
    {"groups leave", "group apply", false, false, "workspace group"},
    {"groups create", "name handle description channels apply", false, false, "workspace name"},
    {"groups update",
     "group name handle description channels apply",
     false,
     false,
     "workspace group"},
    {"groups members", "group users apply", false, false, "workspace group users"},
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

bool isFlag(View field) {
    return oneOf(
        field,
        "include_messages include_count include_users include_disabled mentions_only "
        "include_muted filter_threads_only apply send allow_broadcast"
    );
}

struct Alias {
    View option, field;
};

constexpr Alias aliases[] = {
    {"file", "input_file"},
    {"to", "channel"},
    {"file_id", "file"},
    {"filter", "type"},
    {"channel_types", "types"},
    {"max_messages_per_channel", "max_messages"},
    {"max_messages_per_item", "max_messages"},
    {"in", "filter_in_channel"},
    {"in_dm", "filter_in_im_or_mpim"},
    {"with_user", "filter_users_with"},
    {"from_user", "filter_users_from"},
    {"before", "filter_date_before"},
    {"after", "filter_date_after"},
    {"on", "filter_date_on"},
    {"during", "filter_date_during"},
    {"threads_only", "filter_threads_only"},
};

View optionName(View option) {
    for (const auto &alias : aliases)
        if (alias.option == option)
            return alias.field;
    return option;
}

View helpName(View field, View action) {
    if ((field == "channel" && !action.starts_with("draft ") && !oneOf(action, "send edit")) ||
        (field == "type" && action != "saved list"))
        return field;
    for (const auto &alias : aliases) {
        if (alias.field != field)
            continue;
        if (alias.option == "max_messages_per_channel" && action != "unreads")
            continue;
        return alias.option;
    }
    return field;
}

bool positive(View input, int64_t &value) {
    return parseInteger(input, value) && value > 0;
}

struct Parsed {
    std::string    action, workspace, out;
    int            timeout = 120;
    json::Document fields;
    bool           allPages = false, csv = false;
    Effect         effect = Effect::None;
};

std::optional<Parsed> parse(const Args &args) {
    if (args.empty())
        return {};
    std::string action = args.front();
    size_t      first  = 1;
    if (!oneOf(action, "search unreads send edit")) {
        if (args.size() < 2)
            return {};
        action += " " + args[1];
        first = 2;
    }
    const auto *definition = schema(action);
    if (!definition)
        return {};
    bool   live = false, positional = false, done = false, timed = false;
    bool   haveLimit = false, haveCursor = false, haveCount = false, haveMessages = false;
    Parsed result{.action = action};
    if (definition->writes())
        result.effect = Effect::Preview;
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
        if (isFlag(key) && oneOf(key, definition->fields)) {
            if (eq != View::npos ||
                (negative && key != "include_messages" && key != "include_count") ||
                !written.emplace(key).second)
                return {};
            fields.key(key).value(!negative);
            if (key == "apply" || key == "send")
                result.effect = Effect::Change;
            haveMessages |= key == "include_messages";
            haveCount |= key == "include_count";
            continue;
        }
        View value;
        if (negative || !optionValue(args, i, eq, value))
            return {};
        if (key == "workspace")
            result.workspace = value;
        else if (key == "timeout") {
            int64_t count = 0;
            if (!positive(value, count))
                return {};
            result.timeout = int(std::min<int64_t>(count, 3600));
            timed          = true;
        } else if (action == "files download" && (key == "output" || key == "out")) {
            result.out = value;
        } else if (key == "format" && action.starts_with("directory ")) {
            if (value != "json" && value != "csv")
                return {};
            result.csv = value == "csv";
        } else if (
            oneOf(key, definition->fields) && !written.contains(key) &&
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
                if (!parseInteger(value, epoch))
                    return {};
                fields.key(key).value(epoch);
            } else if (key == "channels" || key == "users") {
                fields.key(key).beginArray().value(value);
                for (; eq == View::npos && optionValue(args, i, eq, value);)
                    fields.value(value);
                fields.endArray();
            } else {
                if (key == "sort" && value != "name" && value != "popularity")
                    return {};
                if (action == "saved list" && key == "type" &&
                    !oneOf(value, "saved completed archived"))
                    return {};
                if (((key == "ts" || key == "thread") && !slackTimestamp(value)) ||
                    (key == "content_type" && !oneOf(value, "text/plain text/markdown")))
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
    if (action == "users search" && !positional)
        return {};
    if (!result.workspace.empty())
        written.emplace("workspace");
    str::Splitter required(definition->required, ' ');
    for (View field; required.next(&field);)
        if (!field.empty() && !written.contains(field))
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
    // A 1 GiB file at 1 MiB/s, with room to spare.
    if (action == "files download" && !timed)
        result.timeout = 1200;
    result.fields.parse(fields.endObject().take());
    return result;
}

} // namespace

std::optional<Reply> listWorkspaces(
    View                      selector,
    const MessageLink        *link,
    Deadline                  until,
    json::Document           &listed,
    std::vector<json::Value> &rows
) {
    auto answer = askDesktop(R"({"action":"workspaces"})", until);
    if (answer.code)
        return answer;
    listed.parse(std::move(answer.result));
    const auto all = listed.root()["workspaces"];
    if (!all.isArray())
        return error(16, "failed-to-list-workspaces");
    const auto key = casefold(selector);
    for (const auto row : all) {
        const auto id = row["id"].str(), host = row["host"].str();
        if (!validId(id, "TE") || (link && !link->matchesWorkspace(id, host)))
            continue;
        if (key.empty() || casefold(id) == key || casefold(row["name"].str()) == key ||
            host.substr(0, host.find('.')) == key)
            rows.push_back(row);
    }
    if (rows.empty() && link)
        return unverifiedPermalinkWorkspace();
    if (rows.empty() && !key.empty())
        return candidates(13, "workspace-not-found", all);
    if (rows.size() > 1 && !key.empty())
        return candidates(14, "ambiguous-workspace", rows);
    return {};
}

std::optional<Reply> signedIn(View team, Deadline until, json::Document &identity) {
    json::Writer request;
    request.beginObject().key("action").value("status").key("workspace").value(team);
    return liveExchange(team, request.endObject().take(), until, identity);
}

std::optional<Reply>
selectLiveWorkspace(View workspace, Deadline until, std::string &team, const MessageLink *link) {
    json::Document doc;
    if (validId(workspace, "TE")) {
        if (link && !link->team.empty() && link->team != workspace)
            return unverifiedPermalinkWorkspace();
        if (link && link->team.empty()) {
            if (auto failure = signedIn(workspace, until, doc))
                return failure;
            if (doc.root()["workspace_host"].str() != link->host)
                return unverifiedPermalinkWorkspace();
        }
        team = workspace;
        return {};
    }
    std::vector<json::Value> rows;
    if (auto failure = listWorkspaces(workspace, link, until, doc, rows))
        return failure;
    if (rows.empty())
        return error(12, "no-workspaces");
    auto chosen = rows.begin();
    if (rows.size() > 1)
        chosen = std::ranges::find_if(rows, [](auto row) { return row["active"].boolean(); });
    if (chosen == rows.end())
        return candidates(14, "ambiguous-workspace", rows);
    team = (*chosen)["id"].str();
    return {};
}

std::optional<Reply>
liveExchange(View team, View request, Deadline until, json::Document &doc, Effect effect) {
    const bool change = effect == Effect::Change;
    auto       answer = askDesktop(request, until, change);
    if (!doc.parse(std::move(answer.result)))
        return error(change ? 31 : 16, "invalid-desktop-reply");
    if (answer.code)
        return desktopError(answer.code, doc.root());
    if (doc.root()["workspace"].str() != team ||
        doc.root()["status"].str() != (effect == Effect::Preview ? "dry_run" : "done"))
        return error(effect == Effect::None ? 16 : 31, "unexpected-desktop-result");
    return {};
}

std::optional<Command> catalogCommand(const Args &args) {
    const auto command = parse(args);
    return command
               ? std::optional(
                     Command{
                         .kind = Command::Catalog, .timeout = command->timeout, .arguments = args
                     }
                 )
               : std::nullopt;
}

Reply runCatalog(const Command &command, Deadline until) {
    const auto  parsed = parse(command.arguments);
    const bool  writes = schema(parsed->action)->writes();
    std::string team;
    const bool  drafts = parsed->action.starts_with("draft ");
    if ((writes || drafts) &&
        !validId(parsed->workspace, drafts || oneOf(parsed->action, "send edit") ? "T" : "TE"))
        return error(2, "exact-team-id-required");
    if (auto failure = selectLiveWorkspace(parsed->workspace, until, team))
        return std::move(*failure);
    const auto fields = parsed->fields.root();
    if (parsed->action == "files download")
        return download(team, fields["file"].str(), parsed->out, until);
    Message                                  message;
    std::string                              peer, channel;
    std::string                              item;
    std::map<View, std::vector<std::string>> lists; // --channels and --users as IDs
    if (writes || drafts) {
        if (auto failure = message.read(
                fields["input_file"].str(), fields["blocks_file"].str(), command.input
            ))
            return std::move(*failure);
        if (oneOf(parsed->action, "send edit") && message.body.empty() && !message.blocks.exists())
            return error(2, parsed->action + "-needs-text-or-blocks");
        if (const auto target = fields["channel"].str(); !target.empty())
            if (auto failure = resolveLiveTarget(team, target, until, channel, peer))
                return std::move(*failure);
        if (const auto expected = fields["expect_user"].str(peer);
            !peer.empty() && expected != peer)
            return error(2, "dm-peer-mismatch");
        std::string ignored;
        if (const auto name = fields["item"].str(); name.starts_with('#') || name.starts_with('@'))
            if (auto failure = resolveLiveTarget(team, name, until, item, ignored))
                return std::move(*failure);
        for (const View key : {"channels", "users"})
            for (const auto entry : fields[key])
                if (auto failure = resolveLiveTarget(
                        team, entry.str(), until, lists[key].emplace_back(), ignored, key == "users"
                    ))
                    return std::move(*failure);
    }
    json::Document doc;
    const auto     fetch = [&](View cursor) -> std::optional<Reply> {
        json::Writer w;
        w.beginObject().key("workspace").value(team).key("action").value(parsed->action);
        for (const auto value : fields) {
            const auto key = value.key();
            if (oneOf(key, "input_file blocks_file") || (!cursor.empty() && key == "cursor"))
                continue;
            if (key == "channel" && !channel.empty())
                w.key(key).value(channel);
            else if (key == "item" && !item.empty())
                w.key(key).value(item);
            else if (const auto ids = lists.find(key); ids != lists.end()) {
                w.key(key).beginArray();
                for (const auto &id : ids->second)
                    w.value(id);
                w.endArray();
            } else if (key != "expect_user" || peer.empty())
                w.key(key).value(value);
        }
        if (!peer.empty() && writes)
            w.key("expect_user").value(peer);
        if (!message.body.empty())
            w.key("text").value(message.body);
        if (message.blocks.exists())
            w.key("blocks").value(message.blocks);
        if (!cursor.empty())
            w.key("cursor").value(cursor);
        return liveExchange(team, w.endObject().take(), until, doc, parsed->effect);
    };
    if (auto failure = fetch({}))
        return std::move(*failure);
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
                return std::move(*failure);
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
            const auto key   = columns[i];
            const auto value = row[key];
            const auto cell  = key == "cursor" && index == rows.size()
                                   ? json::owned(data.root()["next_cursor"])
                               : value.isInt() ? std::to_string(value.integer())
                                               : json::owned(value);
            appendCsvField(csv, cell);
        }
        csv += '\n';
    }
    Reply converted(0, std::move(csv));
    converted.raw = true;
    return converted;
}

std::optional<Reply> capabilities(const Args &args) {
    if (args.empty() || args[0] != "capabilities")
        return {};
    View       team;
    size_t     i    = 1;
    const auto word = args.size() > 1 ? View(args[1]) : View();
    if (word.substr(0, word.find('=')) != "--workspace" ||
        !optionValue(args, i, word.find('='), team) || i + 1 != args.size())
        return error(2, "invalid-arguments");
    if (!validId(team, "TE"))
        return error(2, "exact-team-id-required");
    const agent_cli::Grants grants(configDirectory(), team);
    if (!grants.usable())
        return error(30, "invalid-cli-permission-file");
    std::set<View> actions{"status", "read"};
    for (const auto &definition : options)
        actions.insert(definition.action);
    json::Writer w;
    w.beginObject().key("workspace").value(team).key("actions").beginArray();
    for (const auto action : actions) {
        if (!grants.enabled(action))
            continue;
        w.beginObject().key("action").value(action);
        const auto *definition = schema(action);
        const bool  download   = action == "files download";
        if (download || (definition && definition->writes())) {
            const auto grant = download ? grants.downloads() : grants.changes(action);
            w.key("grant");
            if (grant.exists())
                w.value(grant);
            else
                w.value(false);
        }
        if (download)
            w.key("download_limit_mib").value(grants.downloadLimit() / agent_cli::kMiB);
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
    str::Splitter fields(definition->fields, ' ');
    for (View field; fields.next(&field);) {
        if (field.empty() || (field == "query" && definition->positionalQuery))
            continue;
        std::string name(helpName(field, action));
        std::replace(name.begin(), name.end(), '_', '-');
        usage += "  --" + name;
        if (!isFlag(field))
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
