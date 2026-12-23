// Row-building rules as pure functions, testable without a live
// MessageRow/ui::View. No ui:: dependency.
#pragma once

#include "app/model/store.h"

namespace screens {

// Nothing but image/table blocks draws without the colour bar.
bool onlyBlocks(const model::Attachment &a, model::Block::Kind kind);

// Slack's own connection for AI apps (its MCP server) posts as the person and
// ends the text with a line of its own, "*Sent using* <@app>". Rows show an
// icon for it.
struct SentUsing {
    model::UserRef app  = model::kNoUser; // the app's bot user; kNoUser: no such line
    size_t         keep = 0;              // the text before it (0: the line is all there is)
};
// Only that exact last line, mentioning a bot. Typed by hand it looks the
// same: nothing msga keeps of a message tells them apart.
SentUsing sentUsing(const model::Store &st, std::string_view text);
// The message's: in the last of its blocks where it is drawn from those (the
// line may be a block of its own). None when nothing else is left to show.
SentUsing sentUsing(const model::Store &st, const model::Message &m);
// The message as its row shows it: `m` itself, or `copy`, set to it without that line.
const model::Message &
withoutSentUsing(const model::Store &st, const model::Message &m, model::Message &copy);

} // namespace screens
