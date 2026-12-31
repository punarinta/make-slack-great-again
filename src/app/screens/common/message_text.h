// A message's mrkdwn as plain text, resolved through a Store: the one place
// that turns mentions, channels, user groups and emoji into what the user
// reads. The rich renderer (messages/rich) styles the same results; the
// notification text, the stand-in, search and saved previews use plainText.
#pragma once

#include "app/model/store.h"
#include "app/mrkdwn/mrkdwn.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace plat {
class App;
}

namespace screens {

// What entity `e` reads as: "@name" for a known user, "#name" for a channel
// the Store can name, "@handle" (else "@name") for a user group, the emoji's
// glyph (with skinTone 1-5 applied). "" when there is nothing better than the
// parser's own text, or for any other kind.
std::string entityText(const model::Store &store, const mrkdwn::Entity &e, uint8_t skinTone = 0);
// The same for an entity already looked up: a user mention of `u`, an emoji
// whose glyph is `unicode` ("" = none).
std::string userMentionText(const model::Store &store, model::UserRef u);
std::string emojiText(std::string unicode, uint8_t skinTone);

// A message's text as the user reads it (notifications, copy text, search,
// previews): markup stripped, every entity entityText can resolve swapped in
// (emoji with their skin tone). fullUrls: a link label Slack shortened
// ("host/…/…") is its full URL instead ("Copy message"). Reads the Store
// only — never asks the backend for anything — so it suits a Store that
// isn't the one on screen (a background workspace's notification).
std::string plainText(const model::Store &store, std::string_view mrkdwn, bool fullUrls = false);

// Text to copy with what plain text loses: where the links go, and bold,
// italic, struck and code. One uint16 per byte, as ui::rich::toHtml takes it.
struct CopyText {
    std::string              text;
    std::vector<uint16_t>    fmt;
    std::vector<std::string> links;

    void        append(std::string_view s, uint8_t format = 0, std::string_view url = {});
    // The bytes [from, to) as HTML; "" when plain text says it all.
    std::string html(size_t from = 0, size_t to = SIZE_MAX) const;
    bool        formatted(size_t from = 0, size_t to = SIZE_MAX) const;
};
// plainText(…, true) that way ("Copy message").
CopyText    copyText(const model::Store &store, std::string_view mrkdwn, bool fullUrls = true);
// Where a link goes, for a page someone else opens: "" for one of msga's own
// or a scheme that has no place there.
std::string copiedUrl(mrkdwn::Kind kind, const std::string &data);
// Both on the clipboard: programs that take formatted text get the links.
void        setClipboard(plat::App &app, std::string text, std::string html);

// What an attachment says, a part each and none empty: its pretext, title,
// text, fields ("title: value") and blocks, through plainText.
std::vector<std::string>
attachmentTexts(const model::Store &store, const model::Attachment &a, bool fullUrls = false);

// The first URL the message links to: a Link's URL, or a MessageLink's
// permalink (the app's own thread links have none and are skipped). "" when
// there is none. The forward dialog's "Copy link" uses it.
std::string firstLink(std::string_view mrkdwn);

// "1 reply", "%1 replies": a thread's reply count in words.
std::string repliesText(int64_t n);

// A local path as a file:// URL; a URL (it has "://") is returned as is.
std::string fileUrl(const std::string &pathOrUrl);

} // namespace screens
