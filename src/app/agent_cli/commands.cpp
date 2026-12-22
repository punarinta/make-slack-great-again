#include "app/agent_cli/commands.h"
#include "app/agent_cli/catalog.h"
#include "app/slack/slack_json.h"
#include "app/slack/web_api.h"
#include "base/str.h"
#include "base/time.h"
#include "base/utf8.h"
#include "prim/fn.h"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <set>
#include <vector>

namespace agent_cli {
namespace detail {

bool addPair(DmChannels &map, std::string_view key, std::string_view value) {
    return map.emplace(key, value).second;
}
bool addId(Ids &ids, std::string_view id) {
    return addPair(ids, id, {});
}
const std::string *findId(const DmChannels &map, std::string_view key) {
    const auto found = map.find(key);
    return found == map.end() ? nullptr : &found->second;
}

std::string_view text(json::Value object, const char *key) {
    return object[std::string_view(key)].str();
}
std::string_view textOr(json::Value object, const char *key, const char *fallback) {
    return object[std::string_view(key)].str(fallback);
}
bool flag(json::Value object, const char *key) {
    return object[std::string_view(key)].boolean();
}
int64_t integer(json::Value object, const char *key, int64_t fallback) {
    return object[std::string_view(key)].integer(fallback);
}

void put(json::Writer &out, const char *key, std::string_view value) {
    out.key(key).value(value);
}
void putInt(json::Writer &out, const char *key, int64_t value) {
    out.key(key).value(value);
}
void putBool(json::Writer &out, const char *key, bool value) {
    out.key(key).value(value);
}

void copyFields(json::Writer &out, json::Value source, const char *keys) {
    str::Splitter fields(keys, ' ');
    for (std::string_view key; fields.next(&key);) {
        const auto value = source[key];
        if (value.exists())
            out.key(key).value(value);
    }
}

void addForm(std::string &form, const char *key, std::string_view value) {
    slack::addParam(form, key, value);
}
void addNumber(std::string &form, const char *key, int64_t value) {
    slack::addParam(form, key, str::number(value));
}

bool validId(std::string_view text, const char *prefixes) {
    if (text.size() < 2 || text.size() > 32 || !text.front() ||
        !std::strchr(prefixes, text.front()))
        return false;
    for (const char c : text)
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
            return false;
    return true;
}

bool decimalTs(std::string_view text, size_t secondsDigits) {
    const auto dot = text.find('.');
    if (dot < 1 || dot > secondsDigits || text.size() != dot + 7)
        return false;
    for (size_t i = 0; i < text.size(); ++i)
        if (i != dot && (text[i] < '0' || text[i] > '9'))
            return false;
    return true;
}

bool hasWord(const char *words, std::string_view word) {
    str::Splitter fields(words, ' ');
    for (std::string_view candidate; fields.next(&candidate);)
        if (!candidate.empty() && candidate == word)
            return true;
    return false;
}

bool slackHost(std::string_view host) {
    return host == "slack.com" || host.ends_with(".slack.com");
}

const char *statusName(int code, bool dryRun) {
    return code == 0    ? (dryRun ? "dry_run" : "done")
           : code == 31 ? "unknown"
           : code == 32 ? "done_unverified"
                        : "not_done";
}

void reply(const prim::Fn<void(Result)> &done, int code, const char *reason) {
    done(error(code, reason));
}

std::string messageBody(json::Value msg) {
    auto       text  = json::owned(msg["text"]);
    // Compared without spacing and markup, so that a block repeating the text adds nothing.
    const auto plain = [](std::string_view value) {
        std::string out;
        for (const char c : value)
            if (!std::isspace(static_cast<unsigned char>(c)) && c != '*' && c != '_' && c != '`')
                out += c;
        return out;
    };
    const auto add = [&](std::string_view part) {
        const auto key = plain(part);
        if (key.empty() || plain(text).find(key) != std::string::npos)
            return;
        if (!text.empty())
            text += '\n';
        text += part;
    };
    // Blocks often open with the text itself: each line is judged alone.
    const auto addLines = [&](const std::string &lines) {
        str::Splitter parts(lines, '\n');
        for (std::string_view line; parts.next(&line);)
            add(line);
    };
    // A rich_text block is the text itself as the author typed it.
    bool typed = false;
    for (const auto block : msg["blocks"])
        typed = typed || block["type"].str() == "rich_text";
    if (!typed || text.empty())
        addLines(slack::mapjson::blocksToMrkdwn(msg["blocks"]));
    for (const auto attachment : msg["attachments"]) {
        // A preview of a link in the text says nothing the author wrote.
        if (!text.empty() &&
            (attachment["from_url"].isString() || attachment["original_url"].isString() ||
             attachment["is_app_unfurl"].boolean()))
            continue;
        const auto before = text.size();
        addLines(slack::mapjson::blocksToMrkdwn(attachment["blocks"]));
        add(attachment["pretext"].str());
        add(attachment["title"].str());
        add(attachment["text"].str());
        for (const auto field : attachment["fields"])
            if (!field["value"].str().empty())
                add(std::string(field["title"].str()) + ": " + std::string(field["value"].str()));
        if (text.size() == before)
            add(attachment["fallback"].str());
    }
    return text;
}
} // namespace detail
namespace {

enum ExitCode { Ok = 0, Usage = 2, NotSignedIn = 12, NotFound = 13, Timeout = 15, Failed = 16 };

using detail::validId;

// Slack message IDs use six fractional digits. History bounds also accept
// the beginning of the Unix epoch (for --since / --after).
bool timestamp(std::string_view text) {
    return detail::decimalTs(text, 12);
}

struct Options {
    std::string_view verb, workspace, channel, thread;
};

class Api {
public:
    explicit Api(const Call &call) : _call(call) { budget(60000); }
    void        budget(int ms) { _until = base::monotonicMs() + ms; }
    std::string call(
        std::string_view method, std::string form, json::Document &answer, int timeoutMs = 15000
    ) const {
        const auto left = _until - base::monotonicMs();
        return left <= 0 ? "timeout"
                         : _call(
                               method,
                               std::move(form),
                               answer,
                               int(std::min<int64_t>(left, std::clamp(timeoutMs, 1, 15000)))
                           );
    }

private:
    const Call &_call;
    int64_t     _until = 0;
};

using detail::slackHost;
using slack::addParam;

Result finish(json::Writer &out, int code, std::string_view reason = {}) {
    out.key("status").value(code == Ok ? "done" : "not_done");
    if (!reason.empty())
        out.key("reason").value(reason);
    return {code, out.endObject().take()};
}

int readError(const std::string &error) {
    if (slack::isAuthError(error))
        return NotSignedIn;
    if (error == "channel_not_found" || error == "thread_not_found" || error == "message_not_found")
        return NotFound;
    return (error == "timeout" || error.starts_with("timeout:")) ? Timeout : Failed;
}

// One bounded page. The caller follows Slack's cursor and can set inclusive
// bounds or request exactly one timestamp, including a reply within a thread.
Result readPage(
    Api &api, const Options &opts, json::Value request, json::Writer &out, std::string_view host
) {
    const auto oldest = request["oldest"].str(), latest = request["latest"].str();
    const auto target = request["target_ts"].str(), cursor = request["cursor"].str();
    const auto count = request["limit"].integer(100);
    if ((!oldest.empty() && !timestamp(oldest)) || (!latest.empty() && !timestamp(latest)) ||
        (!target.empty() && !timestamp(target)) || count < 1 || count > 100 || cursor.size() > 2048)
        return finish(out, Usage, "invalid_read_arguments");
    const auto lower = model::parseTs(oldest), upper = model::parseTs(latest);
    if ((lower && upper && lower > upper) ||
        (!target.empty() &&
         ((lower && model::parseTs(target) < lower) || (upper && model::parseTs(target) > upper))))
        return finish(out, Usage, "invalid_read_bounds");
    std::string form = "inclusive=true";
    addParam(form, "channel", opts.channel);
    addParam(form, "limit", std::to_string(count));
    if (!cursor.empty())
        addParam(form, "cursor", cursor);
    if (!oldest.empty() || !target.empty())
        addParam(form, "oldest", target.empty() ? oldest : target);
    if (!latest.empty() || !target.empty())
        addParam(form, "latest", target.empty() ? latest : target);
    if (!opts.thread.empty())
        addParam(form, "ts", opts.thread);
    json::Document reply;
    const auto     err = api.call(
        opts.thread.empty() ? "conversations.history" : "conversations.replies",
        std::move(form),
        reply
    );
    if (!err.empty())
        return finish(out, readError(err), "history_unavailable");
    const auto messages = reply.root()["messages"];
    if (!messages.isArray())
        return finish(out, Failed, "invalid_history_response");
    out.key("channel").value(opts.channel).key("messages").beginArray();
    for (auto msg : messages) {
        const auto ts = msg["ts"].str(), thread = msg["thread_ts"].str();
        if (!timestamp(ts) || (lower && model::parseTs(ts) < lower) ||
            (upper && model::parseTs(ts) > upper) || (!target.empty() && ts != target) ||
            (!opts.thread.empty() && ts != opts.thread && thread != opts.thread) ||
            (msg["channel"].isString() && msg["channel"].str() != opts.channel))
            continue;
        const auto text = detail::messageBody(msg);
        out.beginObject()
            .key("channel_id")
            .value(opts.channel)
            .key("ts")
            .value(ts)
            .key("thread_ts")
            .value(thread)
            .key("user_id")
            .value(msg["user"].str())
            .key("bot_id")
            .value(msg["bot_id"].str())
            .key("reply_count")
            .value(msg["reply_count"].integer())
            .key("edited")
            .value(msg["edited"].isObject())
            .key("text_missing")
            .value(text.empty())
            .key("text")
            .value(text);
        writeMessageDetails(out, msg, opts.channel, host);
        out.endObject();
    }
    const auto next = reply.root()["response_metadata"]["next_cursor"].str();
    out.endArray()
        .key("next_cursor")
        .value(next)
        .key("has_more")
        .value(!next.empty() || reply.root()["has_more"].boolean());
    return finish(out, Ok);
}

bool validFields(json::Value request, const Options &opts) {
    std::set<std::string_view> seen;
    for (const auto f : request) {
        const auto k = f.key();
        if (!seen.insert(k).second)
            return false;
        if (k == "workspace" || k == "action" ||
            (opts.verb == "read" && (k == "channel" || k == "thread" || k == "target_ts" ||
                                     k == "oldest" || k == "latest" || k == "cursor"))) {
            if (!f.isString())
                return false;
        } else if (k != "limit" || opts.verb != "read" || !f.isInt()) {
            return false;
        }
    }
    return true;
}

} // namespace

Result error(int code, std::string_view reason) {
    json::Writer out;
    out.beginObject();
    return finish(out, code, reason);
}

Result execute(
    json::Value          request,
    std::string_view     workspace,
    const Call          &call,
    const CatalogAccess *catalogAccess
) {
    const auto action = request["action"].str();
    Options    opts{
        action, request["workspace"].str(), request["channel"].str(), request["thread"].str()
    };

    json::Writer out;
    out.beginObject().key("action").value(action);
    const bool catalog = isCatalogAction(action);
    if (!validId(opts.workspace, "TE"))
        return finish(out, Usage, "invalid_arguments");
    if (!catalog && ((action != "read" && action != "status") || !validFields(request, opts) ||
                     (!opts.thread.empty() && !timestamp(opts.thread)) ||
                     (action == "read" && !validId(opts.channel, "CDG"))))
        return finish(out, Usage, "invalid_arguments");
    if (opts.workspace != workspace)
        return finish(out, NotSignedIn, "workspace_sign_in_mismatch");

    Api            api(call);
    json::Document auth;
    const auto     err = api.call("auth.test", {}, auth);
    if (!err.empty())
        return finish(out, readError(err), "sign_in_check_failed");
    const auto sender = auth.root()["user_id"].str();
    if (auth.root()["team_id"].str() != workspace || !validId(sender, "UW"))
        return finish(out, NotSignedIn, "workspace_sign_in_mismatch");
    net::Url   url;
    const auto host = url.parse(auth.root()["url"].str()) && url.scheme == "https" &&
                              url.port == 443 && slackHost(url.host)
                          ? url.host
                          : std::string();
    if (catalog) {
        const Call scoped =
            [&](std::string_view method, std::string form, json::Document &doc, int timeoutMs) {
                return api.call(method, std::move(form), doc, timeoutMs);
            };
        const CatalogAccess empty{};
        return executeCatalog(
            request,
            scoped,
            sender,
            catalogAccess ? *catalogAccess : empty,
            host,
            validId(auth.root()["enterprise_id"].str(), "E")
        );
    }
    out.key("workspace")
        .value(workspace)
        .key("team_name")
        .value(auth.root()["team"].str())
        .key("workspace_host")
        .value(host)
        .key("self_id")
        .value(sender)
        .key("sender")
        .value(sender);
    if (action == "status")
        return finish(out, Ok);
    return readPage(api, opts, request, out, host);
}

} // namespace agent_cli
