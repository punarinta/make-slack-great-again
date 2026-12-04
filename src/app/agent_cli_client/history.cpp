#include "app/agent_cli_client/history.h"

#include "app/agent_cli_client/cache.h"
#include "app/agent_cli_client/catalog.h"
#include "app/agent_cli_client/unicode.h"
#include "app/agent_cli_client/input.h"
#include "app/agent_cli_client/environment.h"
#include "base/process.h"
#include "base/utf8.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <map>
#include <set>

namespace cli {
namespace {

using View = std::string_view;
using namespace std::chrono;

struct ReadOptions {
    View    workspace, query, cursor, file;
    int64_t thread = 0, limit = 20, windowDays = 0, after = 0;
    int     timeout = 120;
    bool    page = false, activity = false, confirm = false, open = false, navigate = false;
    std::optional<sys_days> since;
};

bool number(View text, int64_t &value) {
    const auto n = std::from_chars(text.data(), text.data() + text.size(), value);
    return n.ec == std::errc{} && n.ptr == text.data() + text.size();
}

std::optional<sys_days> date(View text) {
    if (text.size() != 10 || text[4] != '-' || text[7] != '-')
        return {};
    int64_t y = 0, m = 0, d = 0;
    if (!number(text.substr(0, 4), y) || !number(text.substr(5, 2), m) ||
        !number(text.substr(8, 2), d) || y < 1)
        return {};
    const year_month_day day{year(int(y)), month(unsigned(m)), std::chrono::day(unsigned(d))};
    return day.ok() ? std::optional<sys_days>(sys_days(day)) : std::nullopt;
}

// A span such as 90d, 2w, 3m (30 days each) or 1y (365 days), in days. Zero when it is not one.
int64_t spanDays(View text) {
    int64_t count = 0;
    if (text.size() < 2 || text.size() > 7 || text[0] == '0' ||
        !number(text.substr(0, text.size() - 1), count) || count < 1)
        return 0;
    const char unit = text.back();
    return count * (unit == 'd' ? 1 : unit == 'w' ? 7 : unit == 'm' ? 30 : unit == 'y' ? 365 : 0);
}

std::optional<ReadOptions> parse(const Args &args) {
    if (args.empty() || (args[0] != "read" && args[0] != "confirm" && args[0] != "open"))
        return {};
    ReadOptions options{.confirm = args[0] == "confirm", .open = args[0] == "open"};
    bool        live = options.confirm, positional = false, done = false;
    for (size_t i = 1; i < args.size(); ++i) {
        const View word = args[i];
        if (!done && word == "--") {
            done = true;
            continue;
        }
        if (done || !word.starts_with('-')) {
            if (positional || options.confirm)
                return {};
            options.query = word;
            positional    = true;
            continue;
        }
        if (word == "--live" && !options.confirm)
            live = true;
        else if (word == "--change-operator-view" && options.open)
            options.navigate = true;
        else if (word == "--page" && !options.confirm && !options.open)
            options.page = true;
        else if (word == "--include-activity" && !options.confirm && !options.open)
            options.activity = true;
        else if (word != "--allow-stale") {
            const auto eq = word.find('=');
            if (eq == View::npos &&
                (i + 1 == args.size() || (args[i + 1] != "-" && args[i + 1].starts_with('-'))))
                return {};
            const auto key   = word.substr(0, eq);
            const View value = eq == View::npos ? View(args[++i]) : word.substr(eq + 1);
            if (key == "--workspace")
                options.workspace = value;
            else if (key == "--cursor" && !options.confirm && !options.open)
                options.cursor = value;
            else if (key == "--file" && options.confirm)
                options.file = value;
            else if (key == "--to" && options.confirm) {
                options.query = value;
                positional    = true;
            } else if (key == "--after" && options.confirm) {
                if (!number(value, options.after) || options.after <= 0 ||
                    options.after > INT64_MAX / 1000000)
                    return {};
            } else if (key == "--thread" && !options.open)
                options.thread = slackTimestamp(value);
            else if (key == "--since" && !options.confirm && !options.open) {
                options.since = date(value);
                if (const auto span = spanDays(value); !options.since && span)
                    options.since = floor<days>(system_clock::now()) - days(span);
                if (!options.since)
                    return {};
            } else if (key == "--timeout") {
                int64_t count = 0;
                if (!number(value, count) || count <= 0)
                    return {};
                options.timeout = int(std::min<int64_t>(count, 3600));
            } else if (key == "--limit" && !options.confirm && !options.open) {
                int64_t count = 0;
                if (number(value, count) && count > 0) {
                    options.limit      = count;
                    options.windowDays = 0;
                } else {
                    options.windowDays = spanDays(value);
                    if (!options.windowDays)
                        return {};
                    options.limit = 100;
                }
            } else
                return {};
            if (key == "--thread" && !options.thread)
                return {};
        }
    }
    options.page |= !options.cursor.empty() || options.windowDays > 0;
    if (!live || !positional || (options.confirm && (!options.after || options.file.empty())))
        return {};
    return options;
}

std::string withoutSigils(View name) {
    const auto at = name.find_first_not_of("@#");
    return at == View::npos ? std::string() : std::string(name.substr(at));
}

} // namespace

std::optional<Reply> resolveLiveTarget(
    Desktop     &desktop,
    View         workspace,
    View         query,
    Deadline     until,
    std::string &channel,
    std::string &peer,
    bool         userOnly
) {
    peer.clear();
    if (validId(query, userOnly ? "UW" : "CDG")) {
        channel = query;
        return {};
    }
    const bool person = userOnly || query.starts_with('@') || validId(query, "UW");
    const auto name   = withoutSigils(query);
    if (name.empty())
        return error(2, "empty-target");
    const auto                         key = casefold(name);
    std::map<std::string, std::string> matches;
    std::vector<std::string>           near; // what the directory offered for this query
    std::set<std::string>              seen;
    std::string                        cursor;
    do {
        json::Writer args;
        args.beginObject()
            .key("workspace")
            .value(workspace)
            .key("action")
            .value(person ? "users search" : "channels list")
            .key("query")
            .value(name)
            .key("cursor")
            .value(cursor)
            .key("limit")
            .value(100)
            .endObject();
        json::Document doc;
        if (auto failure = liveExchange(desktop, workspace, args.take(), until, doc))
            return failure;
        for (const auto row : doc.root()[person ? "users" : "channels"]) {
            const auto id = row["id"].str();
            if (!validId(id, person ? "UW" : "CDG"))
                continue;
            if (near.size() < 10 && !row["name"].str().empty())
                near.push_back((person ? "@" : "#") + std::string(row["name"].str()));
            for (const auto field : {"id", "name", "display_name", "real_name"}) {
                if (!person && field != View("id") && field != View("name"))
                    break;
                if (casefold(withoutSigils(row[field].str())) == key)
                    matches[std::string(id)] = row["dm_channel_id"].str();
            }
        }
        cursor = doc.root()["next_cursor"].str();
        if (!cursor.empty() && !seen.insert(cursor).second)
            return error(16, "repeated-directory-cursor");
    } while (!cursor.empty());
    if (matches.size() != 1) {
        json::Writer w;
        w.beginObject()
            .key("error")
            .value(matches.empty() ? "target-not-found" : "ambiguous-target")
            .key("candidates")
            .beginArray();
        for (const auto &[id, _] : matches)
            w.value(id);
        if (matches.empty())
            for (const auto &name : near)
                w.value(name);
        return Reply(matches.empty() ? 13 : 14, w.endArray().endObject().take());
    }
    auto &[id, dm] = *matches.begin();
    if (person && !userOnly && !validId(dm, "CDG")) {
        json::Writer w;
        w.beginObject().key("error").value("no-open-dm-for-user").key("user").value(id);
        return Reply(13, w.endObject().take());
    }
    if (person && !userOnly) {
        channel = dm;
        peer    = id;
    } else
        channel = id;
    return {};
}

namespace {
struct Page {
    json::Document doc;
    std::string    cursor;
};

class History {
public:
    History(Desktop &desktop, View team, View channel, Deadline until)
        : _desktop(desktop), _team(team), _channel(channel), _until(until) {}

