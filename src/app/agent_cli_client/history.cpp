#include "app/agent_cli_client/history.h"

#include "app/agent_cli_client/cache.h"
#include "app/agent_cli_client/catalog.h"
#include "app/agent_cli_client/unicode.h"
#include "app/agent_cli_client/input.h"
#include "app/agent_cli_client/environment.h"
#include "app/mrkdwn/mrkdwn.h"
#include "base/time.h"
#include "base/utf8.h"
#include "text/unicode.h"

#include <algorithm>
#include <map>
#include <set>

namespace cli {
namespace {

using View = std::string_view;

constexpr int64_t kDay = 86400000000; // microseconds

struct ReadOptions {
    View                   workspace, query, cursor, file;
    int64_t                thread = 0, limit = 20, windowDays = 0, after = 0;
    int                    timeout = 120;
    bool                   page = false, activity = false, navigate = false;
    bool                   open = false, confirm = false;
    std::optional<int64_t> since;
};

int64_t today() {
    return base::nowSecs() / 86400;
}

std::optional<int64_t> date(View text) {
    int        y = 0, m = 0, d = 0;
    const bool parsed = text.size() == 10 && parseInteger(text.substr(0, 4), y) &&
                        parseInteger(text.substr(5, 2), m) && parseInteger(text.substr(8, 2), d);
    const auto day    = parsed && m > 0 ? base::daysFromCivil(y, m, d) : 0;
    return parsed && m > 0 && formatDay(day) == text ? std::optional(day) : std::nullopt;
}

// A span such as 90d, 2w, 3m (30 days each) or 1y (365 days), in days. Zero when it is not one.
int64_t spanDays(View text) {
    int64_t count = 0;
    if (text.size() < 2 || text.size() > 7 || text[0] == '0' ||
        !parseInteger(text.substr(0, text.size() - 1), count) || count < 1)
        return 0;
    const char unit = text.back();
    return count * (unit == 'd' ? 1 : unit == 'w' ? 7 : unit == 'm' ? 30 : unit == 'y' ? 365 : 0);
}

std::optional<int64_t> sinceDay(View text) {
    const auto span = spanDays(text);
    return span ? std::optional(today() - span) : date(text);
}

std::optional<ReadOptions> parse(const Args &args) {
    if (args.empty() || !oneOf(args[0], "read open confirm"))
        return {};
    ReadOptions options{.open = args[0] == "open", .confirm = args[0] == "confirm"};
    const bool  reads = args[0] == "read";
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
        if (word == "--live")
            live = true;
        else if (word == "--change-operator-view" && options.open)
            options.navigate = true;
        else if (word == "--page" && reads)
            options.page = true;
        else if (word == "--include-activity" && reads)
            options.activity = true;
        else if (word != "--allow-stale") {
            const auto eq  = word.find('=');
            const auto key = word.substr(0, eq);
            View       value;
            if (!optionValue(args, i, eq, value))
                return {};
            if (key == "--workspace")
                options.workspace = value;
            else if (key == "--cursor" && reads)
                options.cursor = value;
            else if (key == "--file" && options.confirm)
                options.file = value;
            else if (key == "--to" && options.confirm) {
                options.query = value;
                positional    = true;
            } else if (key == "--after" && options.confirm) {
                if (!parseInteger(value, options.after) || options.after <= 0 ||
                    options.after > INT64_MAX / 1000000)
                    return {};
            } else if (key == "--thread" && !options.open)
                options.thread = slackTimestamp(value);
            else if (key == "--since" && reads) {
                options.since = sinceDay(value);
                if (!options.since)
                    return {};
            } else if (key == "--timeout") {
                int64_t count = 0;
                if (!parseInteger(value, count) || count <= 0)
                    return {};
                options.timeout = int(std::min<int64_t>(count, 3600));
            } else if (key == "--limit" && reads) {
                int64_t count = 0;
                if (parseInteger(value, count) && count > 0) {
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
        if (auto failure = liveExchange(workspace, args.take(), until, doc))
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
    History(View team, View channel, Deadline until)
        : _team(team), _channel(channel), _until(until) {}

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
        if (auto failure = liveExchange(_team, request.endObject().take(), _until, page.doc))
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

std::optional<Reply> readPages(
    History           &history,
    const ReadOptions &options,
    View               channel,
    int64_t            root,
    int64_t            target,
    json::Writer      &out
) {
    Page page{.cursor = std::string(options.cursor)};
    if (options.page) {
        int64_t oldest = History::unset, latest = 0;
        if (options.windowDays) {
            latest = base::nowSecs() * 1000000;
            oldest = std::max<int64_t>(0, latest - options.windowDays * kDay);
        } else if (options.since)
            oldest = *options.since * kDay;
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
    const auto since  = options.since.value_or(anchor ? anchor / kDay : today() - 1);
    const auto oldest = std::max<int64_t>(0, since * kDay);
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
    out.key("since_utc").value(formatDay(since));
    if (older)
        out.key("older_messages").value(true);
    return {};
}
bool webUrl(View url) {
    return (url.starts_with("http://") || url.starts_with("https://")) &&
           url.find_first_of(" \t\n\r") == View::npos && url.size() > url.find("://") + 3;
}

// The end of the link at the start of `text`, <URL|label> or [label](URL), or 0.
size_t link(View text, View &url, View &label) {
    size_t end = 0;
    if (text[0] == '<') {
        end = text.find('>');
        if (end == View::npos)
            return 0;
        const auto token   = text.substr(1, end - 1);
        const auto divider = token.find('|');
        url                = token.substr(0, divider);
        label              = divider == View::npos ? View() : token.substr(divider + 1);
    } else {
        const auto close = text[0] == '[' ? text.find(']') : View::npos;
        if (close == View::npos || close == 1 || text.substr(close + 1, 1) != "(")
            return 0;
        end = text.find(')', close);
        if (end == View::npos)
            return 0;
        label = text.substr(1, close - 1);
        url   = text.substr(close + 2, end - close - 2);
    }
    return webUrl(url) ? end + 1 : 0;
}

// The end of the :shortcode: at the start of `text`, or 0.
size_t shortcode(View text) {
    const auto end = text.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789+-_", 1);
    return text[0] == ':' && end != View::npos && end > 1 && text[end] == ':' &&
                   !oneOf(text.substr(1, 1), "0 1 2 3 4 5 6 7 8 9 _")
               ? end + 1
               : 0;
}

// What a message says apart from how it is written: links as label and URL, no emoji,
// emphasis or invisible characters, one kind of bullet, single spaces.
std::string comparable(View text) {
    std::string linked;
    for (size_t i = 0; i < text.size();) {
        View url, label;
        if (const auto length = link(text.substr(i), url, label)) {
            if (!label.empty() && label != url)
                linked.append(label) += ' ';
            linked += url;
            i += length;
        } else
            linked += text[i++];
    }
    const auto  decoded = mrkdwn::decodeEntities(linked);
    std::string out;
    bool        lineStart = true, space = false;
    for (size_t i = 0; i < decoded.size();) {
        if (const auto length = shortcode(View(decoded).substr(i))) {
            i += length;
            lineStart = false;
            continue;
        }
        auto cp = utf8::decode(decoded, i);
        if (utf8::isSpace(cp)) {
            lineStart |= cp == '\n';
            space = !out.empty();
            continue;
        }
        if (lineStart && (cp == 0x2022 || cp == 0x25E6 || cp == 0x25AA) && i < decoded.size()) {
            auto next = i;
            if (utf8::isSpace(utf8::decode(decoded, next)))
                cp = '-';
        }
        lineStart       = false;
        // Cf, Sk and So (HarfBuzz's numbering): format characters, modifiers and emoji.
        const auto kind = text::uni::category(cp);
        if (kind == 1 || kind == 24 || kind == 26 || cp == 0xFE0F ||
            (cp < 128 && View("*_~`\\").find(char(cp)) != View::npos))
            continue;
        if (space)
            out += ' ';
        space = false;
        utf8::append(out, cp);
    }
    return out;
}

// Codes: 0 posted exactly once, 21 not found (or not everything could be read), 22 twice.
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
        out.beginObject().key("workspace").value(team).key("conversation").value(room);
        out.key("thread_ts");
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
        if (reason != View("confirmation-incomplete"))
            out.key("live_matches").value(int64_t(matches.size()));
        out.key("matches_ts").beginArray();
        for (const auto ts : matches)
            out.value(formatTimestamp(ts));
        return Reply(code, out.endArray().endObject().take());
    };
    do {
        if (auto failure = history.fetch(options.thread, 100, cutoff, 0, 0, page)) {
            if (failure->code == 15 || failure->code == 16)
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
    return Command{.kind = Command::Read, .timeout = options->timeout, .arguments = args};
}
Reply runHistory(const Command &command, Deadline until) {
    const auto options = parse(command.arguments);
    const bool linked  = options->open || options->query.find("://") != View::npos;
    const auto link    = linked ? parsePermalink(options->query) : std::optional<MessageLink>{};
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
    std::string team;
    if (auto failure =
            selectLiveWorkspace(options->workspace, until, team, link ? &*link : nullptr))
        return std::move(*failure);
    if (options->open) {
        const auto exe = desktopExecutable();
        if (exe.empty())
            return error(11, "msga-executable-not-found");
        return link->open(exe, options->query, team);
    }
    // An ID, or a name the desktop lists in its cached roster, needs no directory request.
    const auto query = link ? View(link->channel) : options->query;
    auto       room  = cachedRoom(team, query);
    if (room.id.empty()) {
        std::string peer;
        if (auto failure = resolveLiveTarget(team, query, until, room.id, peer))
            return std::move(*failure);
        room.json = R"({"id":")" + room.id + "\"}";
    }
    if (target && !root)
        root = cachedThread(team, room.id, target);
    json::Document conversation;
    conversation.parse(room.json);
    History history(team, room.id, until);
    if (options->confirm) {
        Message message;
        if (auto failure = message.read(options->file, {}, command.input))
            return std::move(*failure);
        return confirm(history, team, conversation.root(), *options, message.body);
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
    if (auto failure = readPages(history, *options, room.id, root, target, out))
        return std::move(*failure);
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
        const auto first = sinceDay(value);
        if (!first)
            return;
        if (split)
            args.erase(args.begin() + long(i) + 1);
        args[i] = "--after=" + formatDay(*first - 1);
        return;
    }
}
} // namespace cli
