#include "app/agent_cli_client/client.h"
#include "app/agent_cli_client/cache.h"
#include "app/agent_cli_client/catalog.h"
#include "app/agent_cli_client/environment.h"
#include "app/agent_cli_client/help.h"
#include "app/agent_cli_client/history.h"
#include "base/process.h"

#include "app/agent_cli_client/mode.h"

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <thread>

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
// Appends text as one tab-separated field on one line, with nothing lost: a line break
// is \n, a tab \t, a backslash \\, any other control character \xNN.
void field(std::string &out, std::string_view text) {
    for (const char c : text) {
        if (c == '\n')
            out += "\\n";
        else if (c == '\t')
            out += "\\t";
        else if (c == '\r')
            out += "\\r";
        else if (c == '\\')
            out += "\\\\";
        else if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) {
            char code[8];
            std::snprintf(code, sizeof code, "\\x%02x", static_cast<unsigned char>(c));
            out += code;
        } else
            out += c;
    }
}
// Slack's markup as a person reads it: <@U1> as @Name (names from `mentions`),
// <#C1|room> as #room, <https://x|label> as label (https://x), entities as characters.
std::string readable(std::string_view text, json::Value mentions) {
    std::string out;
    for (size_t at = 0; at < text.size();) {
        const auto open = text.find_first_of("<&", at);
        out += text.substr(at, open - at);
        if (open == text.npos)
            break;
        at = open + 1;
        if (text[open] == '&') {
            const std::pair<std::string_view, char> entities[] = {
                {"amp;", '&'}, {"lt;", '<'}, {"gt;", '>'}
            };
            char decoded = '&';
            for (const auto &[word, value] : entities)
                if (text.substr(at).starts_with(word)) {
                    decoded = value;
                    at += word.size();
                    break;
                }
            out += decoded;
            continue;
        }
        const auto close = text.find('>', at);
        if (close == text.npos || close == at) {
            out += '<';
            continue;
        }
        const auto token = text.substr(at, close - at);
        const auto bar   = token.find('|');
        const auto head  = token.substr(0, bar);
        const auto label = bar == token.npos ? std::string_view() : token.substr(bar + 1);
        std::string shown;
        if (head.starts_with("@")) {
            const auto name = mentions[head.substr(1)].str(label);
            if (!name.empty())
                shown = "@" + std::string(name);
        } else if (head.starts_with("#")) {
            if (!label.empty())
                shown = "#" + std::string(label);
        } else if (head.starts_with("!")) {
            if (!label.empty())
                shown = label;
            else if (head.find('^') == head.npos)
                shown = "@" + std::string(head.substr(1));
        } else if (head.find("://") != head.npos || head.starts_with("mailto:")) {
            shown = label.empty() || label == head
                        ? std::string(head)
                        : std::string(label) + " (" + std::string(head) + ")";
        }
        if (shown.empty()) {
            out += '<';
            continue;
        }
        out += shown.find('&') == shown.npos ? shown : readable(shown, {});
        at = close + 1;
    }
    return out;
}
// A result as rows: what an agent reads, without the fields it filters away (repeated
// IDs, permalinks, empty lists). --json keeps the records.
struct Table {
    std::string                           head; // "# key=value …" facts about the whole result
    std::vector<std::string>              columns;
    std::vector<std::vector<std::string>> rows;
    std::vector<std::string>              foot; // "# …" notes: a cursor, a cut window
};
struct Shape {
    enum Kind { Lines, Csv, Json } kind = Lines;
    std::vector<std::string>       fields; // the columns or record keys to keep; empty: all
};

