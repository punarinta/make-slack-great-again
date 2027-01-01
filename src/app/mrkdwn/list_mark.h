// Where a list item's text begins: the one reader of "- a", "2. b" lines.
// Which markers count differs from place to place (what people type, what a
// message from Slack holds, a canvas), so each caller names its own.
#pragma once

#include <cstdint>
#include <string_view>

namespace mrkdwn {

// The markers a caller takes besides "- " and "1. ".
enum ListMarks : uint8_t {
    kStarMark   = 1,   // "* a"
    kPlusMark   = 2,   // "+ a"
    kDotMark    = 4,   // "• a"
    kNestedMark = 8,   // "◦ a", "▪ a" (also "▪︎ a", the official client's fallback)
    kParenMark  = 16,  // "1) a"
    kLetterMark = 32,  // indented only: "b. a", "ii. a"
    kCheckMark  = 64,  // "- [ ] a", "- [x] a": the box is part of the marker
    kTabBlanks  = 128, // a tab counts as a blank, before the marker and after it
    // What compose() makes a list of.
    kTypedMarks = kStarMark | kPlusMark | kParenMark | kTabBlanks,
};

struct ListMark {
    uint32_t         indent = 0;  // bytes of blanks before the marker
    uint32_t         end    = 0;  // just past the marker and its one blank
    int              number = -1; // "12. " is 12 (up to nine digits); otherwise -1
    char             check  = 0;  // kCheckMark's box: ' ' or 'x'
    // kLetterMark's one to six, a word as well as a numeral: the caller's to tell.
    std::string_view letters;
    explicit         operator bool() const { return end != 0; }
};
// `marks`: ListMarks together. The item's text may be empty.
ListMark listMark(std::string_view line, unsigned marks);

// The line's indent in columns, a tab being four.
int indentCols(std::string_view line);

} // namespace mrkdwn
