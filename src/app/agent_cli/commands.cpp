#include "app/agent_cli/commands.h"
#include "app/agent_cli/catalog.h"
#include "app/mrkdwn/markdown.h"
#include "app/slack/slack_json.h"
#include "app/slack/web_api.h"
#include "base/crypto.h"
#include "base/str.h"
#include "base/time.h"
#include "base/utf8.h"
#include "prim/fn.h"

#include <cctype>
#include <algorithm>
#include <charconv>
#include <cstring>
#include <deque>
#include <optional>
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
    if (text.size() < 2 || text.size() > 32 || !text.front() || !std::strchr(prefixes, text.front()))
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
        if (!text.empty() && (attachment["from_url"].isString() ||
                              attachment["original_url"].isString() ||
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

enum ExitCode {
    Ok          = 0,
    Usage       = 2,
    NotSignedIn = 12,
    NotFound    = 13,
    Timeout     = 15,
    Failed      = 16,
    NotDone     = 30,
    Unknown,
    Unverified,
    Exists,
    Changed
};

using detail::validId;

bool draftId(std::string_view text) {
    return text.starts_with("Dr") && text.size() >= 3 && text.size() <= 64 &&
           std::ranges::all_of(text.substr(2), [](char c) {
               return ('A' <= c && c <= 'Z') || ('0' <= c && c <= '9');
           });
}

// Slack message IDs use six fractional digits. History bounds also accept
// the beginning of the Unix epoch (for --since / --after).
bool timestamp(std::string_view text) {
    return detail::decimalTs(text, 12);
}

struct Options {
    std::string_view verb, workspace, channel, peer, thread, draft, version, ts;
    explicit Options(const DmChannels &directory) : dmChannels(directory) {}
    const DmChannels &dmChannels;
    std::string_view  sender;
    bool              apply = false, allowBroadcast = false;
    bool              groupDm = false; // resolved by conversations.info
    bool              textChange() const {
        return verb == "send" || verb == "edit" || verb == "create" || verb == "update";
    }
    bool message() const { return verb == "send" || verb == "edit"; }
    bool versioned() const { return verb == "update" || verb == "delete"; }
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

bool asciiLetter(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool looksLikeTag(std::string_view text) {
    for (auto i = text.find('<'); i != text.npos; i = text.find('<', i + 1)) {
        auto rest = text.substr(i + 1);
        if (rest.size() >= 2 && (rest[0] == '!' || rest[0] == '#') && asciiLetter(rest[1]))
            return true;
        const auto first = rest.find_first_not_of(" \t\r\n\v\f");
        if (first != rest.npos && rest[first] == '@')
            return true;
    }
    return false;
}

void findBroadcasts(std::string_view text, std::set<std::string> &broadcasts) {
    const auto word = [](char c) { return asciiLetter(c) || (c >= '0' && c <= '9') || c == '_'; };
    for (auto i = text.find('@'); i != text.npos; i = text.find('@', i + 1)) {
        if (i && (word(text[i - 1]) || text[i - 1] == '@'))
            continue;
        const auto rest = text.substr(i + 1);
        for (std::string_view name : {"here", "channel", "everyone"})
            if (str::iequals(rest.substr(0, name.size()), name) &&
                (rest.size() == name.size() ||
                 (rest.size() > name.size() && !word(rest[name.size()]))))
                broadcasts.emplace(name);
    }
}

struct Literal {
    std::string           text, fallback, blocks;
    int                   trailingNewlines = 0;
    bool                  structured       = false;
    std::set<std::string> people, groups, broadcasts;
};

bool charEndsUrl(char c) {
    return c == ' ' || c == '\n' || c == '\r' || c == '\t' || c == '<' || c == '>' || c == '|' ||
           c == '"' || c == 96;
}

void writePlain(json::Writer &elements, std::string_view text) {
    while (!text.empty()) {
        const size_t url = std::min(text.find("https://"), text.find("http://"));
        if (url == text.npos)
            break;
        size_t end = url;
        while (end < text.size() && !charEndsUrl(text[end]))
            ++end;
        const size_t host    = url + (text.substr(url).starts_with("https://") ? 8 : 7);
        const size_t fullEnd = end;
        while (end > host) {
            const char tail = text[end - 1];
            if (std::string_view(".,!?:;").find(tail) == std::string_view::npos) {
                const auto pair = text.substr(url, end - url);
                char       open = tail == ')' ? '(' : tail == ']' ? '[' : tail == '}' ? '{' : 0;
                if (!open || std::count(pair.begin(), pair.end(), open) >=
                                 std::count(pair.begin(), pair.end(), tail))
                    break;
            }
            --end;
        }
        if (end == host) {
            elements.beginObject()
                .key("type")
                .value("text")
                .key("text")
                .value(text.substr(0, fullEnd))
                .endObject();
            text.remove_prefix(fullEnd);
            continue;
        }
        if (url)
            elements.beginObject()
                .key("type")
                .value("text")
                .key("text")
                .value(text.substr(0, url))
                .endObject();
        elements.beginObject()
            .key("type")
            .value("link")
            .key("url")
            .value(text.substr(url, end - url))
            .endObject();
        text.remove_prefix(end);
    }
    if (!text.empty())
        elements.beginObject().key("type").value("text").key("text").value(text).endObject();
}

std::string prepareText(std::string_view body, Literal &out) {
    if (body.size() > 4 * 12000 + 1024)
        return "text_too_long";
    out.text = body;
    while (!out.text.empty() && out.text.back() == '\n') {
        out.text.pop_back();
        ++out.trailingNewlines;
    }
    if (!utf8::isValid(out.text))
        return "text_not_utf8";
    if (utf8::countCodePoints(out.text) > 12000)
        return "text_too_long";
    bool visible = false;
    for (size_t i = 0; i < out.text.size();) {
        const auto cp = utf8::decode(out.text, i);
        if ((cp < 32 && cp != '\t' && cp != '\n') || (cp >= 127 && cp < 160))
            return "text_has_control_characters";
        visible |= !utf8::isSpace(cp);
    }
    return visible ? "" : "text_empty";
}

std::string literal(const Options &opts, std::string_view body, Literal &out) {
    if (auto why = prepareText(body, out); !why.empty())
        return why;
    json::Writer w;
    w.beginArray()
        .beginObject()
        .key("type")
        .value("rich_text")
        .key("elements")
        .beginArray()
        .beginObject()
        .key("type")
        .value("rich_text_section")
        .key("elements")
        .beginArray();
    const auto plain = [&](std::string_view s) {
        if (looksLikeTag(s))
            return false;
        findBroadcasts(s, out.broadcasts);
        writePlain(w, s);
        out.fallback.append(str::escapeHtml(s));
        return true;
    };
    const std::string_view value = out.text;
    size_t                 pos   = 0;
    for (auto start = value.find('<'); start != value.npos; start = value.find('<', start + 1)) {
        const auto end = value.find_first_of("<>", start + 1);
        if (end == value.npos)
            break;
        if (value[end] == '<')
            continue;
        const auto token     = value.substr(start + 1, end - start - 1);
        const bool person    = token.starts_with('@') && validId(token.substr(1), "UW");
        const bool group     = token.starts_with("!subteam^") && validId(token.substr(8), "S");
        const bool broadcast = token == "!here" || token == "!channel" || token == "!everyone";
        if (!person && !group && !broadcast)
            continue;
        if (!plain(value.substr(pos, start - pos)))
            return "unsupported_tag";
        w.beginObject();
        if (person) {
            const auto name = token.substr(1);
            out.people.emplace(name);
            w.key("type").value("user").key("user_id").value(name);
        } else if (broadcast) {
            const auto name = token.substr(1);
            out.broadcasts.emplace(name);
            w.key("type").value("broadcast").key("range").value(name);
        } else {
            const auto name = token.substr(8);
            out.groups.emplace(name);
            w.key("type").value("usergroup").key("usergroup_id").value(name);
        }
        w.endObject();
        out.fallback.append(value.substr(start, end - start + 1));
        start = end;
        pos   = end + 1;
    }
    if (!plain(value.substr(pos)))
        return "unsupported_tag";
    if ((!out.broadcasts.empty() || !out.groups.empty()) && !opts.allowBroadcast)
        return "broadcast_not_allowed";
    if (out.people.size() + out.groups.size() > 20)
        return "too_many_mentions";
    out.blocks = w.endArray().endObject().endArray().endObject().endArray().take();
    return {};
}

// Only Slack mentions can alert another person. Parse them in mrkdwn
// as well as Block Kit's typed rich-text elements before checking the target.
bool markupMentions(std::string_view text, Literal &out) {
    findBroadcasts(text, out.broadcasts);
    for (auto start = text.find('<'); start != text.npos; start = text.find('<', start + 1)) {
        const auto end = text.find_first_of("<>", start + 1);
        if (end == text.npos || text[end] != '>')
            continue;
        auto tag = text.substr(start + 1, end - start - 1);
        tag      = tag.substr(0, tag.find('|'));
        if (tag.starts_with('@')) {
            if (!validId(tag.substr(1), "UW"))
                return false;
            out.people.emplace(tag.substr(1));
        } else if (tag.starts_with("!subteam^")) {
            if (!validId(tag.substr(8), "S"))
                return false;
            out.groups.emplace(tag.substr(8));
        } else if (tag == "!here" || tag == "!channel" || tag == "!everyone") {
            out.broadcasts.emplace(tag.substr(1));
        } else if (tag.starts_with('!') && !tag.starts_with("!date^")) {
            return false;
        }
        start = end;
    }
    return true;
}

bool blockMentions(json::Value node, Literal &out) {
    if (node.isObject()) {
        std::set<std::string_view> keys;
        for (const auto field : node)
            if (!keys.insert(field.key()).second)
                return false;
    }
    const auto type = node["type"].str();
    if (type == "user") {
        if (!validId(node["user_id"].str(), "UW"))
            return false;
        out.people.emplace(node["user_id"].str());
    } else if (type == "usergroup") {
        if (!validId(node["usergroup_id"].str(), "S"))
            return false;
        out.groups.emplace(node["usergroup_id"].str());
    } else if (type == "broadcast") {
        const auto range = node["range"].str();
        if (range != "here" && range != "channel" && range != "everyone")
            return false;
        out.broadcasts.emplace(range);
    }
    if (node["text"].isString() && !markupMentions(node["text"].str(), out))
        return false;
    for (const auto child : node)
        if ((child.isObject() || child.isArray()) && !blockMentions(child, out))
            return false;
    return true;
}

// The Slack composer supports emphasis and lists. A Markdown heading is
// presented as a bold line in Slack, except inside a fenced code sample.
std::string markdownHeadings(std::string_view input) {
    std::string text;
    bool        fence = false, first = true;
    for (auto line : str::split(input, '\n')) {
        if (!first)
            text.push_back('\n');
        first           = false;
        const auto body = str::trim(line);
        if (body.starts_with("```"))
            fence = !fence;
        const auto hashes = body.find_first_not_of('#');
        if (!fence && hashes >= 1 && hashes <= 6 && body[hashes] == ' ') {
            const auto heading = str::trim(body.substr(hashes));
            if (!heading.empty()) {
                text += "**";
                text.append(heading);
                text += "**";
                continue;
            }
        }
        text.append(line);
    }
    return text;
}

std::string sendContent(const Options &opts, json::Value req, Literal &out) {
    const auto format = req["content_type"].str("text/plain");
    const auto blocks = req["blocks"];
    const auto body   = req["text"].str();
    if (format != "text/plain" && format != "text/markdown")
        return "invalid_content_type";
    if (!blocks.exists() && format == "text/plain")
        return literal(opts, body, out);
    out.structured = true;
    if (blocks.exists()) {
        if (!blocks.isArray() || !blocks.size() || blocks.size() > 50)
            return "invalid_blocks";
        for (const auto b : blocks)
            if (!b.isObject() || b["type"].str().empty())
                return "invalid_blocks";
        out.blocks = json::write(blocks);
        if (out.blocks.size() > 64 * 1024 || !blockMentions(blocks, out))
            return "invalid_blocks";
    }
    if (!body.empty() || !blocks.exists()) {
        if (auto why = prepareText(body, out); !why.empty())
            return why;
        if (!markupMentions(out.text, out))
            return "unsupported_tag";
        if (format == "text/markdown") {
            auto composed = mrkdwn::compose(markdownHeadings(out.text), !blocks.exists());
            out.fallback  = std::move(composed.mrkdwn);
            if (!blocks.exists())
                out.blocks = std::move(composed.blocks);
        } else {
            // Keep plain text and the same fallback escaping as a literal send.
            Literal fallback;
            if (auto why = literal(opts, body, fallback); !why.empty())
                return why;
            out.fallback = std::move(fallback.fallback);
        }
    }
    if ((!out.broadcasts.empty() || !out.groups.empty()) && !opts.allowBroadcast)
        return "broadcast_not_allowed";
    if (out.people.size() + out.groups.size() > 20)
        return "too_many_mentions";
    return {};
}

// Slack returns object keys in a different order and assigns IDs to blocks.
// Keep order for arrays and match content and caller-supplied IDs exactly.
bool sameBlockValue(json::Value sent, json::Value read, int depth = 0) {
    if (sent.type() != read.type())
        return false;
    if (sent.isArray()) {
        if (sent.size() != read.size())
            return false;
        auto rhs = read.begin();
        for (const auto value : sent) {
            if (!sameBlockValue(value, *rhs, depth + 1))
                return false;
            ++rhs;
        }
        return true;
    }
    if (sent.isObject()) {
        for (const auto value : sent)
            if (!sameBlockValue(value, read[value.key()], depth + 1))
                return false;
        for (const auto value : read) {
            if (sent.has(value.key()))
                continue;
            if (depth == 1 && value.key() == "block_id" && value.isString())
                continue;
            if (value.key() == "verbatim" && read["type"].str() == "mrkdwn" && value.isBool() &&
                !value.boolean())
                continue;
            if (value.key() == "emoji" && read["type"].str() == "plain_text" && value.isBool() &&
                value.boolean())
                continue;
            // chat.update stores lists with their default indent and border
            // and flags links it cannot vouch for; neither changes the content.
            if ((value.key() == "indent" || value.key() == "border") &&
                read["type"].str() == "rich_text_list" && value.isInt() && !value.integer())
                continue;
            if (value.key() == "unsafe" && read["type"].str() == "link" && value.isBool())
                continue;
            return false;
        }
        return true;
    }
    return json::write(sent) == json::write(read);
}

std::optional<std::string> plainText(json::Value blocks) {
    if (!blocks.isArray() || blocks.size() != 1 || blocks[0]["type"].str() != "rich_text" ||
        !blocks[0]["elements"].isArray())
        return {};
    std::string text;
    for (const json::Value section : blocks[0]["elements"]) {
        if (section["type"].str() != "rich_text_section" || !section["elements"].isArray())
            return {};
        std::string run;
        for (const json::Value e : section["elements"]) {
            for (const json::Value style : e["style"])
                if (style.boolean())
                    return {};
            const auto kind = e["type"].str();
            if (kind == "text" && e["text"].isString()) {
                run.append(e["text"].str());
                text.append(e["text"].str());
                continue;
            }
            if (looksLikeTag(run))
                return {};
            run.clear();
            if (kind == "link" && e["url"].isString() &&
                (e["text"].str().empty() || e["text"].str() == e["url"].str())) {
                text.append(e["url"].str());
            } else if (kind == "user" && validId(e["user_id"].str(), "UW")) {
                text += "<@";
                text.append(e["user_id"].str());
                text += '>';
            } else if (kind == "usergroup" && validId(e["usergroup_id"].str(), "S")) {
                text += "<!subteam^";
                text.append(e["usergroup_id"].str());
                text += '>';
            } else if (
                kind == "broadcast" &&
                (e["range"].str() == "here" || e["range"].str() == "channel" ||
                 e["range"].str() == "everyone")
            ) {
                text += "<!";
                text.append(e["range"].str());
                text += '>';
            } else if (kind == "emoji") {
                auto hex = e["unicode"].str();
                if (hex.empty())
                    return {};
                while (!hex.empty()) {
                    const auto part = hex.substr(0, hex.find('-'));
                    uint32_t   cp   = 0;
                    const auto parsed =
                        std::from_chars(part.data(), part.data() + part.size(), cp, 16);
                    if (parsed.ec != std::errc() || parsed.ptr != part.data() + part.size() ||
                        cp == 0 || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
                        return {};
                    utf8::append(text, cp);
                    if (part.size() == hex.size())
                        break;
                    hex.remove_prefix(part.size() + 1);
                    if (hex.empty())
                        return {};
                }
            } else {
                return {};
            }
        }
        if (looksLikeTag(run))
            return {};
    }
    return text;
}

bool listDrafts(
    const Api &api, std::deque<json::Document> &pages, std::vector<json::Value> &drafts
) {
    std::set<std::string_view> seen;
    std::set<std::string>      cursors;
    std::string                next;
    for (int page = 0; page < 100; ++page) {
        std::string form = "is_active=true&limit=100";
        if (!next.empty())
            addParam(form, "next_ts", next);
        auto &response = pages.emplace_back();
        if (!api.call("drafts.list", std::move(form), response).empty())
            return false;
        const auto batch = response.root()["drafts"];
        if (!batch.isArray())
            return false;
        for (const json::Value v : batch) {
            const auto key = v["id"].str();
            if (key.empty())
                return false;
            if (seen.insert(key).second && !v["is_deleted"].boolean() && !v["is_sent"].boolean())
                drafts.push_back(v);
        }
        if (!response.root()["has_more"].boolean())
            return true;
        next = batch.size() ? json::owned(batch[batch.size() - 1]["last_updated_ts"]) : "";
        if (next.empty() || !cursors.insert(next).second)
            return false;
    }
    return false;
}

json::Value findDraft(const std::vector<json::Value> &drafts, std::string_view key) {
    const auto found =
        std::ranges::find_if(drafts, [key](json::Value d) { return d["id"].str() == key; });
    return found == drafts.end() ? json::Value() : *found;
}

// Some synced DM drafts identify the destination only by user IDs. A
// reader can resolve one exact peer using the desktop directory
// or the conversation/peer pair already verified by checkTarget.
std::string_view destinationChannel(json::Value destination, const Options &opts) {
    auto channel = destination["channel_id"].str();
    if (!channel.empty())
        return channel;
    const auto users = destination["user_ids"];
    if (!users.isArray() || users.size() != 1)
        return {};
    const auto peer = users[0].str();
    if (!validId(peer, "UW"))
        return {};
    if (peer == opts.peer && opts.channel.starts_with("D"))
        return opts.channel;
    const auto found = opts.dmChannels.find(peer);
    return found == opts.dmChannels.end() ? std::string_view() : std::string_view(found->second);
}

bool hasTarget(json::Value draft, const Options &opts, bool checkThread) {
    for (const json::Value dest : draft["destinations"])
        if (destinationChannel(dest, opts) == opts.channel &&
            (!checkThread || dest["thread_ts"].str() == opts.thread))
            return true;
    return false;
}

bool attached(json::Value draft) {
    return draft["destinations"].size() == 1 &&
           (!draft.has("is_from_composer") ||
            (draft["is_from_composer"].isBool() && !draft["is_from_composer"].boolean()));
}

bool writable(json::Value draft) {
    return attached(draft) && !slack::mapjson::epochSecs(draft["date_scheduled"]) &&
           !draft["file_ids"].size() && !draft["attachments"].size();
}

void draftSummary(
    json::Writer &out, json::Value d, const Options &opts, std::string_view key = {}
) {
    out.beginObject().key("id").value(d.exists() ? d["id"].str() : key);
    if (d.exists()) {
        const int64_t when = slack::mapjson::epochSecs(d["date_scheduled"]);
        out.key("kind")
            .value(
                when          ? "scheduled"
                : attached(d) ? "attached"
                              : "saved"
            )
            .key("last_updated_ts")
            .value(d["last_updated_ts"].str())
            .key("created")
            .value(slack::mapjson::epochSecs(d["date_created"]))
            .key("destinations")
            .beginArray();
        for (auto destination : d["destinations"]) {
            out.beginObject().key("channel_id").value(destinationChannel(destination, opts));
            if (destination["user_ids"].isArray()) {
                out.key("user_ids").beginArray();
                for (auto user : destination["user_ids"])
                    if (validId(user.str(), "UW"))
                        out.value(user.str());
                out.endArray();
            }
            if (!destination["thread_ts"].str().empty())
                out.key("thread_ts").value(destination["thread_ts"].str());
            out.endObject();
        }
        out.endArray();
        if (when)
            out.key("scheduled").value(when);
        if (d["file_ids"].size())
            out.key("files").value(int64_t(d["file_ids"].size()));
    }
    out.endObject();
}

bool listIds(
    const Api             &api,
    std::string_view       method,
    std::string_view       field,
    std::string_view       channel,
    std::set<std::string> &ids
) {
    std::set<std::string> cursors;
    std::string           cursor;
    for (int page = 0; page < 100; ++page) {
        std::string form = "limit=200";
        addParam(form, "channel", channel);
        if (!cursor.empty())
            addParam(form, "cursor", cursor);
        json::Document result;
        if (!api.call(method, std::move(form), result).empty() || !result.root()[field].isArray())
            return false;
        for (const json::Value v : result.root()[field])
            if (v.isString())
                ids.emplace(v.str());
        cursor = json::owned(result.root()["response_metadata"]["next_cursor"]);
        if (cursor.empty())
            return true;
        if (!cursors.insert(cursor).second)
            return false;
    }
    return false;
}

bool getUser(const Api &api, std::string_view key, std::string &name) {
    std::string form;
    addParam(form, "user", key);
    json::Document reply;
    if (!api.call("users.info", std::move(form), reply).empty())
        return false;
    const auto user = reply.root()["user"];
    if (user["id"].str() != key || user["deleted"].boolean())
        return false;
    name = json::owned(user["profile"]["display_name"]);
    if (name.empty())
        name = json::owned(user["real_name"]);
    if (name.empty())
        name = json::owned(user["name"]);
    return true;
}

bool getMessage(
    const Api       &api,
    const Options   &opts,
    std::string_view ts,
    std::string_view root,
    json::Document  &response,
    json::Value     &found
) {
    std::string form = "inclusive=true&limit=15";
    addParam(form, "channel", opts.channel);
    addParam(form, "oldest", ts);
    addParam(form, "latest", ts);
    if (!root.empty())
        addParam(form, "ts", root);
    if (!api.call(
                root.empty() ? "conversations.history" : "conversations.replies",
                std::move(form),
                response
        )
             .empty() ||
        !response.root()["messages"].isArray())
        return false;
    for (const json::Value msg : response.root()["messages"])
        if (msg["ts"].str() == ts &&
            (!msg["channel"].isString() || msg["channel"].str() == opts.channel)) {
            found = msg;
            break;
        }
    return true;
}

std::string checkTarget(const Api &api, Options &opts, const Literal &text, json::Writer &out) {
    json::Document doc;
    std::string    form;
    addParam(form, "channel", opts.channel);
    if (!api.call("conversations.info", std::move(form), doc).empty())
        return "conversation_lookup_failed";
    const json::Value c = doc.root()["channel"];
    if (c["id"].str() != opts.channel ||
        (c["context_team_id"].isString() && c["context_team_id"].str() != opts.workspace))
        return "conversation_mismatch";
    const bool dm = c["is_im"].boolean(), group = c["is_mpim"].boolean();
    const bool member   = c["is_member"].boolean() || dm || group;
    const bool archived = c["is_archived"].boolean();
    opts.groupDm        = group;
    std::string peer;
    if (dm) {
        if (opts.peer.empty() || c["user"].str() != opts.peer)
            return "dm_peer_mismatch";
        if (c["is_user_deleted"].boolean() || !getUser(api, opts.peer, peer))
            return "dm_peer_unavailable";
    } else if (!opts.peer.empty()) {
        return "expect_user_is_only_for_dms";
    }
    out.key("target")
        .beginObject()
        .key("channel")
        .value(opts.channel)
        .key("name")
        .value(c["name"].str())
        .key("kind")
        .value(
            dm                          ? "dm"
            : group                     ? "group_dm"
            : c["is_private"].boolean() ? "private_channel"
                                        : "channel"
        )
        .key("member")
        .value(member)
        .key("archived")
        .value(archived)
        .key("externally_shared")
        .value(c["is_ext_shared"].boolean() || c["is_pending_ext_shared"].boolean());
    if (dm)
        out.key("peer").value(opts.peer).key("peer_name").value(peer);
    if (!opts.thread.empty())
        out.key("thread_ts").value(opts.thread);
    out.endObject();
    if (archived || !member)
        return archived ? "conversation_archived" : "not_a_member";
    if (!opts.thread.empty()) {
        json::Document history;
        json::Value    root;
        if (!getMessage(api, opts, opts.thread, {}, history, root) || !root.exists() ||
            (!root["thread_ts"].str().empty() && root["thread_ts"].str() != opts.thread))
            return "thread_not_found";
    }
    if (text.people.empty() && text.groups.empty())
        return {};
    std::set<std::string> members;
    if (!text.people.empty() &&
        !listIds(api, "conversations.members", "members", opts.channel, members))
        return "members_lookup_failed";
    struct Mention {
        std::string key, name;
        bool        group, member;
    };
    std::vector<Mention> mentions;
    for (const auto &person : text.people) {
        std::string name;
        if (!getUser(api, person, name))
            return "mentioned_user_unavailable";
        mentions.push_back({person, std::move(name), false, members.contains(person)});
    }
    if (!text.groups.empty()) {
        json::Document groups;
        if (!api.call("usergroups.list", "include_disabled=false", groups).empty())
            return "mentioned_group_lookup_failed";
        for (const auto &groupId : text.groups) {
            std::string name;
            for (const json::Value g : groups.root()["usergroups"])
                if (g["id"].str() == groupId && !g["date_delete"].integer())
                    name = json::owned(g["name"]);
            if (name.empty())
                return "mentioned_group_not_found";
            mentions.push_back({groupId, std::move(name), true, false});
        }
    }
    out.key("mentions").beginArray();
    for (const auto &mention : mentions) {
        out.beginObject().key("id").value(mention.key).key("name").value(mention.name);
        if (!mention.group)
            out.key("in_conversation").value(mention.member);
        out.endObject();
    }
    out.endArray();
    return {};
}

Result finish(json::Writer &out, int code, std::string_view reason = {}, bool dryRun = false) {
    const char *status = code == Ok           ? (dryRun ? "dry_run" : "done")
                         : code == Unknown    ? "unknown"
                         : code == Unverified ? "done_unverified"
                                              : "not_done";
    out.key("status").value(status);
    if (!reason.empty())
        out.key("reason").value(reason);
    return {code, out.endObject().take()};
}

Result mutationError(json::Writer &out, const std::string &error, const json::Document &reply) {
    if (error == "attached_draft_exists")
        return finish(out, Exists, error);
    if (error == "draft_has_conflict")
        return finish(out, Changed, error);
    const auto value = reply.root()["ok"];
    if (value.isBool() && !value.boolean() && !slack::isTransientSlackError(error) &&
        !slack::isTransportError(error))
        return finish(out, NotDone, "slack_refused_change");
    return finish(out, Unknown, "no_definitive_change_result");
}

void writePermalink(
    const Api &api, std::string_view channel, std::string_view ts, json::Writer &out
) {
    std::string query;
    addParam(query, "conversation", channel);
    addParam(query, "message_ts", ts);
    json::Document link;
    if (!api.call("chat.getPermalink", std::move(query), link).empty())
        return;
    net::Url   address;
    const auto permalink = link.root()["permalink"].str();
    if (address.parse(permalink) && address.scheme == "https" && address.port == 443 &&
        slackHost(address.host))
        out.key("permalink").value(permalink);
}

// chat.update keeps a structured message's blocks but stores its text
// fallback with every line break turned into a space (`flattened`).
bool messageMatches(
    json::Value msg, const Literal &text, json::Writer &out, bool flattened = false
) {
    if (!text.structured) {
        const bool exact = plainText(msg["blocks"]) == text.text;
        out.key("text_matches").value(exact);
        return exact;
    }
    json::Document expected;
    const bool     blocksMatch =
        expected.parse(text.blocks) && sameBlockValue(expected.root(), msg["blocks"]);
    std::string fallback = text.fallback;
    if (flattened)
        std::ranges::replace(fallback, '\n', ' ');
    const bool fallbackMatches = text.fallback.empty() || msg["text"].str() == text.fallback ||
                                 msg["text"].str() == fallback;
    out.key("blocks_match").value(blocksMatch).key("text_matches").value(fallbackMatches);
    return blocksMatch && fallbackMatches;
}

Result send(
    Api &api, const Options &opts, const Literal &text, std::string_view sender, json::Writer &out
) {
    if (!opts.apply)
        return finish(out, Ok, {}, true);
    const std::string clientId = crypto::uuid4();
    if (clientId.empty())
        return finish(out, NotDone, "random_id_failed");
    out.key("client_msg_id").value(clientId);
    std::string form;
    addParam(form, "channel", opts.channel);
    if (!text.fallback.empty())
        addParam(form, "text", text.fallback);
    addParam(form, "blocks", text.blocks);
    if (text.structured) {
        addParam(form, "unfurl_links", "false");
        addParam(form, "unfurl_media", "false");
    }
    addParam(form, "client_msg_id", clientId);
    if (!opts.thread.empty())
        addParam(form, "thread_ts", opts.thread);
    json::Document reply;
    api.budget(30000);
    const std::string error = api.call("chat.postMessage", std::move(form), reply);
    if (!error.empty())
        return mutationError(out, error, reply);
    const auto ts = reply.root()["ts"].str();
    if (!timestamp(ts) || reply.root()["channel"].str() != opts.channel)
        return finish(out, Unknown, "unexpected_post_response");
    out.key("ts").value(ts);
    api.budget(20000);
    json::Document history;
    json::Value    msg;
    if (!getMessage(api, opts, ts, opts.thread, history, msg) || !msg.exists())
        return finish(out, Unverified, "post_read_back_failed");
    const bool exact         = messageMatches(msg, text, out);
    const auto thread        = msg["thread_ts"].str();
    const bool correctThread = thread == opts.thread || (opts.thread.empty() && thread == ts);
    if (msg["user"].str() != sender || !correctThread || !exact)
        return finish(out, Unverified, "post_read_back_differs");
    writePermalink(api, opts.channel, ts, out);
    return finish(out, Ok);
}

void messageSummary(json::Writer &out, std::string_view key, json::Value msg) {
    auto text = json::owned(msg["text"]);
    if (text.empty())
        text = slack::mapjson::blocksToMrkdwn(msg["blocks"]);
    const auto exact = plainText(msg["blocks"]);
    out.key(key)
        .beginObject()
        .key("ts")
        .value(msg["ts"].str())
        .key("thread_ts")
        .value(msg["thread_ts"].str())
        .key("user_id")
        .value(msg["user"].str())
        .key("edited")
        .value(msg["edited"].isObject())
        .key("text")
        .value(exact ? *exact : text)
        .key("text_exact")
        .value(bool(exact));
    // Slack renders the blocks, not the text fallback: show what it stores.
    if (msg["blocks"].isArray())
        out.key("blocks").value(msg["blocks"]);
    out.endObject();
}

// Edit one message the signed-in user posted. The target is read first so the
// preview shows the text being replaced; the change uses chat.update with
// parse=none like the desktop composer's edit, then reads the message back.
Result edit(
    Api &api, const Options &opts, const Literal &text, std::string_view sender, json::Writer &out
) {
    json::Document history;
    json::Value    msg;
    if (!getMessage(api, opts, opts.ts, opts.thread, history, msg))
        return finish(out, NotDone, "message_lookup_failed");
    const auto thread = msg["thread_ts"].str();
    // A thread reply is only reachable with its --thread; a root or plain
    // message must not be addressed as a reply of some other thread.
    if (!msg.exists() || (opts.thread.empty() && !thread.empty() && thread != opts.ts) ||
        (!opts.thread.empty() && thread != opts.thread))
        return finish(out, NotFound, "message_not_found");
    messageSummary(out, "current", msg);
    if (msg["user"].str() != sender)
        return finish(out, NotDone, "not_own_message");
    if (!opts.apply)
        return finish(out, Ok, {}, true);
    std::string form;
    addParam(form, "channel", opts.channel);
    addParam(form, "ts", opts.ts);
    if (!text.fallback.empty())
        addParam(form, "text", text.fallback);
    addParam(form, "blocks", text.blocks);
    // chat.update parses as "client" unless told otherwise (see SlackBackend::editBlocks).
    addParam(form, "parse", "none");
    json::Document reply;
    api.budget(30000);
    const std::string error = api.call("chat.update", std::move(form), reply);
    if (!error.empty())
        return mutationError(out, error, reply);
    if (reply.root()["ts"].str() != opts.ts || reply.root()["channel"].str() != opts.channel)
        return finish(out, Unknown, "unexpected_update_response");
    out.key("ts").value(opts.ts);
    api.budget(20000);
    json::Document after;
    json::Value    updated;
    if (!getMessage(api, opts, opts.ts, opts.thread, after, updated) || !updated.exists())
        return finish(out, Unverified, "edit_read_back_failed");
    messageSummary(out, "message", updated);
    const bool exact = messageMatches(updated, text, out, true);
    if (updated["user"].str() != sender || !exact)
        return finish(out, Unverified, "edit_read_back_differs");
    writePermalink(api, opts.channel, opts.ts, out);
    return finish(out, Ok);
}

bool ownDraft(json::Value draft, const Options &opts) {
    return draft["destinations"].isArray() &&
           (!draft["team_id"].isString() || draft["team_id"].str() == opts.workspace) &&
           (!draft["user_id"].isString() || draft["user_id"].str() == opts.sender);
}

Result draft(Api &api, const Options &opts, const Literal &text, json::Writer &out) {
    std::deque<json::Document> pages;
    std::vector<json::Value>   drafts;
    if (!listDrafts(api, pages, drafts))
        return finish(out, NotDone, "draft_list_failed");
    if (opts.verb == "list") {
        out.key("drafts").beginArray();
        for (const auto d : drafts)
            if (ownDraft(d, opts) && (opts.channel.empty() || hasTarget(d, opts, false)))
                draftSummary(out, d, opts);
        out.endArray();
        return finish(out, Ok);
    }
    const bool creating = opts.verb == "create";
    const auto existing = findDraft(drafts, opts.draft);
    if (!creating && (!existing.exists() || !ownDraft(existing, opts)))
        return finish(out, NotDone, "draft_not_found");
    if (opts.verb == "show") {
        if (!opts.channel.empty() && !hasTarget(existing, opts, false))
            return finish(out, NotDone, "draft_not_found");
        out.key("drafts").beginArray();
        draftSummary(out, existing, opts);
        out.endArray();
        const auto body = plainText(existing["blocks"]);
        out.key("text")
            .value(body ? *body : slack::mapjson::blocksToMrkdwn(existing["blocks"]))
            .key("text_exact")
            .value(bool(body));
        return finish(out, Ok);
    }
    if (creating) {
        std::vector<json::Value> matches;
        for (auto d : drafts) {
            if (hasTarget(d, opts, true)) {
                if (!ownDraft(d, opts))
                    return finish(out, Exists, "draft_exists");
                matches.push_back(d);
            } else if (opts.groupDm && ownDraft(d, opts)) {
                // A saved multi-person draft may name only users, with no
                // stable conversation ID. Do not create over a possible match.
                for (auto dest : d["destinations"])
                    if (dest["channel_id"].str().empty() && dest["user_ids"].size() > 1 &&
                        dest["thread_ts"].str() == opts.thread)
                        return finish(out, Exists, "group_draft_target_unverified");
            }
        }
        if (!matches.empty()) {
            out.key("drafts").beginArray();
            for (auto d : matches)
                draftSummary(out, d, opts);
            out.endArray();
            return finish(out, Exists, "draft_exists");
        }
    } else {
        const char *reason = nullptr;
        if (existing["last_updated_ts"].str() != opts.version)
            reason = "draft_changed";
        else if (existing["destinations"].size() != 1 || !hasTarget(existing, opts, true))
            reason = "draft_is_for_another_target";
        else if (slack::mapjson::epochSecs(existing["date_scheduled"]))
            reason = "draft_is_scheduled";
        else if (opts.verb == "update" && !writable(existing))
            reason = "draft_not_writable";
        if (reason || !opts.apply) {
            out.key("drafts").beginArray();
            draftSummary(out, existing, opts);
            out.endArray();
        }
        if (reason)
            return finish(
                out, reason == std::string_view("draft_changed") ? Changed : NotDone, reason
            );
    }
    if (!opts.apply)
        return finish(out, Ok, {}, true);

    const bool  deleting = opts.verb == "delete";
    std::string form;
    if (!deleting) {
        json::Writer destinations;
        destinations.beginArray().beginObject().key("channel_id").value(opts.channel);
        if (!opts.thread.empty())
            destinations.key("thread_ts").value(opts.thread).key("broadcast").value(false);
        addParam(form, "destinations", destinations.endObject().endArray().take());
        addParam(form, "blocks", text.blocks);
        addParam(form, "attachments", "[]");
        addParam(form, "file_ids", "[]");
        addParam(form, "is_from_composer", "false");
    }
    if (creating) {
        const std::string clientId = crypto::uuid4();
        if (clientId.empty())
            return finish(out, NotDone, "random_id_failed");
        addParam(form, "client_msg_id", clientId);
        out.key("client_msg_id").value(clientId);
    } else {
        // Ordinary composer drafts carry the local edit time in Unix milliseconds.
        // Give Slack the next millisecond after the exact version we just checked.
        // A conflict is final. Concurrent remote edits within a millisecond cannot
        // be distinguished by that wire field.
        int64_t      seconds = 0;
        int          millis  = 0;
        const size_t dot     = opts.version.find('.');
        std::from_chars(opts.version.data(), opts.version.data() + dot, seconds);
        std::from_chars(opts.version.data() + dot + 1, opts.version.data() + dot + 4, millis);
        addParam(form, "draft_id", opts.draft);
        addParam(form, "client_last_updated_ts", std::to_string(seconds * 1000 + millis + 1));
    }
    json::Document mutated;
    api.budget(30000);
    const std::string error =
        api.call("drafts." + std::string(opts.verb), std::move(form), mutated);
    if (!error.empty())
        return mutationError(out, error, mutated);
    const auto key = deleting ? opts.draft : mutated.root()["draft"]["id"].str();
    if (!draftId(key) || (!creating && key != opts.draft))
        return finish(out, Unknown, "unexpected_draft_response");

    api.budget(20000);
    drafts.clear();
    pages.clear();
    const bool read = listDrafts(api, pages, drafts);
    const auto d    = read ? findDraft(drafts, key) : json::Value();
    out.key("drafts").beginArray();
    draftSummary(out, d.exists() && ownDraft(d, opts) ? d : json::Value(), opts, key);
    out.endArray();
    if (!read)
        return finish(out, Unverified, "draft_read_back_failed");
    if (deleting)
        return d.exists() ? finish(out, Unverified, "draft_still_present") : finish(out, Ok);
    const bool exact = plainText(d["blocks"]) == text.text;
    out.key("text_matches").value(exact);
    if (!exact || !writable(d) || !ownDraft(d, opts) || !hasTarget(d, opts, true))
        return finish(out, Unverified, "draft_read_back_differs");
    return finish(out, Ok);
}

bool versionTimestamp(std::string_view value) {
    return timestamp(value) || (value.size() > 1 && value.back() >= '0' && value.back() <= '9' &&
                                timestamp(value.substr(0, value.size() - 1)));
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
        if (k == "workspace" || k == "action" || (k == "channel" && opts.verb != "status") ||
            (k == "thread" && (opts.textChange() || opts.versioned() || opts.verb == "read")) ||
            ((k == "id" || k == "draft_id") && (opts.verb == "show" || opts.versioned())) ||
            (k == "expect_updated" && opts.versioned()) ||
            (k == "expect_user" && (opts.textChange() || opts.versioned())) ||
            (k == "text" && opts.textChange()) || (k == "content_type" && opts.message()) ||
            (k == "ts" && opts.verb == "edit") ||
            (opts.verb == "read" &&
             (k == "target_ts" || k == "oldest" || k == "latest" || k == "cursor"))) {
            if (!f.isString())
                return false;
        } else if (
            (k == "send" && opts.verb == "send") ||
            (k == "apply" && (opts.verb == "create" || opts.verb == "edit" || opts.versioned())) ||
            (k == "allow_broadcast" && opts.textChange())
        ) {
            if (!f.isBool())
                return false;
        } else if (k == "blocks" && opts.message()) {
            if (!f.isArray())
                return false;
        } else if (k != "limit" || opts.verb != "read" || !f.isInt()) {
            return false;
        }
    }
    return !(seen.contains("id") && seen.contains("draft_id"));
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
    const DmChannels    &dmChannels,
    const CatalogAccess *catalogAccess
) {
    const auto action = request["action"].str();
    Options    opts(dmChannels);
    opts.verb           = action.starts_with("draft ") ? action.substr(6) : action;
    opts.workspace      = request["workspace"].str();
    opts.channel        = request["channel"].str();
    opts.thread         = request["thread"].str();
    opts.peer           = request["expect_user"].str();
    opts.draft          = request["draft_id"].str(request["id"].str());
    opts.version        = request["expect_updated"].str();
    opts.ts             = request["ts"].str();
    opts.apply          = request[action == "send" ? "send" : "apply"].boolean();
    opts.allowBroadcast = request["allow_broadcast"].boolean();

    json::Writer out;
    out.beginObject().key("action").value(action);
    const bool reading = action == "read" || action == "status";
    const bool drafts  = action == "draft list" || action == "draft show" ||
                         action == "draft create" || action == "draft update" ||
                         action == "draft delete";
    const bool catalog = isCatalogAction(action);
    if (!validId(opts.workspace, "TE"))
        return finish(out, Usage, "invalid_arguments");
    if (!catalog &&
        ((!drafts && !reading && !opts.message()) || !validFields(request, opts) ||
         (action == "edit" && !timestamp(opts.ts)) ||
         (!opts.peer.empty() && !validId(opts.peer, "UW")) ||
         (!opts.thread.empty() && !timestamp(opts.thread)) ||
         (opts.channel.empty() ? !(opts.verb == "show" || opts.verb == "list" || action == "status")
                               : !validId(opts.channel, "CDG")) ||
         ((opts.verb == "show" || opts.versioned()) && !draftId(opts.draft)) ||
         (opts.versioned() && !versionTimestamp(opts.version))))
        return finish(out, Usage, "invalid_arguments");
    if (opts.workspace != workspace)
        return finish(out, NotSignedIn, "workspace_sign_in_mismatch");
    Literal text;
    if (opts.textChange()) {
        const auto err = opts.message() ? sendContent(opts, request, text)
                                        : literal(opts, request["text"].str(), text);
        if (!err.empty())
            return finish(out, Usage, err);
        out.key("text")
            .value(text.text)
            .key("bytes")
            .value(int64_t(text.text.size()))
            .key("sha256")
            .value(crypto::hex(crypto::bytes(crypto::sha256(text.text))))
            .key("trailing_newlines_trimmed")
            .value(text.trailingNewlines);
        if (text.structured) {
            json::Document blocks;
            if (blocks.parse(text.blocks))
                out.key("blocks").value(blocks.root());
            out.key("content_type").value(request["content_type"].str("text/plain"));
        }
        if (!text.broadcasts.empty()) {
            out.key("broadcasts").beginArray();
            for (const auto &mention : text.broadcasts)
                out.value(mention);
            out.endArray();
        }
    }

    Api            api(call);
    json::Document auth;
    const auto     err = api.call("auth.test", {}, auth);
    if (!err.empty())
        return finish(
            out,
            reading || (catalog && !isCatalogMutation(action)) ? readError(err) : NotDone,
            "sign_in_check_failed"
        );
    const auto sender = auth.root()["user_id"].str();
    opts.sender       = sender;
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
    if (action == "read")
        return readPage(api, opts, request, out, host);
    if (opts.textChange() ||
        (opts.versioned() && (!opts.peer.empty() || opts.channel.starts_with("D")))) {
        const auto why = checkTarget(api, opts, text, out);
        if (!why.empty())
            return finish(out, NotDone, why);
    }
    if (action == "edit")
        return edit(api, opts, text, sender, out);
    return action == "send" ? send(api, opts, text, sender, out) : draft(api, opts, text, out);
}

} // namespace agent_cli