    std::optional<Reply>
    fetch(int64_t root, int64_t limit, int64_t oldest, int64_t latest, int64_t target, Page &page) {
        json::Writer request;
        request.beginObject()
            .key("action")
            .value("read")
            .key("workspace")
            .value(_team)
            .key("channel")
            .value(_channel)
            .key("thread")
            .value(root ? formatTimestamp(root) : std::string())
            .key("cursor")
            .value(page.cursor)
            .key("limit")
            .value(limit);
        if (oldest != unset)
            request.key("oldest").value(formatTimestamp(oldest));
        if (latest)
            request.key("latest").value(formatTimestamp(latest));
        if (target)
            request.key("target_ts").value(formatTimestamp(target));
        if (!page.cursor.empty())
            _seen.insert(page.cursor);
        if (auto failure =
                liveExchange(_desktop, _team, request.endObject().take(), _until, page.doc))
            return failure;
        const auto result = page.doc.root();
        const auto sender = result["self_id"].str();
        if (!validId(sender, "UW") || !result["messages"].isArray())
            return error(16, "invalid-history-page");
        if (!_sender.empty() && _sender != sender)
            return error(16, "workspace-identity-changed");
        _sender = sender;
        for (const auto msg : result["messages"])
            if (!msg.isObject() || !slackTimestamp(msg["ts"].str()))
                return error(16, "invalid-message-timestamp");
        page.cursor = result["next_cursor"].str();
        if (!page.cursor.empty() && _seen.contains(page.cursor))
            return error(16, "repeated-history-cursor");
        if (page.cursor.empty() && result["has_more"].boolean())
            return error(16, "incomplete-history-page");
        return {};
    }

