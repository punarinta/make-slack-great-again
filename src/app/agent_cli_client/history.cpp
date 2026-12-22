#include "app/agent_cli_client/history.h"

#include "app/agent_cli_client/cache.h"
#include "app/agent_cli_client/catalog.h"
#include "app/agent_cli_client/input.h"
#include "app/agent_cli_client/environment.h"
#include "base/time.h"

#include <algorithm>
#include <map>
#include <set>

namespace cli {
namespace {

using View = std::string_view;

constexpr int64_t kDay = 86400000000; // microseconds

struct ReadOptions {
    View                   workspace, query, cursor;
    int64_t                thread = 0, limit = 20, windowDays = 0;
    int                    timeout = 120;
    bool                   page = false, activity = false, open = false, navigate = false;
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
    if (args.empty() || (args[0] != "read" && args[0] != "open"))
        return {};
    ReadOptions options{.open = args[0] == "open"};
    bool        live = false, positional = false, done = false;
    for (size_t i = 1; i < args.size(); ++i) {
        const View word = args[i];
        if (!done && word == "--") {
            done = true;
            continue;
        }
        if (done || !word.starts_with('-')) {
            if (positional)
                return {};
            options.query = word;
            positional    = true;
            continue;
        }
        if (word == "--live")
            live = true;
        else if (word == "--change-operator-view" && options.open)
            options.navigate = true;
        else if (word == "--page" && !options.open)
            options.page = true;
        else if (word == "--include-activity" && !options.open)
            options.activity = true;
        else if (word != "--allow-stale") {
            const auto eq  = word.find('=');
            const auto key = word.substr(0, eq);
            View       value;
            if (!optionValue(args, i, eq, value))
                return {};
            if (key == "--workspace")
                options.workspace = value;
            else if (key == "--cursor" && !options.open)
                options.cursor = value;
            else if (key == "--thread" && !options.open)
                options.thread = slackTimestamp(value);
            else if (key == "--since" && !options.open) {
                options.since = sinceDay(value);
                if (!options.since)
                    return {};
            } else if (key == "--timeout") {
                int64_t count = 0;
                if (!parseInteger(value, count) || count <= 0)
                    return {};
                options.timeout = int(std::min<int64_t>(count, 3600));
            } else if (key == "--limit" && !options.open) {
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
    if (!live || !positional)
        return {};
    return options;
}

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
    // An ID, or a name the desktop lists in its cached roster.
    const auto room = cachedRoom(team, link ? View(link->channel) : options->query);
    if (room.id.empty())
        return error(13, "target-not-found");
    if (target && !root)
        root = cachedThread(team, room.id, target);
    json::Document conversation;
    conversation.parse(room.json);
    History      history(team, room.id, until);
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
} // namespace cli
