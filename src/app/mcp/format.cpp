#include "app/mcp/format.h"

#include "base/str.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>

namespace mcp::format {

namespace {

// A whole string as a non-negative int64; false on an empty string, a stray
// character or overflow (std::from_chars reports all three).
bool parseInt(std::string_view s, int64_t *out) {
    if (s.empty())
        return false;
    int64_t    v = 0;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    if (r.ec != std::errc() || r.ptr != s.data() + s.size())
        return false;
    *out = v;
    return true;
}

// A `<…>` token splits at the first '|' into its head (the id or URL) and its
// optional label; "" when there is no label.
std::string_view tokenHead(std::string_view token) {
    const size_t bar = token.find('|');
    return bar == std::string_view::npos ? token : token.substr(0, bar);
}
std::string_view tokenLabel(std::string_view token) {
    const size_t bar = token.find('|');
    return bar == std::string_view::npos ? std::string_view() : token.substr(bar + 1);
}

// One token inside `<…>`, resolved as Slack draws it. Unknown user ids
// and non-URL tokens keep their raw
// `<…>` form, so nothing is silently dropped.
std::string resolveToken(std::string_view token, const model::Store &store) {
    if (str::startsWith(token, "@")) { // <@U…> or <@U…|label>
        const model::UserRef u = store.findUser(tokenHead(token.substr(1)));
        if (u != model::kNoUser) {
            const std::string_view name = store.user(u).mentionLabel();
            if (!name.empty())
                return str::concat({"@", name});
        }
        return str::concat({"<", token, ">"}); // unknown: leave the mention as it is
    }
    if (str::startsWith(token, "#")) { // <#C…|name>
        const std::string_view id    = tokenHead(token.substr(1));
        const std::string_view label = str::trim(tokenLabel(token));
        return str::concat({"#", label.empty() ? id : label});
    }
    if (str::startsWith(token, "!")) { // <!here>, <!subteam^S…|@handle>, …
        const std::string_view cmd = token.substr(1);
        if (str::startsWith(cmd, "subteam^")) {
            const std::string_view label = str::trim(tokenLabel(cmd));
            if (!label.empty())
                return label.front() == '@' ? std::string(label) : str::concat({"@", label});
            return str::concat({"@", cmd}); // no label: keep the id
        }
        return str::concat({"@", tokenHead(cmd)});
    }
    // <url|label> or <url>; a plain "<word>" is not a link and stays literal.
    const std::string_view url   = tokenHead(token);
    const std::string_view label = str::trim(tokenLabel(token));
    if (url.find("://") == std::string_view::npos && !str::startsWith(url, "mailto:"))
        return str::concat({"<", token, ">"});
    return label.empty() ? std::string(url) : str::concat({label, " (", url, ")"});
}

} // namespace

std::string csvRow(const std::vector<std::string> &fields) {
    std::string out;
    csvRow(out, fields);
    return out;
}

void csvRow(std::string &out, const std::vector<std::string> &fields) {
    for (size_t i = 0; i < fields.size(); ++i) {
        if (i)
            out += ',';
        const std::string &f = fields[i];
        if (f.find_first_of(",\"\r\n") == std::string::npos) {
            out += f;
            continue;
        }
        out += '"';
        for (char c : f) {
            if (c == '"')
                out += '"';
            out += c;
        }
        out += '"';
    }
}

bool parseLimit(std::string_view limit, int64_t nowSecs, int64_t *oldest, int *count) {
    const std::string_view expr = str::trim(limit);
    if (expr.empty())
        return false;

    const bool digits =
        std::all_of(expr.begin(), expr.end(), [](char c) { return c >= '0' && c <= '9'; });
    if (digits) { // a bare count: no time window
        int64_t n = 0;
        if (!parseInt(expr, &n) || n < 1 || n > 1000)
            return false;
        *count  = int(n);
        *oldest = 0;
        return true;
    }

    const char unit = char(std::tolower(static_cast<unsigned char>(expr.back())));
    if (unit != 'd' && unit != 'w' && unit != 'm')
        return false;
    int64_t n = 0;
    if (!parseInt(expr.substr(0, expr.size() - 1), &n) || n <= 0)
        return false;

    // A duration asks for the newest page inside a window ending now. Calendar
    // months would need the local date; this helper only gets nowSecs, so a
    // month is the usual 30-day approximation.
    const int64_t perUnit = unit == 'd' ? 1 : unit == 'w' ? 7 : 30;
    if (n > (INT64_MAX / perUnit) / 86400)
        return false;
    const int64_t window = n * perUnit * 86400;
    if (nowSecs < INT64_MIN + window)
        return false; // the subtraction would overflow
    *count  = 100;
    *oldest = nowSecs - window;
    return true;
}

std::string
decodeText(std::string_view mrkdwn, const model::Store &store, std::string_view teamId) {
    (void)teamId; // the Store is one workspace's: no second directory to scope against
    std::string out;
    out.reserve(mrkdwn.size());
    size_t pos = 0;
    while (true) {
        const size_t open = mrkdwn.find('<', pos);
        if (open == std::string_view::npos) {
            out.append(mrkdwn.substr(pos));
            break;
        }
        out.append(mrkdwn.substr(pos, open - pos));
        const size_t close = mrkdwn.find('>', open + 1);
        if (close == std::string_view::npos) {
            out.append(mrkdwn.substr(open)); // an unclosed '<' stays literal
            break;
        }
        out += resolveToken(mrkdwn.substr(open + 1, close - open - 1), store);
        pos = close + 1;
    }
    return str::decodeEntities(out);
}

namespace {

// \n, \r, \t as spaces, trimmed.
std::string sanitizeLine(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text)
        out += (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
    return std::string(str::trim(out));
}

void pushNonEmpty(std::vector<std::string> &parts, std::string_view value) {
    const std::string trimmed(str::trim(value));
    if (!trimmed.empty())
        parts.push_back(trimmed);
}

std::string join(std::string_view sep, const std::vector<std::string> &parts) {
    std::string out;
    for (const std::string &p : parts) {
        if (!out.empty())
            out += sep;
        out += p;
    }
    return out;
}

std::string richTextElementsToText(const json::Value &elements);

std::string richTextToText(const json::Value &element) {
    const std::string kind(element["type"].str());
    if (kind == "text")
        return std::string(element["text"].str());
    if (kind == "link") {
        const std::string text(element["text"].str());
        return text.empty() ? std::string(element["url"].str()) : text;
    }
    if (kind == "broadcast") {
        const std::string range(element["range"].str());
        return range.empty() ? std::string() : str::concat({"@", range});
    }
    if (kind == "user") {
        const std::string id(element["user_id"].str());
        return id.empty() ? std::string() : str::concat({"<@", id, ">"});
    }
    if (kind == "channel") {
        const std::string id(element["channel_id"].str());
        return id.empty() ? std::string() : str::concat({"<#", id, ">"});
    }
    if (kind == "emoji") {
        const std::string name(element["name"].str());
        return name.empty() ? std::string() : str::concat({":", name, ":"});
    }
    if (kind == "usergroup") {
        const std::string id(element["usergroup_id"].str());
        return id.empty() ? std::string() : str::concat({"<@", id, ">"});
    }
    if (kind == "rich_text_section" || kind == "rich_text_list" || kind == "rich_text_quote" ||
        kind == "rich_text_preformatted")
        return richTextElementsToText(element["elements"]);
    const std::string nested = richTextElementsToText(element["elements"]);
    return nested.empty() ? std::string(element["text"].str()) : nested;
}

std::string richTextElementsToText(const json::Value &elements) {
    std::vector<std::string> parts;
    for (json::Value e : elements) {
        std::string text = richTextToText(e);
        if (!text.empty())
            parts.push_back(std::move(text));
    }
    return join(" ", parts);
}

std::string blockToText(const json::Value &block) {
    const std::string        kind(block["type"].str());
    std::vector<std::string> parts;
    if (kind == "header") {
        pushNonEmpty(parts, block["text"]["text"].str());
    } else if (kind == "section") {
        pushNonEmpty(parts, block["text"]["text"].str());
        for (json::Value field : block["fields"])
            pushNonEmpty(parts, field["text"].str());
    } else if (kind == "context") {
        for (json::Value element : block["elements"])
            pushNonEmpty(parts, element["text"].str());
    } else if (kind == "rich_text") {
        for (json::Value element : block["elements"])
            pushNonEmpty(parts, richTextToText(element));
    } else {
        pushNonEmpty(parts, block["text"].str());
    }
    return join(" ", parts);
}

std::string formatEmailUsers(const json::Value &users) {
    std::vector<std::string> out;
    for (json::Value user : users) {
        std::string address(user["address"].str());
        if (address.empty())
            address = std::string(user["name"].str());
        std::string replaced;
        for (char c : address) {
            if (c == '@')
                replaced += " at ";
            else
                replaced += c;
        }
        if (!str::trim(replaced).empty())
            out.push_back(replaced);
    }
    return join(", ", out);
}

} // namespace

std::string blocksToText(const json::Value &blocks) {
    std::vector<std::string> parts;
    for (json::Value block : blocks) {
        std::string text = blockToText(block);
        if (!str::trim(text).empty())
            parts.push_back(std::move(text));
    }
    return join(" ", parts);
}

std::string attachmentsToText(const json::Value &attachments) {
    std::vector<std::string> rendered;
    for (json::Value a : attachments) {
        std::vector<std::string> parts;
        const std::string        title = sanitizeLine(a["title"].str());
        if (!title.empty()) {
            const std::string link(str::trim(a["title_link"].str()));
            parts.push_back(link.empty() ? title : str::concat({"[", title, "](", link, ")"}));
        }
        for (const char *key : {"author_name", "pretext", "text"}) {
            const std::string value = sanitizeLine(a[key].str());
            if (!value.empty())
                parts.push_back(value);
        }
        for (json::Value field : a["fields"]) {
            const std::string ft = sanitizeLine(field["title"].str());
            const std::string fv = sanitizeLine(field["value"].str());
            if (!ft.empty() && !fv.empty())
                parts.push_back(str::concat({ft, ": ", fv}));
            else if (!ft.empty())
                parts.push_back(ft);
            else if (!fv.empty())
                parts.push_back(fv);
        }
        const std::string footer = sanitizeLine(a["footer"].str());
        if (!footer.empty())
            parts.push_back(footer);
        const std::string blocks = sanitizeLine(blocksToText(a["blocks"]));
        if (!blocks.empty())
            parts.push_back(blocks);
        if (!parts.empty())
            rendered.push_back(join("; ", parts));
    }
    return join(", ", rendered);
}

std::string emailFilesToText(const json::Value &files) {
    std::vector<std::string> rendered;
    for (json::Value file : files) {
        const std::string filetype(file["filetype"].str());
        const std::string mode(file["mode"].str());
        if (filetype != "email" && mode != "email")
            continue;
        rendered.push_back(
            str::concat(
                {"Email, From: ",
                 formatEmailUsers(file["from"]),
                 ", CC: ",
                 formatEmailUsers(file["cc"]),
                 ", Subject: ",
                 sanitizeLine(file["subject"].str())}
            )
        );
    }
    return join(", ", rendered);
}

} // namespace mcp::format
