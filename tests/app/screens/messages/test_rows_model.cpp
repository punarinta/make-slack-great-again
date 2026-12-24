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

TEST("rows_model: sentUsing takes only an app's exact line at the very end") {
    model::Store s;
    User         app, mira;
    app.id = "UAPP", app.displayName = "Claude", app.bot = true;
    mira.id = "UMIRA", mira.displayName = "Mira";
    const UserRef a = s.addUser(app);
    s.addUser(mira);
    const SentUsing r = sentUsing(s, "One\nTwo \n\n*Sent using* <@UAPP>");
    CHECK(r.app == a);
    CHECK(r.keep == 7); // "One\nTwo"
    for (const char *no :
         {"One\n*Sent using* <@UMIRA>",     // a person
          "One\n*Sent using* <@UGONE>",     // unknown
          "One\n*Sent using* <@UAPP> ",     // not the end
          "One\n*Sent using* <@UAPP>\nTwo", // nor here
          "One *Sent using* <@UAPP>",       // no line of its own
          "One\nSent using <@UAPP>",
          "One\n*Sent using* <@UAPP> <@UAPP>",
          "One\n*Sent using* Claude",
          ""})
        CHECK(sentUsing(s, no).app == kNoUser);

    Message m;
    m.text = "*Sent using* <@UAPP>"; // nothing else to show: it stays
    CHECK(sentUsing(s, m).app == kNoUser);
    m.text = "Table\n*Sent using* <@UAPP>";
    CHECK(sentUsing(s, m).app == a);
    Block line;
    line.text           = "*Sent using* <@UAPP>";
    m.extras().blocks   = {tableBlock(), line};
    const SentUsing own = sentUsing(s, m); // a block of its own
    CHECK(own.app == a && own.keep == 0);
    Message copy;
    CHECK(withoutSentUsing(s, m, copy).extra->blocks.size() == 1);
    m.extras().blocks = {line, tableBlock()};
    CHECK(sentUsing(s, m).app == kNoUser);
    m.extras().blocks.clear();
    m.text = line.text;
    m.extras().files.emplace_back(); // under it, a file
    CHECK(sentUsing(s, m).app == a);
}