    View sender() const { return _sender; }

    void reset() {
        _sender.clear();
        _seen.clear();
    }
    static constexpr int64_t unset = INT64_MIN;

private:
    Desktop              &_desktop;
    View                  _team, _channel;
    Deadline              _until;
    std::string           _sender;
    std::set<std::string> _seen;
};

void message(json::Writer &out, View channel, json::Value value) {
    out.beginObject();
    for (const auto field : value)
        if (field.key() != "channel_id" && field.key() != "text_missing")
            out.key(field.key()).value(field);
    out.key("channel_id").value(channel).key("text_missing").value(value["text"].str().empty());
    out.endObject();
}

void optionalTimestamp(json::Writer &out, int64_t ts) {
    if (ts)
        out.value(formatTimestamp(ts));
    else
        out.null();
}

std::optional<Reply> readPages(
    History           &history,
    const ReadOptions &options,
    View               channel,
    int64_t            root,
    int64_t            target,
    json::Writer      &out
) {
    Page       page{.cursor = std::string(options.cursor)};
    const auto now = floor<seconds>(system_clock::now());
    if (options.page) {
        int64_t oldest = History::unset, latest = 0;
        if (options.windowDays) {
            latest = now.time_since_epoch().count() * 1000000;
            oldest = std::max<int64_t>(0, latest - options.windowDays * 86400000000LL);
        } else if (options.since)
            oldest = duration_cast<microseconds>(options.since->time_since_epoch()).count();
        if (auto failure =
                history.fetch(root, std::min<int64_t>(options.limit, 100), oldest, latest, 0, page))
            return failure;
        std::vector<json::Value> messages;
        for (const auto row : page.doc.root()["messages"])
            if (options.activity || !isActivity(row["subtype"].str()))
                messages.push_back(row);
        std::ranges::stable_sort(messages, {}, [](json::Value row) {
            return slackTimestamp(row["ts"].str());
        });
        out.key("messages").beginArray();
        for (const auto row : messages)
            message(out, channel, row);
        out.endArray().key("next_cursor").value(page.cursor).key("thread_ts");
        optionalTimestamp(out, root);
        return {};
    }
    const auto anchor = root ? root : target;
    const auto since  = options.since.value_or(
        anchor ? floor<days>(sys_time<microseconds>(microseconds(anchor)))
               : floor<days>(now) - days(1)
    );
    const auto oldest =
        std::max(int64_t(0), duration_cast<microseconds>(since.time_since_epoch()).count());
    if (target && !root) {
        do {
            if (auto failure = history.fetch(0, 1, History::unset, 0, target, page))
                return failure;
            for (const auto row : page.doc.root()["messages"])
                if (slackTimestamp(row["ts"].str()) == target) {
                    root = slackTimestamp(row["thread_ts"].str());
                    if (!root)
                        root = target;
                    break;
                }
        } while (!root && !page.cursor.empty());
        if (!root)
            root = target;
        history.reset();
        page.cursor.clear();
    }
    std::map<int64_t, std::string> selected;
    std::string                    focused;
    bool                           older = false; // messages in the window beyond --limit
    do {
        if (auto failure = history.fetch(
                root, root ? 100 : std::min<int64_t>(options.limit, 100), oldest, 0, 0, page
            ))
            return failure;
        for (const auto row : page.doc.root()["messages"]) {
            const auto ts = slackTimestamp(row["ts"].str());
            if (ts < oldest ||
                (root && root != ts && root != slackTimestamp(row["thread_ts"].str())) ||
                (!options.activity && ts != target && isActivity(row["subtype"].str())))
                continue;
            if (ts == target)
                focused = json::write(row);
            selected[ts] = json::write(row);
            if (selected.size() > uint64_t(options.limit)) {
                selected.erase(selected.begin());
                older = true;
            }
        }
    } while (!page.cursor.empty() && (root || selected.size() < uint64_t(options.limit)));
    older |= !page.cursor.empty();
    if (selected.empty() || (target && focused.empty()))
        return error(13, "no-matching-live-message");
    if (!focused.empty())
        selected.try_emplace(target, std::move(focused));
    out.key("messages").beginArray();
    for (const auto &[_, text] : selected) {
        json::Document row;
        row.parse(text);
        message(out, channel, row.root());
    }
    out.endArray().key("thread_ts");
    optionalTimestamp(out, root);
    out.key("target_ts");
    optionalTimestamp(out, target);
    const year_month_day day(since);
    char                 formatted[16];
    std::snprintf(
        formatted,
        sizeof formatted,
        "%04d-%02u-%02u",
        int(day.year()),
        unsigned(day.month()),
        unsigned(day.day())
    );
    out.key("since_utc").value(formatted);
    if (older)
        out.key("older_messages").value(true);
    return {};
}
bool webUrl(View url) {
    return (url.starts_with("http://") || url.starts_with("https://")) &&
           url.find_first_of(" \t\n\r") == View::npos && url.size() > url.find("://") + 3;
}

std::string comparable(View text) {
    // Expand standard Slack and Markdown links to label plus URL.
    std::string linked;
    for (size_t i = 0; i < text.size();) {
        if (text[i] == '<') {
            const auto end = text.find('>', i + 1);
            if (end != View::npos) {
                const auto token   = text.substr(i + 1, end - i - 1);
                const auto divider = token.find('|');
                const auto url     = token.substr(0, divider);
                if (webUrl(url)) {
                    const auto label = divider == View::npos ? View{} : token.substr(divider + 1);
                    if (!label.empty() && label != url) {
                        linked += label;
                        linked += ' ';
                    }
                    linked += url;
                    i = end + 1;
                    continue;
                }
            }
        } else if (text[i] == '[') {
            const auto close = text.find(']', i + 1);
            if (close != View::npos && close > i + 1 && text.substr(close + 1, 1) == "(") {
                const auto end = text.find(')', close + 2);
                if (end != View::npos && webUrl(text.substr(close + 2, end - close - 2))) {
                    const auto label = text.substr(i + 1, close - i - 1);
                    const auto url   = text.substr(close + 2, end - close - 2);
                    if (label != url) {
                        linked += label;
                        linked += ' ';
                    }
                    linked += url;
                    i = end + 1;
                    continue;
                }
            }
        }
        linked += text[i++];
    }
    const auto  decoded = unescapeHtml(linked);
    std::string out;
    bool        lineStart = true, space = false;
    for (size_t i = 0; i < decoded.size();) {
        if (decoded[i] == ':') {
            const auto first = [](char c) {
                return (c >= 'a' && c <= 'z') || c == '+' || c == '-';
            };
            size_t j = i + 1;
            if (j < decoded.size() && first(decoded[j])) {
                ++j;
                while (j < decoded.size() &&
                       (first(decoded[j]) || (decoded[j] >= '0' && decoded[j] <= '9') ||
                        decoded[j] == '_'))
                    ++j;
                if (j < decoded.size() && decoded[j] == ':') {
                    i         = j + 1;
                    lineStart = false;
                    continue;
                }
            }
        }
        auto cp = utf8::decode(decoded, i);
        if (utf8::isSpace(cp) || (cp >= 0x1C && cp <= 0x1F)) {
            lineStart |= cp == '\n';
            space = !out.empty();
            continue;
        }
        if (lineStart && (cp == 0x2022 || cp == 0x25E6 || cp == 0x25AA) && i < decoded.size()) {
            auto next = i;
            if (utf8::isSpace(utf8::decode(decoded, next)))
                cp = '-';
        }
        lineStart = false;
        if (ignoredForConfirmationCodePoint(cp) ||
            (cp < 128 && View("*_~`\\").find(char(cp)) != View::npos))
            continue;
        if (space)
            out += ' ';
        space = false;
        utf8::append(out, cp);
    }
    return out;
}

Reply confirm(
    History &history, View team, json::Value room, const ReadOptions &options, View body
) {
    const auto wanted = comparable(body);
    if (wanted.empty())
        return error(2, "empty-comparison");
    Page              page;
    std::set<int64_t> matches;
    const auto        cutoff = options.after * 1000000;
    const auto        finish = [&](int code, const char *reason) {
        json::Writer out;
        out.beginObject()
            .key("workspace")
            .value(team)
            .key("conversation")
            .value(room)
            .key("thread_ts");
        optionalTimestamp(out, options.thread);
        out.key("after").value(options.after);
        if (code)
            out.key("error").value(reason);
        else
            out.key("confirmed")
                .value("exactly once")
                .key("comparison")
                .value("signed-in author, thread and normalized Slack text")
                .key("source")
                .value("live")
                .key("untrusted_slack_content")
                .value(true);
        if (!code || code == 22 || matches.empty())
            if (reason != View("confirmation-incomplete"))
                out.key("live_matches").value(int64_t(matches.size()));
        if (!code || code == 22 || reason == View("confirmation-incomplete")) {
            out.key("matches_ts").beginArray();
            for (const auto ts : matches)
                out.value(formatTimestamp(ts));
            out.endArray();
        }
        return Reply(code, out.endObject().take());
    };
    do {
        if (auto failure = history.fetch(options.thread, 100, cutoff, 0, 0, page)) {
            if (failure->code == 15 || failure->code == 16 || failure->code == 95)
                return finish(21, "confirmation-incomplete");
            return std::move(*failure);
        }
        for (const auto row : page.doc.root()["messages"]) {
            const auto ts     = slackTimestamp(row["ts"].str());
            const auto thread = slackTimestamp(row["thread_ts"].str());
            if (row["user_id"].str() != history.sender() || ts < cutoff ||
                (!options.thread && thread && thread != ts) ||
                (options.thread && (thread != options.thread || ts == options.thread)))
                continue;
            if (comparable(row["text"].str()) == wanted) {
                matches.insert(ts);
                if (matches.size() > 1)
                    return finish(22, "duplicate");
            }
        }
    } while (!page.cursor.empty());
    return matches.empty() ? finish(21, "not-confirmed") : finish(0, "");
}
} // namespace

std::optional<Command> historyCommand(const Args &args) {
    auto options = parse(args);
    if (!options)
        return {};
    return Command{
        .kind      = Command::Catalog,
        .timeout   = options->timeout,
        .arguments = args,
        .mutation  = options->confirm || options->open
    };
}
std::optional<Reply> runHistory(Desktop &desktop, const Command &command, Deadline until) {
    auto options = parse(command.arguments);
    if (!options)
        return {};
    const bool linked = options->open || options->query.find("://") != View::npos;
    const auto link   = linked ? parsePermalink(options->query) : std::optional<MessageLink>{};
    if (options->page && linked)
        return error(2, "use-live-channel-or-thread-for-paging");
    if (options->windowDays && (options->since || !options->cursor.empty()))
        return error(2, "use-one-time-window-or-resume-cursor");
    if (linked && !link)
        return error(2, "invalid-slack-permalink");
    if (options->open && !options->navigate)
        return error(2, "opening-requires-change-operator-view");
    auto       root   = options->thread;
    const auto target = link ? link->target : 0;
    if (link && link->root) {
        if (root && root != link->root)
            return error(2, "conflicting-thread-timestamps");
        root = link->root;
    }
    std::string team, channel, peer;
    if (auto failure =
            selectLiveWorkspace(desktop, options->workspace, until, team, link ? &*link : nullptr))
        return failure->code == 95 ? std::nullopt : std::move(failure);
    if (options->open) {
        const auto exe = desktopExecutable();
        if (exe.empty())
            return error(11, "msga-executable-not-found");
        base::Process app;
        if (!app.start(exe, {std::string(options->query)}))
            return error(16, "unreadable-local-data");
        json::Writer w;
        w.beginObject()
            .key("open_requested")
            .value(true)
            .key("workspace")
            .value(team)
            .key("channel")
            .value(link->channel)
            .key("target_ts")
            .value(formatTimestamp(target));
        return Reply(0, w.endObject().take());
    }
    const auto query = link ? View(link->channel) : options->query;
    // A #channel or @person the desktop already lists by this name needs no directory request.
    channel = cachedChannelId(team, query);
    const bool exact = !channel.empty() || validId(query, "CDG");
    if (channel.empty())
        if (auto failure = resolveLiveTarget(desktop, team, query, until, channel, peer))
            return failure->code == 95 ? std::nullopt : std::move(failure);
    if (exact && target && !root)
        root = cachedThread(team, channel, target);
    json::Document conversation;
    if (!exact || !conversation.parse(cachedConversation(team, channel))) {
        json::Writer row;
        conversation.parse(row.beginObject().key("id").value(channel).endObject().take());
    }
    History history(desktop, team, channel, until);
    if (options->confirm) {
        std::string body;
        if (auto failure = readBody(options->file, command.input, body))
            return failure;
        return confirm(history, team, conversation.root(), *options, body);
    }
    json::Writer out;
    out.beginObject()
        .key("workspace")
        .value(team)
        .key("source")
        .value("live")
        .key("untrusted_slack_content")
        .value(true)
        .key("conversation")
        .value(conversation.root());
    if (auto failure = readPages(history, *options, channel, root, target, out))
        return failure->code == 95 ? std::nullopt : std::move(failure);
    return Reply(0, out.endObject().take());
}

// `search --since 30d` or `--since 2026-09-05` is Slack's `after:` the day before, so the
// first day is included as it is for `read --since`. Other words are left as they are.
void searchSince(Args &args) {
    if (args.empty() || args[0] != "search")
        return;
    for (size_t i = 1; i < args.size() && args[i] != "--"; ++i) {
        const View word  = args[i];
        const bool split = word == "--since";
        if (!split && !word.starts_with("--since="))
            continue;
        if (split && i + 1 == args.size())
            return;
        const View value = split ? View(args[i + 1]) : word.substr(8);
        auto       first = date(value);
        if (const auto span = spanDays(value); !first && span)
            first = floor<days>(system_clock::now()) - days(span);
        if (!first)
            return;
        const year_month_day before{*first - days(1)};
        char                 text[16];
        std::snprintf(
            text, sizeof text, "%04d-%02u-%02u", int(before.year()), unsigned(before.month()),
            unsigned(before.day())
        );
        if (split)
            args.erase(args.begin() + long(i) + 1);
        args[i] = std::string("--after=") + text;
        return;
    }
}
} // namespace cli
