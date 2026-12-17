#include "app/screens/messages/rows_model.h"
#include "support/test.h"

using namespace model;
using namespace screens;

namespace {

Block imageBlock(const char *url = "http://example.com/x.gif") {
    Block b;
    b.kind  = Block::Kind::Image;
    b.image = url;
    return b;
}

Block tableBlock() {
    Block b;
    b.kind = Block::Kind::Table;
    return b;
}

Block textBlock() {
    Block b;
    b.kind = Block::Kind::Text;
    b.text = "hello";
    return b;
}

Block dividerBlock() {
    Block b;
    b.kind = Block::Kind::Divider;
    return b;
}

} // namespace

TEST("rows_model: onlyBlocks is true for an attachment of only image blocks with content") {
    Attachment a;
    a.blocks = {imageBlock()};
    CHECK(onlyBlocks(a, Block::Kind::Image));
}

TEST("rows_model: onlyBlocks is true for an attachment of only table blocks") {
    Attachment a;
    a.blocks = {tableBlock()};
    CHECK(onlyBlocks(a, Block::Kind::Table));
}

TEST("rows_model: onlyBlocks is false when a text block is present") {
    Attachment a;
    a.blocks = {imageBlock(), textBlock()};
    CHECK_FALSE(onlyBlocks(a, Block::Kind::Image));
}

TEST("rows_model: onlyBlocks is false when a Divider block is present") {
    Attachment a;
    a.blocks = {imageBlock(), dividerBlock()};
    CHECK_FALSE(onlyBlocks(a, Block::Kind::Image));
}

TEST("rows_model: onlyBlocks is false when pretext is set") {
    Attachment a;
    a.blocks  = {imageBlock()};
    a.pretext = "pre";
    CHECK_FALSE(onlyBlocks(a, Block::Kind::Image));
}

TEST("rows_model: onlyBlocks is false when author is set") {
    Attachment a;
    a.blocks = {imageBlock()};
    a.author = "someone";
    CHECK_FALSE(onlyBlocks(a, Block::Kind::Image));
}

TEST("rows_model: onlyBlocks is false when title is set") {
    Attachment a;
    a.blocks = {imageBlock()};
    a.title  = "title";
    CHECK_FALSE(onlyBlocks(a, Block::Kind::Image));
}

TEST("rows_model: onlyBlocks is false when text is set") {
    Attachment a;
    a.blocks = {imageBlock()};
    a.text   = "text";
    CHECK_FALSE(onlyBlocks(a, Block::Kind::Image));
}

TEST("rows_model: onlyBlocks is false when fields are set") {
    Attachment a;
    a.blocks = {imageBlock()};
    a.fields = {AttachmentField{}};
    CHECK_FALSE(onlyBlocks(a, Block::Kind::Image));
}

TEST("rows_model: onlyBlocks is false when footer is set") {
    Attachment a;
    a.blocks = {imageBlock()};
    a.footer = "footer";
    CHECK_FALSE(onlyBlocks(a, Block::Kind::Image));
}

TEST("rows_model: onlyBlocks is false when image is set") {
    Attachment a;
    a.blocks = {imageBlock()};
    a.image  = "http://example.com/other.png";
    CHECK_FALSE(onlyBlocks(a, Block::Kind::Image));
}

TEST("rows_model: onlyBlocks is false for an attachment with no blocks at all") {
    Attachment a;
    CHECK_FALSE(onlyBlocks(a, Block::Kind::Image));
}