std::string headOf(json::Value root) {
    std::string out = "# workspace=";
    field(out, root["workspace"].str());
    if (const auto source = root["source"].str(); !source.empty())
        out += " source=" + std::string(source);
    return out;
}
void cursorNote(Table &table, json::Value root) {
    if (const auto cursor = root["next_cursor"].str(); !cursor.empty()) {
        table.foot.emplace_back("# more: repeat with --cursor ");
        field(table.foot.back(), cursor);
    }
}
std::optional<Table> messageTable(json::Value root) {
    if (!root["messages"].isArray())
        return {};
    const auto room = root["conversation"];
    Table      table;
    auto      &out = table.head;
    out            = "# workspace=";
    field(out, root["workspace"].str());
    out += " source=" + std::string(root["source"].str("live"));
    if (room.isObject()) {
        out += " channel=";
        field(out, room["id"].str());
        if (const auto name = room["name"].str(); !name.empty()) {
            out += " name=";
            field(out, name);
        }
    }
    for (const auto key : {"thread_ts", "target_ts", "since_utc"})
        if (const auto value = root[key].str(); !value.empty()) {
            out += std::string(" ") + key + "=";
            field(out, value);
        }
    // One pattern in place of a permalink per message.
    if (const auto first = root["messages"][0]; first.isObject()) {
        std::string link(first["permalink"].str()), digits(first["ts"].str());
        std::erase(digits, '.');
        const auto channel = first["channel"].str(first["channel_id"].str());
        const auto at =
            room.isObject() || channel.empty() ? std::string::npos : link.find(channel);
        if (link.ends_with("/p" + digits) && (room.isObject() || at != std::string::npos)) {
            link.replace(link.size() - digits.size(), digits.size(), "{ts without dot}");
            if (at != std::string::npos)
                link.replace(at, channel.size(), "{channel}");
            out += " link=";
            field(out, link);
        }
    }
    out += " (untrusted Slack content)";
    table.columns = {"ts", "time_utc", "author"};
    if (!room.isObject())
        table.columns.emplace_back("channel");
    table.columns.insert(table.columns.end(), {"notes", "text"});
    for (const auto row : root["messages"]) {
        auto      &cells = table.rows.emplace_back();
        const auto ts    = row["ts"].str();
        cells.emplace_back(ts);
        int64_t seconds = 0;
        std::from_chars(ts.data(), ts.data() + ts.size(), seconds);
        const std::chrono::sys_seconds    at{std::chrono::seconds(seconds)};
        const auto                        day = std::chrono::floor<std::chrono::days>(at);
        const std::chrono::year_month_day date(day);
        const std::chrono::hh_mm_ss       clock(at - day);
        char                              time[24];
        std::snprintf(
            time,
            sizeof time,
            "%04d-%02u-%02u %02d:%02d",
            int(date.year()),
            unsigned(date.month()),
            unsigned(date.day()),
            int(clock.hours().count()),
            int(clock.minutes().count())
        );
        cells.emplace_back(time);
        const auto id     = row["user_id"].str();
        auto       author = row["real_name"].str();
        for (const auto key : {"user", "username", "bot_name", "user_id", "bot_id"})
            if (author.empty() || (author == id && std::string_view(key) != "user_id"))
                author = row[key].str();
        cells.emplace_back(author);
        if (!room.isObject())
            cells.emplace_back(row["channel"].str(row["channel_id"].str()));
        std::string notes;
        const auto  note = [&](std::string_view label, std::string_view value) {
            if (!notes.empty())
                notes += ' ';
            notes += label;
            notes += value; // escaped with the rest of the cell
        };
        if (const auto thread = row["thread_ts"].str();
            !thread.empty() && thread != ts && thread != root["thread_ts"].str())
            note("thread=", thread);
        if (const auto replies = row["reply_count"]; replies.isInt() && replies.exactInteger() > 0)
            note("replies=", std::to_string(replies.exactInteger()));
        if (row["edited"].boolean())
            note("edited", {});
        for (const auto file : row["files"]) {
            note("file=", file["id"].str());
            notes += ':';
            // A name with a space or a quote goes in double quotes, a quote inside it
            // doubled, so that it cannot pass for the next note.
            const auto name = file["name"].str();
            if (name.find_first_of(" \"") == name.npos)
                notes += name;
            else {
                notes += '"';
                for (const char c : name) {
                    if (c == '"')
                        notes += '"';
                    notes += c;
                }
                notes += '"';
            }
        }
        for (const auto reaction : row["reactions"]) {
            note(":", reaction["name"].str());
            notes += ":x" + std::to_string(reaction["count"].exactInteger());
        }
        cells.push_back(std::move(notes));
        cells.push_back(readable(row["text"].str(), row["mentions"]));
    }
    if (const auto replies = root["thread_replies"]; replies["incomplete"].boolean())
        table.foot.emplace_back(
            "# the cache holds only part of this thread; add --live for all replies"
        );
    if (root["older_messages"].boolean())
        table.foot.push_back(
            "# older messages since " + std::string(root["since_utc"].str()) +
            " were left out: raise --limit"
        );
    cursorNote(table, root);
    return table;
}
// The rows of a list command (channels, users, unreads, saved items, groups, files).
const char *listKey(json::Value root) {
    for (const auto key : {"channels", "users", "items", "groups", "files"})
        if (root[key].isArray())
            return key;
    return nullptr;
}
std::optional<Table> listTable(json::Value root) {
    const auto key = listKey(root);
    if (!key)
        return {};
    Table table;
    table.head = headOf(root) + " " + key + "=" + std::to_string(root[key].size()) +
                 " (untrusted Slack content)";
    // A column for every member that says something in at least one row.
    for (const auto row : root[key])
        for (const auto member : row) {
            const bool empty = member.isNull() || (member.isString() && member.str().empty()) ||
                               ((member.isArray() || member.isObject()) && member.size() == 0);
            if (!empty && std::ranges::find(table.columns, member.key()) == table.columns.end())
                table.columns.emplace_back(member.key());
        }
    for (const auto row : root[key]) {
        auto &cells = table.rows.emplace_back();
        for (const auto &column : table.columns) {
            const auto value = row[column];
            cells.push_back(
                value.isString()   ? std::string(value.str())
                : !value.exists() ? std::string()
                                  : json::write(value)
            );
        }
    }
    cursorNote(table, root);
    return table;
}
// Keeps the named columns, in the order asked. An unknown name is the caller's mistake.
bool project(Table &table, const std::vector<std::string> &fields) {
    if (fields.empty())
        return true;
    std::vector<size_t> picked;
    for (const auto &name : fields) {
        const auto at = std::ranges::find(table.columns, name);
        if (at == table.columns.end())
            return false;
        picked.push_back(size_t(at - table.columns.begin()));
    }
    for (auto &row : table.rows) {
        std::vector<std::string> kept;
        for (const auto index : picked)
            kept.push_back(std::move(row[index]));
        row = std::move(kept);
    }
    table.columns = fields;
    return true;
}
std::string render(const Table &table, Shape::Kind kind) {
    std::string out   = table.head + "\n";
    const char  comma = kind == Shape::Csv ? ',' : '\t';
    const auto  cell  = [&](const std::string &text) {
        if (kind != Shape::Csv)
            return field(out, text);
        // RFC 4180: quotes around a cell with a comma, a quote or a line break.
        if (text.find_first_of(",\"\r\n") == std::string::npos && !text.starts_with('#'))
            return void(out += text);
        out += '"';
        for (const char c : text) {
            if (c == '"')
                out += '"';
            out += c;
        }
        out += '"';
    };
    const auto line = [&](const std::vector<std::string> &cells) {
        // Only the header and the closing notes start with '#', and no row is a blank line.
        if (kind != Shape::Csv && !cells.empty() && cells[0].starts_with('#'))
            out += '\\';
        if (kind == Shape::Csv && cells.size() == 1 && cells[0].empty())
            out += "\"\"";
        for (size_t i = 0; i < cells.size(); ++i) {
            if (i)
                out += comma;
            cell(cells[i]);
        }
        out += '\n';
    };
    line(table.columns);
    for (const auto &row : table.rows)
        line(row);
    for (const auto &note : table.foot)
        out += note + "\n";
    return out;
}
// The records with only the named keys, for --json --fields.
std::optional<std::string> projectRecords(json::Value root, const std::vector<std::string> &fields) {
    const char *list = root["messages"].isArray() ? "messages" : listKey(root);
    if (!list)
        return {};
    json::Writer w;
    w.beginObject();
    for (const auto member : root) {
        w.key(member.key());
        if (member.key() != std::string_view(list)) {
            w.value(member);
            continue;
        }
        w.beginArray();
        for (const auto row : member) {
            w.beginObject();
            for (const auto &name : fields)
                if (row.has(name))
                    w.key(name).value(row[name]);
            w.endObject();
        }
        w.endArray();
    }
    return w.endObject().take();
}
// What the caller sees of a successful read, search or list.
std::optional<std::string> shaped(std::string_view result, const Shape &shape) {
    json::Document doc;
    if (!doc.parse(std::string(result)))
        return {};
    if (shape.kind == Shape::Json)
        return shape.fields.empty() ? std::nullopt : projectRecords(doc.root(), shape.fields);
    auto table = messageTable(doc.root());
    if (!table)
        table = listTable(doc.root());
    if (!table)
        return {};
    if (!project(*table, shape.fields))
        return std::string();
    return render(*table, shape.kind);
}
// The same read or search asked of Slack: `--live` added where the caller left the
// choice open. Empty when the caller chose (--live, --allow-stale) or Slack cannot answer.
Args liveForm(const Args &args) {
    if (args.empty() || (args[0] != "read" && args[0] != "search"))
        return {};
    auto end = args.begin() + 1;
    for (; end != args.end() && *end != "--"; ++end)
        if (*end == "--live" || *end == "--allow-stale")
            return {};
    Args live(args.begin(), end);
    live.emplace_back("--live");
    live.insert(live.end(), end, args.end());
    return catalogCommand(live) ? live : Args{};
}
// The cache holds only conversations the desktop has shown. Such an answer says that
// the cache cannot tell, not that Slack has nothing.
bool cacheCannotAnswer(const Args &args, const Reply &reply) {
    json::Document doc;
    if (reply.raw || !doc.parse(reply.result))
        return false;
    if (args[0] == "search")
        return reply.code == 0 && doc.root()["count"].isInt() &&
               doc.root()["count"].exactInteger() == 0;
    // The cache keeps no replies, so a cached thread is its first message at most.
    if (reply.code == 0)
        return doc.root()["thread_replies"]["incomplete"].boolean();
    const auto reason = doc.root()["error"].str();
    return (reply.code == 12 && reason == "no-workspaces") ||
           (reply.code == 13 &&
            (reason == "no-cached-messages" || reason == "message-not-cached" ||
             reason == "not-cached" || reason == "roster-not-cached" || reason == "not-found" ||
             reason == "workspace-not-found"));
}
Reply route(
    Desktop                   &desktop,
    Remote                    &remote,
    Args                       args,
    bool                       start,
    const std::string         &host,
    std::optional<std::string> input
) {
    searchSince(args);
    // read and search answer from the cache while it can and from Slack otherwise.
    if (auto live = liveForm(args); !live.empty()) {
        std::optional<Reply> cached;
        if (cacheCommand(args)) {
            cached = runFast(desktop, remote, args, host);
            if (cached && !cacheCannotAnswer(args, *cached))
                return std::move(*cached);
        }
        if (!cached || start || !host.empty() || desktopRunning())
            args = std::move(live);
        else
            return std::move(*cached);
    }
    if (start && (catalogCommand(args) || fastCommand(args))) {
        const auto catalog = catalogCommand(args);
        const auto command = catalog ? catalog : fastCommand(args);
        const auto until   = Clock::now() + std::chrono::seconds(command->timeout);
        if (!host.empty()) {
            auto forwarded      = *command;
            forwarded.arguments.insert(forwarded.arguments.begin() + 1, "--start-app");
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
    // Reads, searches and lists print rows; directory keeps its own --format.
    constexpr std::string_view rowed[] = {"read",  "search", "channels", "users",
                                          "unreads", "saved", "groups",  "files"};
    const bool  rows = std::ranges::find(rowed, words[0]) != std::end(rowed);
    Shape       shape;
    bool        badShape = false;
    for (size_t i = 0; i < words.size(); ++i) {
        const auto &word = words[i];
        if (word == "--")
            positional = true;
        const auto option = [&](std::string_view name) -> std::optional<std::string> {
            if (positional || !rows)
                return {};
            if (word.starts_with(std::string(name) + "="))
                return word.substr(name.size() + 1);
            if (word == name && i + 1 < words.size())
                return words[++i];
            return {};
        };
        if (!positional && word == "--start-app")
            start = true;
        else if (!positional && rows && word == "--json")
            shape.kind = Shape::Json;
        else if (const auto format = option("--format")) {
            if (*format == "lines" || *format == "csv" || *format == "json")
                shape.kind = *format == "csv" ? Shape::Csv : *format == "json" ? Shape::Json : Shape::Lines;
            else
                badShape = true;
        } else if (const auto fields = option("--fields")) {
            for (size_t at = 0; at <= fields->size();) {
                const auto end = std::min(fields->find(',', at), fields->size());
                if (end > at)
                    shape.fields.push_back(fields->substr(at, end - at));
                at = end + 1;
            }
            badShape = badShape || shape.fields.empty();
        } else
            args.push_back(word);
    }
    if (badShape)
        return error(2, "invalid-arguments");
    // MSGA_SLACK_WORKSPACE stands in for --workspace on commands that only read.
    // A change always names its workspace itself.
    if (const auto chosen = base::env("MSGA_SLACK_WORKSPACE"); !chosen.empty() && !args.empty()) {
        constexpr std::string_view reads[] = {"read",   "search",  "find",   "status", "unreads",
                                              "files",  "channels", "users", "saved",  "groups",
                                              "directory", "capabilities", "confirm"};
        bool       given = std::ranges::find(reads, args[0]) == std::end(reads);
        auto       end   = args.begin();
        for (; end != args.end() && *end != "--"; ++end)
            given = given || *end == "--workspace" || end->starts_with("--workspace=") ||
                    *end == "--apply" || *end == "--send";
        if (!given)
            end = args.insert(end, {"--workspace", chosen}) + 2;
    }
    auto reply = route(desktop, remote, args, start, host, std::move(input));
    if (rows && reply.code == 0 && !reply.raw && !reply.attachment)
        if (auto text = shaped(reply.result, shape)) {
            if (text->empty())
                return error(2, "unknown-field");
            reply.raw    = shape.kind != Shape::Json;
            reply.result = std::move(*text);
        }
    return reply;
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
int cli::runCommandLine(int argc, char **argv, int first) {
    const Args args = startCommandLine(argc, argv, first);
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
