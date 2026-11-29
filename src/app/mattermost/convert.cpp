#include "app/mattermost/convert.h"

#include "app/claude/render.h"
#include "app/mrkdwn/mrkdwn.h"

#include <vector>

namespace mattermost {

namespace {

bool nameChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
           c == '_' || c == '-';
}

bool wordChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

// The token for "@word" / "~word" at the start of `rest` (the marker
// excluded), and how many bytes of it it used; "" when nothing matched.
// Mattermost lets a sentence's full stop or dash follow a name, so those
// come off the end until a name is known.
std::string mention(char marker, std::string_view rest, const Names &names, size_t *used) {
    size_t n = 0;
    while (n < rest.size() && nameChar(rest[n]))
        ++n;
    while (n > 0) {
        const std::string_view word = rest.substr(0, n);
        std::string            token;
        if (marker == '@') {
            if (word == "here")
                token = "<!here>";
            else if (word == "channel")
                token = "<!channel>";
            else if (word == "all")
                token = "<!everyone>";
            else if (names.userId)
                if (const std::string id = names.userId(word); !id.empty())
                    token = "<@" + id + ">";
        } else if (names.channel) {
            if (const std::string ch = names.channel(word); !ch.empty())
                token = "<#" + ch + ">";
        }
        if (!token.empty()) {
            *used = n;
            return token;
        }
        const char last = word.back();
        if (last != '.' && last != '-' && last != '_')
            break;
        --n;
    }
    return {};
}

} // namespace

std::string toMrkdwn(std::string_view markdown, const Names &names) {
    const std::string rendered = claude::renderMarkdown(markdown);
    std::string       out;
    out.reserve(rendered.size() + 16);
    bool         fence = false, span = false, token = false;
    const size_t n = rendered.size();
    for (size_t i = 0; i < n; ++i) {
        const char c = rendered[i];
        if (c == '`' && i + 2 < n && rendered[i + 1] == '`' && rendered[i + 2] == '`') {
            fence = !fence;
            out.append("```");
            i += 2;
            continue;
        }
        if (!fence && c == '`')
            span = !span;
        if (!fence && !span) {
            if (c == '<')
                token = true;
            else if (c == '>')
                token = false;
        }
        const bool                        plain  = !fence && !span && !token;
        // The renderer writes a lone '~' as "&#126;" (literal, not a strike).
        static constexpr std::string_view kTilde = "&#126;";
        if (plain && rendered.compare(i, kTilde.size(), kTilde) == 0 &&
            (i == 0 || !wordChar(rendered[i - 1]))) {
            size_t            used = 0;
            const std::string t =
                mention('~', std::string_view(rendered).substr(i + kTilde.size()), names, &used);
            if (!t.empty()) {
                out += t;
                i += kTilde.size() - 1 + used;
                continue;
            }
        }
        // (A raw '~' is a strikethrough mark: lone ones came as "&#126;".)
        if (plain && c == '@' && (i == 0 || !wordChar(rendered[i - 1]))) {
            size_t            used = 0;
            const std::string t =
                mention(c, std::string_view(rendered).substr(i + 1), names, &used);
            if (!t.empty()) {
                out += t;
                i += used;
                continue;
            }
        }
        out += c;
    }
    return out;
}

std::string toMarkdown(std::string_view mrkdwnText, const Names &names) {
    const mrkdwn::Rich rich = mrkdwn::parse(mrkdwnText);
    const std::string &text = rich.text;
    using K                 = mrkdwn::Kind;
    // Where each entity opens; replacing ones (mentions, emoji, bare links)
    // stand for their whole range, wrappers close where they end.
    std::vector<std::vector<const mrkdwn::Entity *>> opens(text.size() + 1);
    for (const mrkdwn::Entity &e : rich.entities)
        if (e.start <= text.size())
            opens[e.start].push_back(&e);
    std::string                         out;
    std::vector<const mrkdwn::Entity *> stack; // open wrappers, innermost last
    int                                 quote = 0;
    size_t                              i     = 0;
    while (i <= text.size()) {
        // Close what ends here, innermost first.
        while (!stack.empty() && stack.back()->end() <= i) {
            const mrkdwn::Entity &e = *stack.back();
            stack.pop_back();
            switch (e.kind) {
            case K::Bold:
                out += "**";
                break;
            case K::Italic:
                out += '_';
                break;
            case K::Strike:
                out += "~~";
                break;
            case K::Code:
                out += '`';
                break;
            case K::Pre:
                if (!out.empty() && out.back() != '\n')
                    out += '\n';
                out += "```";
                if (i < text.size() && text[i] != '\n') // text after it: a line of its own
                    out += '\n';
                break;
            case K::Link:
                if (text.compare(e.start, e.length, e.data) != 0)
                    out += "](" + e.data + ")";
                break;
            case K::Quote:
                --quote;
                break;
            default:
                break;
            }
        }
        if (i == text.size())
            break;
        bool replaced = false;
        for (const mrkdwn::Entity *e : opens[i]) {
            std::string token;
            switch (e->kind) {
            case K::User: {
                const std::string u = names.username ? names.username(e->data) : std::string();
                token               = u.empty() ? text.substr(e->start, e->length) : "@" + u;
                break;
            }
            case K::Channel: {
                const std::string s =
                    names.channelSlug ? names.channelSlug(e->data) : std::string();
                token = s.empty() ? text.substr(e->start, e->length) : "~" + s;
                break;
            }
            case K::Here:
                token = e->data.empty() || e->data == "here" ? "@here" : "@all";
                break;
            case K::ChannelCmd:
                token = "@channel";
                break;
            case K::Usergroup:
            case K::Emoji:
            case K::MessageLink:
                token = text.substr(e->start, e->length);
                break;
            case K::Link:
                if (text.compare(e->start, e->length, e->data) == 0) {
                    token = e->data;
                    break;
                }
                out += '[';
                stack.push_back(e);
                continue;
            case K::Bold:
                out += "**";
                stack.push_back(e);
                continue;
            case K::Italic:
                out += '_';
                stack.push_back(e);
                continue;
            case K::Strike:
                out += "~~";
                stack.push_back(e);
                continue;
            case K::Code:
                out += '`';
                stack.push_back(e);
                continue;
            case K::Pre:
                if (!out.empty() && out.back() != '\n')
                    out += '\n';
                out += "```";
                if (e->start >= text.size() || text[e->start] != '\n')
                    out += '\n';
                stack.push_back(e);
                continue;
            case K::Quote:
                if (!out.empty() && out.back() != '\n') // the parser keeps no newline before it
                    out += '\n';
                out += "> ";
                ++quote;
                stack.push_back(e);
                continue;
            case K::Underline:
                stack.push_back(e);
                continue;
            }
            out += token;
            i        = e->end();
            replaced = true;
            break;
        }
        if (replaced)
            continue;
        const char c = text[i++];
        out += c;
        if (c == '\n' && quote > 0)
            out += "> ";
    }
    // A quote's range takes its line break along: an empty quoted line, or a
    // break the message didn't end with, goes.
    if (out.size() >= 3 && out.compare(out.size() - 3, 3, "\n> ") == 0)
        out.resize(out.size() - 3);
    if (!out.empty() && out.back() == '\n' && (mrkdwnText.empty() || mrkdwnText.back() != '\n'))
        out.pop_back();
    return out;
}

} // namespace mattermost
