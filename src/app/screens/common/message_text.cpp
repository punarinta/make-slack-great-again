#include "screens/common/message_text.h"

#include "app/mrkdwn/emoji.h"
#include "app/mrkdwn/link_labels.h"
#include "base/file.h"
#include "base/i18n.h"
#include "base/str.h"
#include "plat/plat.h"
#include "ui/textedit.h"

#include <algorithm>
#include <vector>

namespace screens {

std::string userMentionText(const model::Store &store, model::UserRef u) {
    // The display name in either Names mode, as in Slack.
    if (u != model::kNoUser && !store.user(u).mentionLabel().empty())
        return "@" + std::string(store.user(u).mentionLabel());
    return {};
}

std::string emojiText(std::string unicode, uint8_t skinTone) {
    return skinTone && !unicode.empty() ? emoji::applySkinTone(unicode, skinTone) : unicode;
}

std::string entityText(const model::Store &store, const mrkdwn::Entity &e, uint8_t skinTone) {
    switch (e.kind) {
    case mrkdwn::Kind::User:
        return userMentionText(store, store.findUser(e.data));
    case mrkdwn::Kind::Channel:
        if (const model::ConvRef c = store.findConversation(e.data);
            c != model::kNoConv && !store.conversation(c).name.empty())
            return "#" + store.conversation(c).name;
        else if (const std::string *n = store.channelName(e.data); n && !n->empty())
            return "#" + *n;
        break;
    case mrkdwn::Kind::Usergroup:
        // A user group mention: the live handle (else name).
        if (const model::Store::Usergroup *g = store.findUsergroup(e.data))
            return "@" + (g->handle.empty() ? g->name : g->handle);
        break;
    case mrkdwn::Kind::Emoji:
        return emojiText(store.emojiFor(e.data).unicode, skinTone);
    default:
        break;
    }
    return {};
}

void CopyText::append(std::string_view s, uint8_t format, std::string_view url) {
    uint16_t link = 0;
    if (!url.empty()) {
        if (links.empty() || links.back() != url)
            links.emplace_back(url);
        // The index has a byte; the few links past it stay words.
        link = links.size() <= 255 ? uint16_t(links.size() << 8) : uint16_t(0);
    }
    text += s;
    fmt.resize(text.size(), uint16_t(link | format));
}

bool CopyText::formatted(size_t from, size_t to) const {
    for (size_t i = from; i < std::min(to, fmt.size()); ++i)
        if (fmt[i])
            return true;
    return false;
}

std::string CopyText::html(size_t from, size_t to) const {
    to = std::min(to, text.size());
    return from < to ? ui::rich::toHtml(
                           std::string_view(text).substr(from, to - from), fmt.data() + from, links
                       )
                     : std::string();
}

std::string copiedUrl(mrkdwn::Kind kind, const std::string &data) {
    std::string url = kind == mrkdwn::Kind::Link ? data
                      : kind == mrkdwn::Kind::MessageLink
                          ? mrkdwn::messagePermalink(mrkdwn::refFromToken(data))
                          : std::string();
    for (const char *scheme : {"https://", "http://", "mailto:", "tel:"})
        if (str::startsWith(url, scheme))
            return url;
    return {};
}

void setClipboard(plat::App &app, std::string text, std::string html) {
    if (html.empty())
        return app.setClipboardText(std::move(text));
    // Without the charset some programs read it as Latin-1.
    app.setClipboard(
        {{"text/plain;charset=utf-8", std::move(text)},
         {"text/html", "<meta charset=\"utf-8\">" + std::move(html)}}
    );
}

CopyText copyText(const model::Store &store, std::string_view text, bool fullUrls) {
    const mrkdwn::Rich       r = mrkdwn::parse(text);
    std::vector<mrkdwn::Run> runs;
    mrkdwn::runs(r, 0, uint32_t(r.text.size()), runs);
    CopyText out;
    out.text.reserve(r.text.size());
    int last = -1; // the entity just written whole
    for (const mrkdwn::Run &run : runs) {
        const std::string_view slice =
            std::string_view(r.text).substr(run.start, run.end - run.start);
        const uint8_t f = uint8_t(
            (run.style & mrkdwn::StyleBold ? ui::TextEdit::Bold : 0) |
            (run.style & mrkdwn::StyleItalic ? ui::TextEdit::Italic : 0) |
            (run.style & mrkdwn::StyleStrike ? ui::TextEdit::Strike : 0) |
            (run.style & mrkdwn::StyleCode ? ui::TextEdit::Code : 0)
        );
        if (run.entity < 0) {
            out.append(slice, f);
            continue;
        }
        const mrkdwn::Entity &e = r.entities[size_t(run.entity)];
        const bool link = e.kind == mrkdwn::Kind::Link || e.kind == mrkdwn::Kind::MessageLink;
        const bool shortened =
            fullUrls && e.kind == mrkdwn::Kind::Link &&
            mrkdwn::isShortenedUrlLabel(std::string_view(r.text).substr(e.start, e.length), e.data);
        // A link's label is text like any other (a style change may split it
        // into runs); everything else, and a label swapped for its URL, is
        // written once, whole.
        if (link && !shortened) {
            out.append(slice, f, copiedUrl(e.kind, e.data));
            continue;
        }
        if (run.entity == last)
            continue;
        last = run.entity;
        if (shortened) {
            out.append(e.data, f, copiedUrl(e.kind, e.data));
            continue;
        }
        if (std::string to = entityText(store, e, run.skinTone); !to.empty()) {
            out.append(to, f);
            continue;
        }
        // Unresolved: its raw form (":name:", "@U0…"), with a merged
        // ":skin-tone-N:" after it.
        out.append(
            std::string_view(r.text).substr(e.start, std::max(e.end(), run.end) - e.start), f
        );
    }
    return out;
}

std::string plainText(const model::Store &store, std::string_view text, bool fullUrls) {
    return copyText(store, text, fullUrls).text;
}

std::vector<std::string>
attachmentTexts(const model::Store &store, const model::Attachment &a, bool fullUrls) {
    std::vector<std::string> parts;
    auto                     add = [&](std::string_view mrkdwn) {
        std::string t(str::trim(plainText(store, mrkdwn, fullUrls)));
        if (!t.empty())
            parts.push_back(std::move(t));
    };
    add(a.pretext);
    add(a.title);
    add(a.text);
    for (const model::AttachmentField &f : a.fields)
        add(str::concat({f.title, ": ", f.value}));
    for (const model::Block &b : a.blocks)
        add(b.text);
    return parts;
}

std::string firstLink(std::string_view text) {
    const mrkdwn::Rich r = mrkdwn::parse(text);
    for (const mrkdwn::Entity &e : r.entities) {
        if (e.kind == mrkdwn::Kind::Link && !e.data.empty())
            return e.data;
        // A link to another message is a link too: its entity holds the ref,
        // so rebuild the permalink the user sees.
        if (e.kind == mrkdwn::Kind::MessageLink)
            if (std::string url = mrkdwn::messagePermalink(mrkdwn::refFromToken(e.data));
                !url.empty())
                return url;
    }
    return {};
}

std::string fileUrl(const std::string &path) {
    return path.find("://") != std::string::npos ? path : file::toFileUrl(path);
}

std::string repliesText(int64_t n) {
    return n == 1 ? std::string(i18n::tr("1 reply"))
                  : i18n::arg(i18n::tr("%1 replies"), str::number(n));
}

} // namespace screens
