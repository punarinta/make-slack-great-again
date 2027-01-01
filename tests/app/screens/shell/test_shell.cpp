// Shell behaviour on plat's headless backend: the sidebar follows the Store,
// the composer's mrkdwn round-trips through the parser, drafts survive every
// leave path, the quick switcher filters, the first load waits for the
// conversations, and URL avatars fill in when they land.
#include "app/fake/fake_backend.h"
#include "app/i18n/languages.h"
#include "app/llm/service.h"
#include "support/fake_llm_server.h"
#include "app/llm/voice_input.h"
#include "app/model/jobs.h"
#ifdef MSGA_SELF_UPDATE
#include "app/update/updater.h"
#endif
#include "net/net.h"
#include "app/mrkdwn/mrkdwn.h"
#include "app/mrkdwn/markdown.h"
#include "support/test.h"
#include "base/file.h"
#include "base/time.h"
#include "base/utf8.h"
#include "gfx/icons_generated.h"
#include "plat/audio.h"
#include "plat/testing.h"
#include "base/json.h"
#include "base/str.h"
#include "screens/common/file_dialogs.h"
#include "screens/common/remote_images.h"
#include "screens/shell/pick_field.h"
#include "screens/shell/channel_details.h"
#include "screens/shell/channel_dialogs.h"
#include "screens/shell/composer.h"
#include "screens/shell/context_menus.h"
#include "screens/shell/files_page.h"
#include "screens/shell/header.h"
#include "screens/shell/huddle_banner.h"
#include "screens/shell/message_search.h"
#include "screens/shell/saved_page.h"
#include "screens/shell/sidebar_footer.h"
#include "screens/shell/profile_card.h"
#include "screens/shell/shell_dialogs.h"
#include "ui/controls.h"
#include "screens/shell/quick_switcher.h"
#include "screens/shell/shortcuts.h"
#include "screens/shell/slack_deep_link.h"
#include "screens/shell/shell.h"
#include "screens/settings/settings_dialog.h"
#include "screens/shell/threads_page.h"
#include "screens/shell/activity_page.h"
#include "screens/shell/nav_chrome.h"
#include "screens/shell/voice_strip.h"

#ifdef MSGA_HAVE_MESSAGES
#include "app/screens/messages/image_cache.h"
#include "app/screens/messages/message_list.h"
#include "app/screens/messages/rich.h"
#include "app/screens/messages/thread_panel.h"
#endif

#include <algorithm>
#include <cmath>
#include "prim/fn.h"
#include <memory>
#include <optional>
#include <set>
#include <unistd.h>

using namespace model;
using ui::TextEdit;

namespace {

ui::App &app() {
    static std::unique_ptr<ui::App> a = [] {
        std::string err;
        auto        p = ui::App::create(&err);
        if (!p)
            std::fprintf(stderr, "ui::App::create: %s\n", err.c_str());
        return p;
    }();
    return *a;
}

void pump(int n = 10) {
    for (int i = 0; i < n; ++i)
        app().pump(2);
}

#ifdef MSGA_HAVE_MESSAGES
bool showsJump(screens::MessageList &list, Ts ts) {
    if (!list.visible() || !list.flashing(ts))
        return false;
    for (int i = std::max(0, list.list().firstVisible());
         i <= list.list().lastVisible() && size_t(i) < list.items().size();
         ++i) {
        const auto &item = list.items()[size_t(i)];
        using Kind       = screens::MessageList::ItemKind;
        if (item.ts == ts && (item.kind == Kind::Message || item.kind == Kind::System))
            return true;
    }
    return false;
}
#endif

// A whole shell over the test fixture, loaded synchronously.
struct Harness {
    Store             store;
    fake::FakeBackend backend{store, app().platform()};
#ifdef MSGA_HAVE_MESSAGES
    screens::ImageCache images{app().platform()};
    screens::Context    ctx{app(), store, backend, images, {}, {}, {}, {}, {}};
#else
    alignas(16) char noCache[16]{}; // nothing uses the cache without the messages screens
    screens::Context ctx{
        app(), store, backend, *reinterpret_cast<screens::ImageCache *>(noCache), {}, {}, {}, {}, {}
    };
#endif
    shell::Settings               settings;
    std::unique_ptr<ui::Window>   win;
    std::unique_ptr<shell::Shell> sh;

    // ai: the LLM layer the shell's composers see from the start (main's).
    explicit Harness(llm::Service *ai = nullptr) {
        ctx.ai = ai;
        backend.setFixture(MSGA_TEST_ASSETS, base::fromLocal(2026, 9, 21, 16, 0));
        bool done = false;
        backend.connect([&](bool ok, const std::string &) { done = ok; });
        for (int i = 0; i < 200 && !done; ++i)
            app().pump(5);
        plat::WindowDesc d;
        d.size        = {1200, 800};
        d.decorations = plat::Decorations::Custom;
        win           = std::make_unique<ui::Window>(d);
        sh            = std::make_unique<shell::Shell>(ctx, *win, settings, std::string());
        sh->open(store.findConversation("C0DESIGN"));
        pump();
    }
    ConvRef conv(const char *id) const { return store.findConversation(id); }
};

std::vector<TextEdit::Run> run(uint32_t a, uint32_t b, uint8_t f, std::string_view link = {}) {
    return {TextEdit::Run{a, b, f, link}};
}

} // namespace

// ── mrkdwn serialiser ───────────────────────────────────────────────────────

TEST("composer: runs serialise to mrkdwn the parser reads back") {
    const std::string          text = "bold and italic code link";
    std::vector<TextEdit::Run> runs = {
        {0, 4, TextEdit::Bold, {}},
        {4, 9, 0, {}},
        {9, 15, TextEdit::Italic, {}},
        {15, 16, 0, {}},
        {16, 20, TextEdit::Code, {}},
        {20, 21, 0, {}},
        {21, 25, 0, "https://example.com/a?b=1&c=2"},
    };
    const std::string m = shell::toMrkdwn(text, runs);
    CHECK_STR(m, "*bold* and _italic_ `code` <https://example.com/a?b=1&c=2|link>");
    const auto r = mrkdwn::parse(m);
    CHECK_STR(r.text, text);
    REQUIRE(r.entities.size() == 4);
    CHECK(r.entities[0].kind == mrkdwn::Kind::Bold);
    CHECK(r.entities[1].kind == mrkdwn::Kind::Italic);
    CHECK(r.entities[2].kind == mrkdwn::Kind::Code);
    CHECK(r.entities[3].kind == mrkdwn::Kind::Link);
    CHECK_STR(r.entities[3].data, "https://example.com/a?b=1&c=2");
}

TEST("composer: marks hug words, nest across runs and stop at line breaks") {
    // Trailing/leading blanks move outside the marks.
    CHECK_STR(shell::toMrkdwn(" hi  there", run(0, 10, TextEdit::Bold)), " *hi  there*");
    // Bold over "a b", bold+italic over "b": no "*a **b*" collision. (Inside
    // one word "_" can't open — Slack's rule, so we don't test "ab".)
    std::vector<TextEdit::Run> nested = {
        {0, 2, TextEdit::Bold, {}}, {2, 3, TextEdit::Bold | TextEdit::Italic, {}}
    };
    const std::string m = shell::toMrkdwn("a b", nested);
    CHECK_STR(m, "*a _b_*");
    CHECK(mrkdwn::parse(m).entities.size() == 2);
    // A mark never spans a newline.
    CHECK_STR(shell::toMrkdwn("one\ntwo", run(0, 7, TextEdit::Strike)), "~one~\n~two~");
    // & < > go out bare (Slack escapes them itself), a typed "> " stays a
    // quote, and a URL that is its own label.
    CHECK_STR(shell::toMrkdwn("a < b & c > d", {}), "a < b & c > d");
    CHECK_STR(mrkdwn::compose(shell::toMrkdwn("> quoted\nplain", {})).mrkdwn, "> quoted\nplain");
    CHECK_STR(shell::toMrkdwn("a>b", run(0, 3, 0, "https://x.test")), "<https://x.test|a&gt;b>");
    CHECK_STR(
        shell::toMrkdwn("https://x.test", run(0, 14, 0, "https://x.test")), "<https://x.test>"
    );
    // Code keeps its inner spaces and takes no other marks inside it.
    CHECK_STR(shell::toMrkdwn("x y", run(0, 3, TextEdit::Code | TextEdit::Bold)), "*`x y`*");
    // Round trip through the parser for all of it.
    const auto r = mrkdwn::parse(shell::toMrkdwn("one\ntwo", run(0, 7, TextEdit::Strike)));
    CHECK_STR(r.text, "one\ntwo");
    CHECK(r.entities.size() == 2);
}

TEST("composer: a TextEdit's formatting survives the trip") {
    Harness h;
    auto   &edit = h.sh->composer().edit();
    edit.insertHtml("<b>Ship</b> it <i>today</i>, see <a href=\"https://x.test/p\">the plan</a>");
    const std::string m = h.sh->composer().mrkdwn();
    CHECK_STR(m, "*Ship* it _today_, see <https://x.test/p|the plan>");
    const auto r = mrkdwn::parse(m);
    CHECK_STR(r.text, "Ship it today, see the plan");
}

// ── Links in the composer ───────────────────────────────────────────────────

namespace {

// The URL of the link covering `offset`; empty when it is in none.
std::string linkAt(const TextEdit &edit, uint32_t offset) {
    for (const TextEdit::Run &r : edit.runs())
        if (!r.link.empty() && offset >= r.start && offset < r.end)
            return std::string(r.link);
    return {};
}

// Every view whose accessible name has `needle` in it, depth first.
void findNamed(ui::View *v, std::string_view needle, std::vector<ui::View *> *out) {
    if (v->accessibleName().find(needle) != std::string::npos)
        out->push_back(v);
    for (size_t i = 0; i < v->childCount(); ++i)
        findNamed(v->child(i), needle, out);
}

// The text inputs under v, in tree order (a popup's fields). A TextField owns
// one and is one itself: the leaf is the TextEdit.
void findTextEdits(ui::View *v, std::vector<TextEdit *> *out) {
    if (v->role() == ui::Role::TextInput && v->childCount() == 0)
        out->push_back(static_cast<TextEdit *>(v));
    for (size_t i = 0; i < v->childCount(); ++i)
        findTextEdits(v->child(i), out);
}

// The one button `name` names; null when there is none or several.
ui::Button *namedButton(ui::View *v, std::string_view name) {
    std::vector<ui::View *> found;
    findNamed(v, name, &found);
    return found.size() == 1 ? static_cast<ui::Button *>(found[0]) : nullptr;
}

// The window point in the middle of the caret's line at `offset`.
plat::Point pointAt(TextEdit &edit, uint32_t offset) {
    edit.setSelection(offset, offset);
    const ui::RectF  r = edit.caretRect();
    const ui::PointF w = edit.mapToWindow({r.x + 2, r.y + r.h / 2});
    return {w.x, w.y};
}

} // namespace

TEST("composer: a typed URL is a link once its word ends") {
    Harness h;
    auto   &edit = h.sh->composer().edit();
    pump();
    edit.insertText("see https://x.test/p");
    // The word the caret is in is still being typed: no link yet.
    CHECK(linkAt(edit, 6).empty());
    edit.insertText(" now"); // the space ends it
    CHECK_STR(linkAt(edit, 6), "https://x.test/p");
    CHECK(linkAt(edit, 0).empty());
    CHECK_STR(h.sh->composer().mrkdwn(), "see <https://x.test/p> now");
    // Undo takes the link back with the word it came with, redo brings both.
    edit.undo();
    CHECK(linkAt(edit, 6).empty());
    edit.redo();
    CHECK_STR(linkAt(edit, 6), "https://x.test/p");
}

TEST("composer: a URL typed a key at a time is linked whole") {
    Harness h;
    auto   &edit = h.sh->composer().edit();
    pump();
    // Its "." ends "https://x" as a URL for a moment (trailing punctuation),
    // but not the word: nothing is linked until the word ends.
    for (const char c : std::string_view("see https://x.test/p"))
        edit.insertText(std::string(1, c));
    CHECK(linkAt(edit, 6).empty());
    edit.insertText(" now");
    CHECK_STR(linkAt(edit, 6), "https://x.test/p");
    CHECK_STR(h.sh->composer().mrkdwn(), "see <https://x.test/p> now");
}

TEST("composer: a pasted URL is a link at once") {
    Harness h;
    auto   &edit = h.sh->composer().edit();
    edit.focus();
    pump();
    app().platform().setClipboardText("https://x.test/p");
    plat::TestHooks *hooks = app().platform().testHooks();
    const uint32_t   pm    = plat::primaryMod();
    auto             hold  = [&](bool down) {
        if (pm & plat::ModCtrl)
            hooks->injectKey(h.win->native(), plat::Key::ControlLeft, down);
        if (pm & plat::ModSuper)
            hooks->injectKey(h.win->native(), plat::Key::SuperLeft, down);
    };
    hold(true);
    hooks->injectKey(h.win->native(), plat::Key::V, true);
    hooks->injectKey(h.win->native(), plat::Key::V, false);
    hold(false);
    pump();
    CHECK_STR(edit.text(), "https://x.test/p");
    // Pasted, it is a link even though the caret is still in its word.
    CHECK_STR(linkAt(edit, 3), "https://x.test/p");
}

TEST("composer: the Link button makes a link, not a token") {
    Harness h;
    auto   &edit = h.sh->composer().edit();
    edit.focus();
    edit.insertText("see the docs");
    edit.setSelection(4, 12); // "the docs"
    pump();
    h.sh->composer().openLinkPopup();
    pump();
    ui::Popup *popup = h.win->topPopup();
    REQUIRE(popup != nullptr);
    std::vector<TextEdit *> fields;
    findTextEdits(popup, &fields);
    REQUIRE(fields.size() == 2);              // URL, then Display text
    CHECK_STR(fields[1]->text(), "the docs"); // the selection is the label
    fields[0]->setText("https://x.test/docs");
    ui::Button *insert = namedButton(popup, "Insert");
    REQUIRE(insert != nullptr);
    insert->onClick();
    pump();
    // The label, as a link — never "<url|label>" as literal text.
    CHECK_STR(edit.text(), "see the docs");
    CHECK_STR(linkAt(edit, 4), "https://x.test/docs");
    CHECK_STR(h.sh->composer().mrkdwn(), "see <https://x.test/docs|the docs>");
    CHECK(edit.caret() == edit.text().size());
}

TEST("composer: a chip on a link unlinks it, keeping the text") {
    Harness h;
    auto   &edit = h.sh->composer().edit();
    edit.focus();
    edit.insertText("see https://x.test/p now");
    pump();
    REQUIRE(linkAt(edit, 6) == "https://x.test/p");
    REQUIRE(app().platform().testHooks()->injectPointerMove(h.win->native(), pointAt(edit, 8)));
    pump();
    shell::LinkChip *chip = h.sh->composer().linkChip();
    REQUIRE(chip != nullptr);
    // Onto the chip itself: it stays (the pointer moving off the link has to
    // cross the gap between them), and a click on Unlink lands.
    ui::Button *unlink = namedButton(chip, "Unlink");
    REQUIRE(unlink != nullptr);
    const ui::RectF  r     = unlink->windowRect();
    plat::TestHooks *hooks = app().platform().testHooks();
    hooks->injectPointerMove(h.win->native(), {r.x + r.w / 2, r.y + r.h / 2});
    pump(20);
    CHECK(h.sh->composer().linkChip() == chip);
    hooks->injectButton(h.win->native(), plat::Button::Left, true);
    hooks->injectButton(h.win->native(), plat::Button::Left, false);
    pump();
    CHECK(h.sh->composer().linkChip() == nullptr);
    CHECK(linkAt(edit, 6).empty());
    CHECK_STR(edit.text(), "see https://x.test/p now");
    // Off the link (no pointer on it any more) nothing comes back.
    pump();
    CHECK(h.sh->composer().linkChip() == nullptr);
    // Nor does typing on: an unlinked URL is not linked again.
    edit.setSelection(24, 24);
    edit.insertText(" more");
    CHECK(linkAt(edit, 6).empty());
    CHECK_STR(h.sh->composer().mrkdwn(), "see https://x.test/p now more");
}

TEST("composer: the chip's Edit changes a link's URL, keeping its label") {
    Harness h;
    auto   &edit = h.sh->composer().edit();
    edit.focus();
    edit.insertText("see the docs");
    edit.setSelection(4, 12);
    edit.setLink("https://x.test/docs");
    pump();
    REQUIRE(app().platform().testHooks()->injectPointerMove(h.win->native(), pointAt(edit, 5)));
    pump();
    shell::LinkChip *chip = h.sh->composer().linkChip();
    REQUIRE(chip != nullptr);
    ui::Button *editBtn = namedButton(chip, "Edit");
    REQUIRE(editBtn != nullptr);
    editBtn->onClick(); // closes the chip, opens the popup
    pump();
    CHECK(h.sh->composer().linkChip() == nullptr);
    ui::Popup *popup = h.win->topPopup();
    REQUIRE(popup != nullptr);
    std::vector<TextEdit *> fields;
    findTextEdits(popup, &fields);
    REQUIRE(fields.size() == 2);
    CHECK_STR(fields[0]->text(), "https://x.test/docs"); // the URL, to replace
    CHECK_STR(fields[1]->text(), "the docs");
    fields[0]->setText("https://y.test/plan");
    ui::Button *insert = namedButton(popup, "Insert");
    REQUIRE(insert != nullptr);
    insert->onClick();
    pump();
    CHECK_STR(edit.text(), "see the docs");
    CHECK_STR(linkAt(edit, 4), "https://y.test/plan");
    CHECK_STR(h.sh->composer().mrkdwn(), "see <https://y.test/plan|the docs>");
}

TEST("composer: a linked URL edited inside links what it now says") {
    Harness h;
    auto   &edit = h.sh->composer().edit();
    edit.focus();
    edit.insertText("see https://x.test/p now");
    pump();
    REQUIRE(linkAt(edit, 6) == "https://x.test/p");
    edit.setSelection(19, 19); // typed into: before the "p"
    edit.insertText("q");
    edit.setSelection(25, 25); // the caret leaves it
    CHECK_STR(h.sh->composer().mrkdwn(), "see <https://x.test/qp> now");
    edit.setSelection(19, 20); // a letter taken out
    edit.insertText("");
    edit.setSelection(24, 24);
    CHECK_STR(h.sh->composer().mrkdwn(), "see <https://x.test/p> now");
}

TEST("composer: the caret leaving a typed URL links it, keeping the selection") {
    Harness h;
    auto   &edit = h.sh->composer().edit();
    edit.focus();
    edit.insertText("see https://x.test/p");
    CHECK(linkAt(edit, 6).empty());
    edit.setSelection(3, 0); // Shift+Home, say
    CHECK_STR(linkAt(edit, 6), "https://x.test/p");
    CHECK(edit.anchor() == 3);
    CHECK(edit.caret() == 0);
}

TEST("composer: a typed URL with a '|' in it stays text") {
    Harness h;
    auto   &edit = h.sh->composer().edit();
    edit.focus();
    // As a link it would go out as <https://x.test/a|b>: a link labelled "b".
    edit.insertText("a https://x.test/a|b now");
    CHECK(linkAt(edit, 4).empty());
    CHECK_STR(h.sh->composer().mrkdwn(), "a https://x.test/a|b now");
}

TEST("composer: the chip's Edit on a bare link shows the new URL") {
    Harness h;
    auto   &edit = h.sh->composer().edit();
    edit.focus();
    edit.insertText("see https://x.test/p now");
    pump();
    REQUIRE(app().platform().testHooks()->injectPointerMove(h.win->native(), pointAt(edit, 8)));
    pump();
    shell::LinkChip *chip = h.sh->composer().linkChip();
    REQUIRE(chip != nullptr);
    ui::Button *editBtn = namedButton(chip, "Edit");
    REQUIRE(editBtn != nullptr);
    editBtn->onClick();
    pump();
    ui::Popup *popup = h.win->topPopup();
    REQUIRE(popup != nullptr);
    std::vector<TextEdit *> fields;
    findTextEdits(popup, &fields);
    REQUIRE(fields.size() == 2);
    CHECK_STR(fields[1]->text(), "https://x.test/p"); // the text is the URL
    fields[0]->setText("https://y.test/q");
    ui::Button *insert = namedButton(popup, "Insert");
    REQUIRE(insert != nullptr);
    insert->onClick();
    pump();
    // The text was the old URL and left alone: it becomes the new one.
    CHECK_STR(edit.text(), "see https://y.test/q now");
    CHECK_STR(h.sh->composer().mrkdwn(), "see <https://y.test/q> now");
}

// ── Sidebar ─────────────────────────────────────────────────────────────────

TEST("sidebar: unread is bold with a badge, and markRead clears it") {
    Harness       h;
    const ConvRef eng = h.conv("C0ENG"), rel = h.conv("C0RELEASES"), mira = h.conv("D0MIRA");
    auto          s = h.sh->sidebar().rowState(eng);
    REQUIRE(s.exists);
    CHECK(s.bold);
    CHECK(s.badge == 1); // one mention
    s = h.sh->sidebar().rowState(rel);
    CHECK(s.bold);
    CHECK(s.dot); // unread, no mention: a dot
    CHECK(s.badge == 0);
    CHECK(h.sh->sidebar().rowState(mira).badge == 2); // DMs count every unread message
    CHECK(h.sh->sidebar().rowState(h.conv("C0DESIGN")).selected);
    CHECK_FALSE(h.sh->sidebar().rowState(h.conv("C0GENERAL")).bold);
    CHECK(h.sh->sidebar().attentionCount() == 3);

    h.backend.markRead(eng, h.store.conversation(eng).latest);
    pump();
    s = h.sh->sidebar().rowState(eng);
    CHECK_FALSE(s.bold);
    CHECK(s.badge == 0);
    CHECK(h.sh->sidebar().attentionCount() == 2);

    // Opening a conversation reads it (the message list does once its newest
    // message is on screen: give it frames).
    h.sh->open(mira);
    for (int i = 0; i < 100 && h.store.conversation(mira).unread; ++i)
        app().pump(5);
    CHECK(h.sh->sidebar().rowState(mira).badge == 0);
    CHECK(h.sh->sidebar().rowState(mira).selected);

    // A message from someone else lights it up again.
    h.backend.postAs(eng, h.store.findUser("U0LENA"), "hey <@U0ALEX>");
    pump();
    s = h.sh->sidebar().rowState(eng);
    CHECK(s.bold);
    CHECK(s.badge == 1);
}

TEST("sidebar: the open chat isn't read while the window is in the background") {
    Harness       h;
    const ConvRef mira = h.conv("D0MIRA");
    h.sh->open(mira);
    for (int i = 0; i < 100 && h.store.conversation(mira).unread; ++i)
        app().pump(5);
    REQUIRE(h.store.conversation(mira).unread == 0);
    auto focus = [&](bool in) {
        plat::Event e;
        e.type   = in ? plat::EventType::FocusIn : plat::EventType::FocusOut;
        e.window = &h.win->native();
        h.win->handle(e);
    };
    // Nothing is being read while the window is inactive: it builds up unreads.
    focus(false);
    h.backend.postAs(mira, h.store.conversation(mira).dmUser, "still there?");
    for (int i = 0; i < 60; ++i) // well past the list's edge check
        app().pump(5);
    CHECK(h.store.conversation(mira).unread == 1);
    CHECK(h.sh->sidebar().rowState(mira).badge == 1);
    // Back in front: read.
    focus(true);
    for (int i = 0; i < 100 && h.store.conversation(mira).unread; ++i)
        app().pump(5);
    CHECK(h.store.conversation(mira).unread == 0);
    CHECK(h.store.conversation(mira).lastRead == h.store.conversation(mira).messages.back().ts);
    // Focused: a new message is read as it lands.
    h.backend.postAs(mira, h.store.conversation(mira).dmUser, "ok");
    for (int i = 0; i < 100 && h.store.conversation(mira).unread; ++i)
        app().pump(5);
    CHECK(h.store.conversation(mira).unread == 0);
}

TEST("window: hidden to the tray or minimised, the backend polls as hidden; shown, as shown") {
    Harness h;
    REQUIRE(h.backend.windowVisible);
    // Minimised (the OS says so: StateChanged), then raised again. A single
    // surface has no minimise: only the OS hides it.
    if (app().platform().hasWindows()) {
        h.win->native().minimize();
        pump();
        CHECK_FALSE(h.backend.windowVisible);
        CHECK_FALSE(h.sh->windowVisible());
        h.sh->restore();
        pump();
        CHECK(h.backend.windowVisible);
    }
    // To the tray (the window's close while Settings → Use tray is on), then back.
    h.settings.useTray = true;
    REQUIRE(h.sh->hideToTray());
    pump();
    CHECK_FALSE(h.backend.windowVisible);
    h.sh->restore();
    pump();
    CHECK(h.backend.windowVisible);
    // Another state change (maximised) is no news.
    h.backend.windowVisible = false;
    h.win->native().setMaximized(true);
    pump();
    CHECK_FALSE(h.backend.windowVisible); // not told again: nothing changed for it
}

TEST("window: Use tray off takes the icon away; close and minimize no longer hide") {
    Harness h;
    REQUIRE(h.sh->tray() != nullptr);
    // Turned off while hidden to the tray: the window comes back first.
    REQUIRE(h.sh->hideToTray());
    pump();
    h.settings.useTray        = false;
    h.settings.minimizeToTray = true;
    h.sh->applySettings();
    pump();
    CHECK(h.sh->tray() == nullptr);
    CHECK(h.backend.windowVisible);
    CHECK_FALSE(h.sh->hideToTray()); // the caller quits instead
    h.sh->minimize();                // to the taskbar, not hidden
    pump();
    CHECK(h.sh->tray() == nullptr);
    h.sh->restore();
    pump();
    // Back on: the icon returns.
    h.settings.useTray = true;
    h.sh->applySettings();
    pump();
    REQUIRE(h.sh->tray() != nullptr);
    CHECK(h.sh->hideToTray());
    h.sh->restore();
    pump();
}

TEST("window: start in tray stays hidden while the icon shows; without one it shows") {
    Harness          h;
    plat::TestHooks *hooks = app().platform().testHooks();
    REQUIRE(h.sh->tray() != nullptr);
    auto waitMs = [](int ms) {
        const double end = app().nowMs() + ms;
        while (app().nowMs() < end)
            app().pump(10);
    };
    // The icon is there: hidden from the start, and it stays so.
    h.win->native().hide();
    h.sh->startHidden(false, 200);
    pump();
    CHECK_FALSE(h.backend.windowVisible);
    CHECK_FALSE(h.sh->windowVisible());
    waitMs(400);
    CHECK_FALSE(h.sh->windowVisible());
    h.sh->restore(); // the tray icon's click
    pump();
    CHECK(h.sh->windowVisible());

    // The tray host comes up late (a login session's panel): still hidden
    // once it is there.
    REQUIRE(hooks->traySetHostShown(*h.sh->tray(), false));
    h.win->native().hide();
    h.sh->startHidden(false, 1000);
    waitMs(300);
    CHECK_FALSE(h.sh->windowVisible());
    hooks->traySetHostShown(*h.sh->tray(), true);
    waitMs(1200);
    CHECK_FALSE(h.sh->windowVisible());
    h.sh->restore();
    pump();

    // No tray host at all: the window shows once the wait is over, never
    // left running out of reach.
    hooks->traySetHostShown(*h.sh->tray(), false);
    h.win->native().hide();
    h.sh->startHidden(false, 300);
    pump();
    CHECK_FALSE(h.sh->windowVisible());
    waitMs(600);
    CHECK(h.sh->windowVisible());
    CHECK(h.backend.windowVisible);
    hooks->traySetHostShown(*h.sh->tray(), true);
}

TEST("sidebar: a presence flip restyles rows in place; a roster-shape change rebuilds") {
    Harness         h;
    auto           &sb   = h.sh->sidebar();
    const ConvRef   mira = h.conv("D0MIRA");
    const UserRef   peer = h.store.conversation(mira).dmUser;
    const ui::View *row  = sb.rowView(mira);
    REQUIRE(row != nullptr);
    const int rebuilds = sb.rebuildCount();
    const int dot      = sb.conversationPresence(mira);

    // A burst of presence flips: the dot follows, no row is recreated.
    for (int i = 0; i < 3; ++i) {
        h.store.user(peer).active = !h.store.user(peer).active;
        h.store.usersChanged();
    }
    pump();
    CHECK(sb.rebuildCount() == rebuilds);
    CHECK(sb.rowView(mira) == row);
    CHECK(sb.conversationPresence(mira) != dot);
    // DND, and someone off the list changing: in place too.
    h.store.user(peer).dnd                              = !h.store.user(peer).dnd;
    h.store.user(h.store.findUser("U0LENA")).statusText = "lunch";
    h.store.usersChanged();
    pump();
    CHECK(sb.rebuildCount() == rebuilds);
    CHECK(sb.rowView(mira) == row);

    // What a row is built with (its initial, a status emoji) rebuilds once.
    h.store.user(peer).displayName = "Mira (away)";
    h.store.user(peer).statusEmoji = "palm_tree";
    h.store.usersChanged();
    pump();
    CHECK(sb.rebuildCount() == rebuilds + 1);
    // A deactivated peer leaves the list.
    h.store.user(peer).deleted = true;
    h.store.usersChanged();
    pump();
    CHECK(sb.rebuildCount() == rebuilds + 2);
    CHECK_FALSE(sb.rowState(mira).exists);
}

TEST("sidebar: hovering a DM's status emoji shows the status and when it ends") {
    Harness       h;
    auto         &sb   = h.sh->sidebar();
    const ConvRef mira = h.conv("D0MIRA");
    const UserRef peer = h.store.conversation(mira).dmUser;
    const int64_t now  = h.backend.nowSecs();
    auto         &u    = h.store.user(peer);
    u.statusEmoji      = "palm_tree";
    u.statusText       = "Vacation";
    u.statusExpiry     = 0;
    h.store.usersChanged();
    pump();
    // The emoji is the only view in the row with a tooltip of its own (the
    // row's is its truncated name, none here).
    const auto tip = [&]() -> std::string {
        const ui::View *row = sb.rowView(mira);
        if (!row)
            return "(no row)";
        prim::Fn<std::string(const ui::View &)> find = [&](const ui::View &v) {
            for (size_t i = 0; i < v.childCount(); ++i) {
                const ui::View &c = *v.child(i);
                std::string     t = c.tooltip();
                if (t.empty())
                    t = find(c);
                if (!t.empty())
                    return t;
            }
            return std::string();
        };
        return find(*row);
    };
    const std::string palm = "\xF0\x9F\x8C\xB4";
    CHECK_STR(tip(), palm + " Vacation"); // no end: one line

    // Read when shown: a new text (no rebuild for it) is current.
    u.statusText            = "Out for lunch";
    const base::CivilTime n = base::localTime(now);
    u.statusExpiry          = base::fromLocal(n.year, n.month, n.day + 2, 10, 0);
    h.store.usersChanged();
    pump();
    CHECK_STR(tip(), palm + " Out for lunch\nUntil " + base::formatDateTime(u.statusExpiry));
    const int64_t tonight = base::fromLocal(n.year, n.month, n.day, 23, 59);
    if (tonight > now) { // today: the time only
        u.statusExpiry = tonight;
        CHECK_STR(tip(), palm + " Out for lunch\nUntil " + base::formatTime(tonight));
    }
    // Emoji only: its shortcode stands for the text.
    u.statusText   = "";
    u.statusExpiry = 0;
    CHECK_STR(tip(), palm + " :palm_tree:");
}

TEST("sidebar: under unreads-only a Meta rebuilds only when a row's unread state flips") {
    Harness       h;
    auto         &sb  = h.sh->sidebar();
    const ConvRef eng = h.conv("C0ENG");
    const ConvRef rel = h.conv("C0RELEASES");
    auto          f   = shell::Sidebar::Filters{};
    f.unreadsOnly     = true;
    sb.setFilters(f);
    pump();
    REQUIRE(sb.rowState(eng).exists && sb.rowState(rel).exists);
    const int rebuilds = sb.rebuildCount();
    // A topic: no unread change, no rebuild.
    h.store.updateConversation(eng, [](Conversation &c) { c.topic = "new topic"; });
    pump();
    CHECK(sb.rebuildCount() == rebuilds);
    // Read: it drops out of the list (once, after the burst).
    h.store.markRead(eng, h.store.conversation(eng).latest);
    h.store.markRead(rel, h.store.conversation(rel).latest);
    pump();
    CHECK(sb.rebuildCount() == rebuilds + 1);
    CHECK_FALSE(sb.rowState(eng).exists);
    CHECK_FALSE(sb.rowState(rel).exists);
}

TEST("sidebar: starring moves a row") {
    Harness       h;
    const ConvRef eng   = h.conv("C0ENG");
    auto          order = h.sh->sidebar().order();
    // Starred (general, design) first, then channels, then DMs.
    REQUIRE(order.size() == h.store.conversationCount());
    CHECK(order[0] == h.conv("C0GENERAL"));
    CHECK(order[1] == h.conv("C0DESIGN"));
    CHECK(order[2] == eng);

    h.backend.setStarred(eng, true);
    pump();
    order = h.sh->sidebar().order();
    CHECK(order[2] == eng); // now the last starred row
    CHECK(h.store.conversation(eng).starred);
}

// ── Drafts ──────────────────────────────────────────────────────────────────

TEST("drafts: stashed per conversation and thread on every leave path") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN"), eng = h.conv("C0ENG");
    auto         &edit = h.sh->composer().edit();
    edit.insertText("half a thought");
    edit.selectAll();
    edit.toggleFormat(TextEdit::Bold);
    h.sh->open(eng); // leave: switch conversation
    CHECK(edit.empty());
    edit.insertText("eng draft");
    h.sh->open(design);
    CHECK_STR(edit.text(), "half a thought");
    CHECK_STR(h.sh->composer().mrkdwn(), "*half a thought*"); // formats survive the stash
    h.sh->open(eng);
    CHECK_STR(edit.text(), "eng draft");

    // Threads have their own drafts; closing the panel is a leave path too.
    const Ts root = h.backend.findTs(design, "Proposal B");
    REQUIRE(root != 0);
    h.sh->openThread(design, root);
    REQUIRE(h.sh->threadOpen());
    shell::Composer *tc = h.sh->threadComposer();
    CHECK(tc->edit().empty());
    tc->edit().insertText("thread reply draft");
    h.sh->closeThread();
    CHECK_FALSE(h.sh->threadOpen());
    CHECK_STR(edit.text(), "half a thought"); // the channel composer kept its own
    h.sh->openThread(design, root);
    CHECK_STR(tc->edit().text(), "thread reply draft");

    // Sending clears the draft for good.
    const size_t before = h.store.replies(design, root)->size();
    CHECK(tc->send());
    CHECK(tc->edit().empty());
    CHECK(h.store.replies(design, root)->size() == before + 1);
    h.sh->closeThread();
    h.sh->openThread(design, root);
    CHECK(tc->edit().empty());
    CHECK(h.sh->drafts().has({design, 0}));
    CHECK_FALSE(h.sh->drafts().has({design, root}));
}

// ── Quick switcher ──────────────────────────────────────────────────────────

TEST("quick switcher: a DM matches its peer's full name, display name and handle") {
    Harness      h;
    model::User &mira = h.store.user(h.store.findUser("U0MIRA"));
    mira.realName     = "Mira Okafor";
    mira.profileName  = "Mimi";
    h.store.setRealNames(false); // shown as "Mimi"
    const auto order = h.sh->sidebar().order();
    CHECK_STR(h.store.displayName(h.conv("D0MIRA")), "Mimi");
    for (const char *q : {"mimi", "okafor", "mira"}) {
        const auto r = shell::quickSwitchFilter(h.store, q, order);
        REQUIRE(!r.empty());
        CHECK(r[0] == h.conv("D0MIRA"));
    }
    h.store.setRealNames(true);
    const auto r = shell::quickSwitchFilter(h.store, "mimi", order);
    REQUIRE(!r.empty());
    CHECK(r[0] == h.conv("D0MIRA"));
}

TEST("quick switcher: filters by name, best match first") {
    Harness    h;
    const auto order = h.sh->sidebar().order();
    auto       r     = shell::quickSwitchFilter(h.store, "", order);
    CHECK(r == order); // all of them, no cap
    r = shell::quickSwitchFilter(h.store, "des", order);
    REQUIRE(r.size() == 1);
    CHECK(r[0] == h.conv("C0DESIGN"));
    r = shell::quickSwitchFilter(h.store, "MIRA", order);
    REQUIRE(r.size() >= 2); // the DM, the group DM (and scattered matches)
    CHECK(r[0] == h.conv("D0MIRA"));
    CHECK(std::find(r.begin(), r.end(), h.conv("G0TRIO")) != r.end());
    r = shell::quickSwitchFilter(h.store, "atlas", order); // a word inside "launch-atlas"
    REQUIRE(r.size() == 1);
    CHECK(r[0] == h.conv("G0LAUNCH"));
    r = shell::quickSwitchFilter(h.store, "e", order); // prefix matches rank first
    REQUIRE(!r.empty());
    CHECK(r[0] == h.conv("C0ENG"));
    CHECK(shell::quickSwitchFilter(h.store, "zzz", order).empty());

    // Through the popup: typing filters, Enter opens.
    h.sh->showQuickSwitcher();
    pump();
    shell::QuickSwitcher *qs = h.sh->quickSwitcher();
    REQUIRE(qs);
    qs->field().insertText("rand");
    REQUIRE(qs->results().size() == 1);
    qs->choose(0);
    pump();
    CHECK(h.sh->current() == h.conv("C0RANDOM"));
    CHECK(h.sh->quickSwitcher() == nullptr);
}

TEST("quick switcher: named conversations — members, live peers, most recent first") {
    model::Store store;
    User         me, bob, gone, raw;
    me.id = "U0ME00001", me.name = "me";
    bob.id = "U0BOB0001", bob.name = "bob";
    gone.id = "U0GONE001", gone.name = "gone", gone.deleted = true;
    raw.id = "U0RAW0001"; // never resolved: labelled with its id
    store.addUser(std::move(me));
    const UserRef b = store.addUser(std::move(bob));
    const UserRef g = store.addUser(std::move(gone));
    const UserRef r = store.addUser(std::move(raw));
    auto conv = [&](const char *id, const char *name, ConvKind k, model::Ts latest, UserRef peer) {
        Conversation c;
        c.id = id, c.name = name, c.kind = k, c.latest = latest, c.dmUser = peer;
        return store.addConversation(std::move(c));
    };
    const ConvRef zed   = conv("C1", "zed", ConvKind::Channel, 100'000'000, model::kNoUser);
    const ConvRef alpha = conv("C2", "alpha", ConvKind::Channel, 100'000'000, model::kNoUser);
    const ConvRef left  = conv("C3", "left", ConvKind::Channel, 900'000'000, model::kNoUser);
    const ConvRef dm    = conv("D1", "", ConvKind::Dm, 50'000'000, b);
    conv("D2", "", ConvKind::Dm, 900'000'000, g);
    conv("D3", "", ConvKind::Dm, 900'000'000, r);
    store.updateConversation(left, [](Conversation &c) { c.member = false; });
    // Visited here outranks both channels' latest message; a tie goes by name.
    auto order = shell::quickSwitchOrder(store, {{"D1", 500}});
    REQUIRE(order.size() == 3);
    CHECK(order[0] == dm);
    CHECK(order[1] == alpha);
    CHECK(order[2] == zed);
    store.updateConversation(zed, [](Conversation &c) { c.lastRead = 800'000'000; });
    order = shell::quickSwitchOrder(store, {});
    REQUIRE(order.size() == 3);
    CHECK(order[0] == zed);
}

TEST("quick switcher: a DM whose peer is still loading is listed, as in the sidebar") {
    model::Store store;
    Conversation c;
    c.id = "D9", c.kind = ConvKind::Dm, c.latest = 1'000'000;
    c.dmUser            = store.internUser("U0LATE001"); // a placeholder: not loaded yet
    const ConvRef dm    = store.addConversation(std::move(c));
    const auto    order = shell::quickSwitchOrder(store, {});
    REQUIRE(order.size() == 1);
    CHECK(order[0] == dm);
    CHECK_FALSE(shell::deadDm(store, store.conversation(dm)));
    // Once it resolves to nothing but its id, it is dead in both.
    User u;
    u.id = "U0LATE001";
    store.addUser(std::move(u));
    CHECK(shell::deadDm(store, store.conversation(dm)));
    CHECK(shell::quickSwitchOrder(store, {}).empty());
}

TEST("settings: round trip through the file") {
    shell::Settings s;
    s.width = 1300, s.height = 900, s.hasPosition = true, s.x = 40, s.y = 60, s.maximized = true;
    s.theme       = ui::ThemeMode::Dark;
    s.threadWidth = 500;
    s.setZenMode("claude-code:local", true);
    const std::string d = base::test::makeTempDir("msga_shell_");
    REQUIRE(!d.empty());
    const std::string path = d + "/msga/settings.json";
    REQUIRE(s.save(path));
    const shell::Settings l = shell::Settings::load(path);
    CHECK((l.width == 1300 && l.height == 900 && l.hasPosition && l.x == 40 && l.y == 60));
    CHECK(l.maximized);
    CHECK(l.theme == ui::ThemeMode::Dark);
    CHECK(l.threadWidth == 500);
    CHECK(l.zenMode("claude-code:local")); // per workspace
    CHECK_FALSE(l.zenMode("slack:T0OTHER"));
    const shell::Settings missing = shell::Settings::load(std::string(d) + "/nope.json");
    CHECK(missing.width == 1200);
}

// ── Context menus ───────────────────────────────────────────────────────────

namespace {

std::string labels(const std::vector<ui::MenuItem> &items) {
    std::string out;
    for (const ui::MenuItem &it : items) {
        if (!out.empty())
            out += '|';
        out += it.separator ? std::string("-") : it.label;
        if (!it.enabled)
            out += "(off)";
        if (it.checked)
            out += "(on)";
    }
    return out;
}

} // namespace

// ── Custom sections ─────────────────────────────────────────────────────────

namespace {
std::string titles(shell::Sidebar &sb) {
    std::string out;
    for (const std::string &t : sb.sectionTitles())
        out += (out.empty() ? "" : "|") + t;
    return out;
}
} // namespace

TEST("sections: a new section sits under Starred and takes its rows out of the others") {
    Harness         h;
    shell::Sidebar &sb  = h.sh->sidebar();
    const ConvRef   eng = h.conv("C0ENG"), mira = h.conv("D0MIRA");
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Channels|Direct messages");
    h.backend.createSection("Projects", "rocket", eng);
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Projects|Channels|Direct messages");
    REQUIRE(h.store.sections().size() == 1);
    const std::string id = h.store.sections()[0].id;
    CHECK_STR(sb.rowSection(eng), id);
    // A DM joins it too, after the channel (the order they were put there).
    h.backend.moveToSection(mira, id);
    pump();
    auto order = sb.order();
    CHECK(order[2] == eng);
    CHECK(order[3] == mira);
    // A second section goes on top; moving one down swaps them back.
    h.backend.createSection("Later", "", kNoConv);
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Later|Projects|Channels|Direct messages");
    h.backend.moveSection(h.store.sections()[0].id, 1);
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Projects|Later|Channels|Direct messages");
    // Renamed in place; deleted, its rows go back where they came from.
    h.backend.updateSection(id, "Work", "");
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Work|Later|Channels|Direct messages");
    h.backend.deleteSection(id);
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Later|Channels|Direct messages");
    CHECK_STR(sb.rowSection(eng), "");
    CHECK(sb.rowState(eng).exists);
    CHECK(sb.rowState(mira).exists);
}

TEST("sections: a conversation is in one place: starring and moving trade it") {
    Harness         h;
    shell::Sidebar &sb      = h.sh->sidebar();
    const ConvRef   general = h.conv("C0GENERAL"); // starred in the fixture
    h.backend.createSection("Projects", "", general);
    pump();
    CHECK_FALSE(h.store.conversation(general).starred); // moved out of Starred
    CHECK_STR(sb.rowSection(general), h.store.sections()[0].id);
    h.backend.setStarred(general, true); // starring takes it out again
    pump();
    CHECK(h.store.conversation(general).starred);
    CHECK_STR(sb.rowSection(general), "");
    CHECK(h.store.sections()[0].convs.empty());
    // An empty section still shows its header.
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Projects|Channels|Direct messages");
}

TEST("sections: a dropped row lands in the section; Channels takes it back") {
    Harness         h;
    shell::Sidebar &sb  = h.sh->sidebar();
    const ConvRef   eng = h.conv("C0ENG");
    h.backend.createSection("Projects", "", kNoConv);
    pump();
    CHECK_FALSE(sb.dropOnSection(eng, "Channels")); // already there
    CHECK_FALSE(sb.dropOnSection(eng, "Direct messages"));
    REQUIRE(sb.dropOnSection(eng, "Projects"));
    pump();
    CHECK_STR(sb.rowSection(eng), h.store.sections()[0].id);
    REQUIRE(sb.dropOnSection(eng, "Channels"));
    pump();
    CHECK_STR(sb.rowSection(eng), "");
    REQUIRE(sb.dropOnSection(eng, "Starred"));
    pump();
    CHECK(h.store.conversation(eng).starred);
}

TEST("sections: Drafts takes no dropped row, and its rows are not dragged out") {
    Harness         h;
    shell::Sidebar &sb      = h.sh->sidebar();
    const ConvRef   general = h.conv("C0GENERAL"); // starred in the fixture
    const ConvRef   eng     = h.conv("C0ENG");
    h.backend.createSection("Projects", "", kNoConv);
    h.store.setDraft(eng, 0, "<p>half a thought</p>", {});
    pump();
    REQUIRE(titles(sb).find("Drafts") != std::string::npos);
    // Dropped there it would only lose its star (Drafts is the draft's).
    CHECK_FALSE(sb.dropOnSection(general, "Drafts"));
    pump();
    CHECK(h.store.conversation(general).starred);
    // Taken out it would stay in Drafts while its draft lasts.
    CHECK_FALSE(sb.dropOnSection(eng, "Starred"));
    CHECK_FALSE(sb.dropOnSection(eng, "Projects"));
    pump();
    CHECK_FALSE(h.store.conversation(eng).starred);
    CHECK(h.store.sections()[0].convs.empty());
}

TEST("sections: under unreads-only a section keeps its read rows") {
    Harness       h;
    const ConvRef random = h.conv("C0RANDOM"); // read
    h.backend.createSection("Projects", "", random);
    h.settings.unreadsOnly = true;
    h.sh->applySettings();
    pump();
    CHECK(h.sh->sidebar().rowState(random).exists);
}

TEST("sections: the conversation and section header menus") {
    Harness       h;
    shell::Menus &m   = h.sh->menus();
    const ConvRef eng = h.conv("C0ENG");
    CHECK(labels(m.chatItems(eng)).rfind("Star channel|Move to section|-|", 0) == 0);
    CHECK_STR(labels(m.chatItems(eng)[1].sub), "New section…");
    const std::string sort =
        "|-|Sort|Default(on)|Alphabetically|By most recent|-|Unreads on top|Mentions on top";
    CHECK_STR(labels(m.sectionItems("", {})), "Create a section…" + sort);
    h.backend.createSection("Projects", "", eng);
    h.backend.createSection("Later", "", kNoConv);
    pump();
    const auto items = m.chatItems(eng);
    CHECK(labels(items).rfind("Star channel|Move to section|Remove from Projects|-|", 0) == 0);
    CHECK_STR(labels(items[1].sub), "Later|Projects(on)|-|New section…");
    const std::string later = h.store.sections()[0].id, projects = h.store.sections()[1].id;
    CHECK_STR(
        labels(m.sectionItems(later, {})),
        "Create a section…|Rename section…|-|Move section up(off)|Move section down|-|"
        "Delete section…" +
            sort
    );
    CHECK(m.sectionItems(later, {})[6].danger);
    // The submenu's items move it; "Remove from" takes it out.
    m.run(items[1].sub[0].id, eng);
    pump();
    CHECK_STR(h.sh->sidebar().rowSection(eng), later);
    m.run(shell::Menus::kRemoveFromSection, eng);
    pump();
    CHECK_STR(h.sh->sidebar().rowSection(eng), "");
    m.runSection(shell::Menus::kSectionDown, later);
    pump();
    CHECK_STR(h.store.sections()[0].id, projects);
}

TEST("sort: the section menu ticks the sort; its items pick the next one") {
    Harness       h;
    shell::Menus &m                 = h.sh->menus();
    using By                        = shell::SectionSort::By;
    const shell::SectionSort s      = {By::Recent, true};
    const std::string        ticked = "Sort|Default|Alphabetically|By most recent(on)|-|";
    CHECK(labels(m.sectionItems("", s)).ends_with(ticked + "Unreads on top(on)|Mentions on top"));
    CHECK(labels(m.sectionItems("", {By::Default, false, true}))
              .ends_with("Unreads on top|Mentions on top(on)"));
    CHECK(
        (shell::Menus::sortAfter(shell::Menus::kMentionsFirst, s) ==
         shell::SectionSort{By::Recent, true, true})
    );
    CHECK_FALSE((shell::SectionSort{By::Default, false, true}.plain()));
    CHECK((
        shell::Menus::sortAfter(shell::Menus::kSortAlpha, s) == shell::SectionSort{By::Alpha, true}
    ));
    CHECK(
        (shell::Menus::sortAfter(shell::Menus::kUnreadsFirst, s) == shell::SectionSort{By::Recent})
    );
    CHECK(shell::Menus::sortAfter(shell::Menus::kRenameSection, s) == s);
    // The encoding the settings keep.
    CHECK_STR(s.encode(), "recent,unreads");
    CHECK(shell::SectionSort::decode("recent,unreads") == s);
    CHECK((shell::SectionSort::decode("unreads,bogus") == shell::SectionSort{By::Default, true}));
    CHECK_STR(shell::SectionSort{}.encode(), "");
    CHECK_STR((shell::SectionSort{By::Alpha, true, true}.encode()), "alpha,unreads,mentions");
    CHECK_STR((shell::SectionSort{By::Default, false, true}.encode()), "mentions");
    CHECK((shell::SectionSort::decode("mentions") == shell::SectionSort{By::Default, false, true}));
}

namespace {
// The Channels rows, top to bottom (no starred or custom section in the way).
std::vector<ConvRef> channelRows(Harness &h) {
    std::vector<ConvRef> out;
    for (ConvRef c : h.sh->sidebar().order()) {
        const auto &cv = h.store.conversation(c);
        if (!cv.isDirect() && !cv.starred)
            out.push_back(c);
    }
    return out;
}
} // namespace

TEST("sort: alphabetically, most recent first, unreads on top; kept per workspace") {
    Harness         h;
    shell::Sidebar &sb = h.sh->sidebar();
    sb.showAllChannels();
    pump();
    const std::vector<ConvRef> listed = channelRows(h);
    REQUIRE(listed.size() >= 3);
    sb.setSort("#channels", {shell::SectionSort::By::Alpha});
    pump();
    std::vector<ConvRef> rows = channelRows(h);
    CHECK(rows.size() == listed.size());
    CHECK(std::is_sorted(rows.begin(), rows.end(), [&](ConvRef a, ConvRef b) {
        return utf8::foldCase(h.store.displayName(a)) < utf8::foldCase(h.store.displayName(b));
    }));
    // Saved for the open workspace.
    REQUIRE(h.settings.sidebarSorts.size() == 1);
    const std::string ws = h.settings.sidebarSorts[0].workspace;
    CHECK_STR(h.settings.sidebarSorts[0].section, "#channels");
    CHECK_STR(h.settings.sidebarSorts[0].sort, "alpha");

    sb.setSort("#channels", {shell::SectionSort::By::Recent});
    pump();
    rows                = channelRows(h);
    const auto activity = [&](ConvRef c) {
        const auto &cv = h.store.conversation(c);
        return std::max(cv.latest, cv.lastRead);
    };
    CHECK(std::is_sorted(rows.begin(), rows.end(), [&](ConvRef a, ConvRef b) {
        return activity(a) > activity(b);
    }));

    // Unreads on top over the default order: the bold rows first, each part
    // as listed.
    sb.setSort("#channels", {shell::SectionSort::By::Default, true});
    pump();
    rows = channelRows(h);
    std::vector<ConvRef> want;
    for (int pass = 0; pass < 2; ++pass)
        for (ConvRef c : listed)
            if (sb.rowState(c).bold == (pass == 0))
                want.push_back(c);
    CHECK(rows == want);
    CHECK(sb.rowState(rows.front()).bold);
    CHECK_FALSE(sb.rowState(rows.back()).bold);
    // Read, a row drops back to its place.
    const ConvRef first = rows.front();
    h.backend.markRead(first, h.store.conversation(first).latest);
    pump();
    rows = channelRows(h);
    CHECK_FALSE(sb.rowState(first).bold);
    CHECK(std::find(rows.begin(), rows.end(), first) - rows.begin() > 0);

    // Back to default: nothing is kept; a workspace switch loads its own.
    sb.setSort("#channels", {});
    pump();
    CHECK(h.settings.sidebarSorts.empty());
    CHECK(channelRows(h) == listed);
    h.settings.sidebarSorts = {{ws, "#channels", "alpha"}, {ws + "x", "#direct", "recent"}};
    h.sh->workspaceChanged(); // a switch reloads the workspace's own
    pump();
    const shell::Sidebar::Sorts &loaded = sb.sorts();
    REQUIRE(loaded.size() == 1);
    CHECK(loaded.count("#channels") && loaded.at("#channels").by == shell::SectionSort::By::Alpha);
}

TEST("sort: mentions on top lifts mentions and unread DMs, not muted ones") {
    Harness         h;
    shell::Sidebar &sb = h.sh->sidebar();
    sb.showAllChannels();
    pump();
    const std::vector<ConvRef> listed = channelRows(h);
    REQUIRE(listed.size() >= 4);
    // A muted channel with a mention, a plain unread one, the last one with a
    // mention; the rest read.
    const ConvRef muted = listed[0], unread = listed[1], mention = listed.back();
    for (ConvRef c : listed)
        h.store.updateConversation(c, [&](Conversation &cv) {
            cv.unread   = c == muted || c == unread || c == mention ? 2 : 0;
            cv.mentions = c == muted || c == mention ? 1 : 0;
            cv.muted    = c == muted;
        });
    pump();
    REQUIRE(sb.rowState(mention).badge > 0);
    CHECK(sb.rowState(muted).badge == 0);

    // Alone: the mention first, the rest as listed.
    sb.setSort("#channels", {shell::SectionSort::By::Default, false, true});
    pump();
    std::vector<ConvRef> want = {mention};
    for (ConvRef c : listed)
        if (c != mention)
            want.push_back(c);
    CHECK(channelRows(h) == want);
    CHECK_STR(h.settings.sidebarSorts.at(0).sort, "mentions");

    // With unreads on top: mentions, then the other bold rows, then the rest.
    sb.setSort("#channels", {shell::SectionSort::By::Default, true, true});
    pump();
    want = {mention, unread};
    for (ConvRef c : listed)
        if (c != mention && c != unread)
            want.push_back(c);
    CHECK(channelRows(h) == want);

    // Read, it drops back to its place.
    h.store.updateConversation(mention, [](Conversation &cv) { cv.unread = cv.mentions = 0; });
    pump();
    CHECK(channelRows(h).front() == unread);
    CHECK(channelRows(h).back() == mention);

    // A direct message counts any unread message, no mention needed.
    std::vector<ConvRef> dms;
    for (ConvRef c : sb.order()) {
        const auto &cv = h.store.conversation(c);
        if (cv.isDirect() && !cv.starred && sb.rowSection(c).empty())
            dms.push_back(c);
    }
    REQUIRE(dms.size() >= 2);
    for (ConvRef c : dms)
        h.store.updateConversation(c, [&](Conversation &cv) {
            cv.unread   = c == dms.back() ? 1 : 0;
            cv.mentions = 0;
        });
    sb.setSort("#direct", {shell::SectionSort::By::Default, false, true});
    pump();
    std::vector<ConvRef> after;
    for (ConvRef c : sb.order())
        if (std::find(dms.begin(), dms.end(), c) != dms.end())
            after.push_back(c);
    REQUIRE(after.size() == dms.size());
    CHECK(after.front() == dms.back());
}

// ── External connections ────────────────────────────────────────────────────

TEST("sections: a Slack Connect channel sits in External connections, under Direct messages") {
    Harness         h;
    shell::Sidebar &sb     = h.sh->sidebar();
    const ConvRef   random = h.conv("C0RANDOM");
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Channels|Direct messages");
    const std::vector<ConvRef> before = sb.order();
    h.store.updateConversation(random, [](Conversation &c) { c.extShared = true; });
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Channels|Direct messages|External connections");
    CHECK_STR(sb.rowSection(random), "");
    // Only the shared channel moved: the rest keep their order, and it ends the list.
    std::vector<ConvRef> want = before;
    want.erase(std::find(want.begin(), want.end(), random));
    want.push_back(random);
    CHECK(sb.order() == want);
    h.store.updateConversation(random, [](Conversation &c) { c.extShared = false; });
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Channels|Direct messages");
    CHECK(sb.order() == before);
}

TEST("sections: the DMs-first option lifts Direct messages and External connections") {
    Harness         h;
    shell::Sidebar &sb     = h.sh->sidebar();
    const ConvRef   random = h.conv("C0RANDOM");
    h.store.updateConversation(random, [](Conversation &c) { c.extShared = true; });
    h.backend.createSection("Projects", "", h.conv("C0ENG"));
    pump();
    const std::string usual =
        "Activity|Threads|Starred|Projects|Channels|Direct messages|External connections";
    REQUIRE(titles(sb) == usual);
    const std::vector<ConvRef> before = sb.order();
    h.settings.directAndExternalFirst = true;
    h.sh->applySettings();
    pump();
    CHECK_STR(
        titles(sb),
        "Activity|Threads|Direct messages|External connections|Starred|Projects|Channels"
    );
    // The keys and the quick switcher go through them in that order too.
    CHECK_STR(sb.rowState(sb.order().front()).section, "Direct messages");
    CHECK_STR(sb.rowState(sb.order().back()).section, "Channels");
    // Without its section the shared channel is back in Channels: nothing
    // moves up for it.
    h.settings.externalSection = false;
    h.sh->applySettings();
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|Direct messages|Starred|Projects|Channels");
    CHECK_STR(sb.rowState(random).section, "Channels");
    // Both off: the order as it was.
    h.settings.externalSection        = true;
    h.settings.directAndExternalFirst = false;
    h.sh->applySettings();
    pump();
    CHECK_STR(titles(sb), usual);
    CHECK(sb.order() == before);
}

TEST("sections: DMs with a stranger are external too; a starred one stays starred") {
    Harness         h;
    shell::Sidebar &sb       = h.sh->sidebar();
    const ConvRef   mira     = h.conv("D0MIRA");
    const ConvRef   trio     = h.conv("G0TRIO"); // Mira and Jonas
    const UserRef   u        = h.store.findUser("U0MIRA");
    h.store.user(u).stranger = true;
    h.store.usersChanged(u);
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Channels|Direct messages|External connections");
    // Both her DM and the group DM she is in end the list.
    std::vector<ConvRef> order = sb.order();
    REQUIRE(order.size() >= 2);
    std::vector<ConvRef> tail(order.end() - 2, order.end());
    std::sort(tail.begin(), tail.end());
    std::vector<ConvRef> want = {mira, trio};
    std::sort(want.begin(), want.end());
    CHECK(tail == want);
    h.backend.setStarred(mira, true);
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Channels|Direct messages|External connections");
    order = sb.order();
    CHECK(order.back() == trio);
    CHECK(std::find(order.begin(), order.end(), mira) < order.end() - 1); // starred, above
}

TEST("sections: with External connections off, Connect chats stay in Channels and DMs") {
    Harness                    h;
    shell::Sidebar            &sb     = h.sh->sidebar();
    const ConvRef              random = h.conv("C0RANDOM");
    const ConvRef              mira   = h.conv("D0MIRA");
    const ConvRef              trio   = h.conv("G0TRIO"); // Mira and Jonas
    const std::vector<ConvRef> before = sb.order();
    h.settings.externalSection        = false;
    h.sh->applySettings();
    h.store.updateConversation(random, [](Conversation &c) { c.extShared = true; });
    const UserRef u          = h.store.findUser("U0MIRA");
    h.store.user(u).stranger = true;
    h.store.usersChanged(u);
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Channels|Direct messages");
    CHECK(sb.order() == before); // nothing moved
    // Back on: both move to the section at once, no restart.
    h.settings.externalSection = true;
    h.sh->applySettings();
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Channels|Direct messages|External connections");
    std::vector<ConvRef> want = before;
    want.erase(std::find(want.begin(), want.end(), random));
    for (ConvRef c : {mira, trio})
        want.erase(std::find(want.begin(), want.end(), c));
    CHECK(std::equal(want.begin(), want.end(), sb.order().begin()));
    h.settings.externalSection = false;
    h.sh->applySettings();
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Channels|Direct messages");
    CHECK(sb.order() == before);
}

// ── VIP unreads ──────────────────────────────────────────────────────────────

namespace {
void makeVip(Harness &h, const char *id) {
    const UserRef u     = h.store.findUser(id);
    h.store.user(u).vip = true;
    h.store.usersChanged(u);
    pump();
}
} // namespace

TEST("sections: an unread VIP DM sits in its own VIP unreads section, above everything") {
    Harness         h;
    shell::Sidebar &sb  = h.sh->sidebar();
    const ConvRef   sam = h.conv("D0SAM"); // read, in the fixture
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Channels|Direct messages");
    makeVip(h, "U0SAM");
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Channels|Direct messages"); // read: none yet
    h.backend.markUnread(sam, h.store.conversation(sam).latest);
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|VIP unreads|Starred|Channels|Direct messages");
    CHECK(sb.order()[0] == sam);
    // Its header folds nothing away: it has no chevron to show it would.
    REQUIRE(sb.toggleSection("VIP unreads"));
    pump();
    CHECK(sb.rowState(sam).visible);
    // Reading it drops the section again.
    h.backend.markRead(sam, h.store.conversation(sam).latest);
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Channels|Direct messages");
}

TEST("sections: VIP unreads stays open whatever the collapsed sections say") {
    Harness         h;
    shell::Sidebar &sb  = h.sh->sidebar();
    const ConvRef   sam = h.conv("D0SAM");
    makeVip(h, "U0SAM");
    h.backend.markUnread(sam, h.store.conversation(sam).latest);
    pump();
    REQUIRE(sb.rowState(sam).visible);
    sb.setCollapsed({{"#vip", true}, {"#channels", true}}); // an edited settings file
    CHECK(sb.rowState(sam).visible);
    CHECK_FALSE(sb.rowState(h.conv("C0ENG")).visible);
    CHECK(sb.collapsed().size() == 1 && sb.collapsed().count("#channels"));
    sb.rebuild();
    CHECK(sb.rowState(sam).visible);
}

TEST("sections: a draft lifts its conversation out of Starred and the user's sections") {
    Harness         h;
    shell::Sidebar &sb      = h.sh->sidebar();
    const ConvRef   general = h.conv("C0GENERAL"); // starred in the fixture
    const ConvRef   random  = h.conv("C0RANDOM");
    h.backend.createSection("Projects", "", random);
    pump();
    REQUIRE(sb.rowState(general).section == "Starred");
    REQUIRE(sb.rowState(random).section == "Projects");
    // Each on its own: the change of one row alone must move it.
    h.store.setDraft(random, 0, "<p>b</p>", {});
    pump();
    CHECK_STR(sb.rowState(random).section, "Drafts");
    CHECK_STR(sb.rowSection(random), "");
    h.store.setDraft(general, 0, "<p>a</p>", {});
    pump();
    CHECK_STR(sb.rowState(general).section, "Drafts");
    // Sent or cleared: each is back where it was, the section's list kept.
    h.store.setDraft(random, 0, "", {});
    pump();
    CHECK_STR(sb.rowState(random).section, "Projects");
    h.store.setDraft(general, 0, "", {});
    pump();
    CHECK_STR(sb.rowState(general).section, "Starred");
    CHECK(h.store.sections()[0].convs.size() == 1);
}

TEST("sections: VIP unreads keeps a VIP's unread conversation with a draft, then Drafts does") {
    Harness         h;
    shell::Sidebar &sb  = h.sh->sidebar();
    const ConvRef   sam = h.conv("D0SAM");
    makeVip(h, "U0SAM");
    h.backend.markUnread(sam, h.store.conversation(sam).latest);
    h.store.setDraft(sam, 0, "<p>reply</p>", {});
    pump();
    CHECK_STR(sb.rowState(sam).section, "VIP unreads");
    h.backend.markRead(sam, h.store.conversation(sam).latest);
    pump();
    CHECK_STR(sb.rowState(sam).section, "Drafts");
}

TEST("sections: a starred VIP DM is lifted while unread, then back to Starred") {
    Harness         h;
    shell::Sidebar &sb  = h.sh->sidebar();
    const ConvRef   sam = h.conv("D0SAM");
    h.backend.setStarred(sam, true);
    makeVip(h, "U0SAM");
    h.backend.markUnread(sam, h.store.conversation(sam).latest);
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|VIP unreads|Starred|Channels|Direct messages");
    CHECK(sb.order()[0] == sam);
    h.backend.markRead(sam, h.store.conversation(sam).latest);
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Channels|Direct messages");
    CHECK(h.store.conversation(sam).starred);
}

TEST("sections: a group DM is a VIP unread only when the VIP wrote the unread message") {
    Harness         h;
    shell::Sidebar &sb   = h.sh->sidebar();
    const ConvRef   trio = h.conv("G0TRIO"); // Mira and Jonas
    makeVip(h, "U0JONAS");
    // Mira writes: a VIP is in the group, but not the one who wrote.
    h.backend.postAs(trio, h.store.findUser("U0MIRA"), "lunch?");
    pump();
    REQUIRE(h.store.conversation(trio).unread > 0);
    CHECK_STR(titles(sb), "Activity|Threads|Starred|Channels|Direct messages");
    // Jonas writes: now it is.
    h.backend.postAs(trio, h.store.findUser("U0JONAS"), "yes");
    pump();
    CHECK_STR(titles(sb), "Activity|Threads|VIP unreads|Starred|Channels|Direct messages");
    CHECK(sb.order()[0] == trio);
}

TEST("sections: a muted VIP's unreads don't jump the queue") {
    Harness       h;
    const ConvRef sam = h.conv("D0SAM");
    makeVip(h, "U0SAM");
    h.backend.setMuted(sam, true);
    h.backend.markUnread(sam, h.store.conversation(sam).latest);
    pump();
    CHECK_STR(
        titles(h.sh->sidebar()), "Activity|Threads|Starred|Channels|Direct messages"
    ); // muted: never VIP
}

// ── Files: the chooser helper, attachments, drops, Save as ──────────────────

namespace {

plat::TestHooks &hooks() {
    return *app().platform().testHooks();
}

// A throwaway folder with a few files to attach.
struct Files {
    std::string dir;
    Files() {
        dir = base::test::makeTempDir("msga_shell_files_");
        if (dir.empty())
            dir = "/tmp";
        file::writeAtomic(at("notes.txt"), "some notes");
        file::writeAtomic(at("chart.png"), std::string(64, 'x'));
        file::makeDirs(at("sub"));
    }
    ~Files() {
        for (const char *f : {"notes.txt", "chart.png", "copy.txt", "sub"})
            file::remove(at(f));
        file::remove(dir);
    }
    std::string at(const char *rel) const { return file::join(dir, rel); }
};

const Message *lastMessage(Store &st, ConvRef c) {
    const auto &ms = st.conversation(c).messages;
    return ms.empty() ? nullptr : &ms.back();
}

// A plat drop event over a window point, carrying file:// URIs.
plat::Event
dropEvent(ui::Window &w, plat::EventType t, ui::PointF at, std::vector<std::string> uris) {
    plat::Event e;
    e.type       = t;
    e.window     = &w.native();
    e.pos        = {at.x, at.y};
    e.dropAction = plat::DropAction::Copy;
    e.items      = {{"text/uri-list", {}}};
    e.uris       = std::move(uris);
    return e;
}

} // namespace

TEST("menus: channel, DM, group DM and workspace menus, item by item") {
    Harness       h;
    shell::Menus &m = h.sh->menus();
    // conv_list_widget.cpp showChannelContextMenu
    CHECK_STR(
        labels(m.chatItems(h.conv("C0ENG"))),
        "Star channel|Move to section|-|Notify you about…|All new posts(on)|Just mentions|"
        "Mute and hide|-|Channel details|-|"
        "Leave channel"
    );
    const auto eng = m.chatItems(h.conv("C0ENG"));
    CHECK(eng[3].header);
    CHECK(eng[4].icon == uint16_t(gfx::Icon::Bell) && eng[6].icon == uint16_t(gfx::Icon::BellOff));
    CHECK(eng[0].icon == ui::Button::kNoIcon);
    CHECK(eng.back().danger);
    CHECK(
        labels(m.chatItems(h.conv("C0GENERAL"))).rfind("Unstar channel|Move to section|-|", 0) == 0
    );
    // showDmContextMenu (not an agent session)
    CHECK_STR(
        labels(m.chatItems(h.conv("D0MIRA"))),
        "Star conversation|Move to section|-|Mute|-|Close conversation"
    );
    // Not red: its next message brings it back (Store::addMessage).
    CHECK_FALSE(m.chatItems(h.conv("D0MIRA")).back().danger);
    // An app's DM (Agents & apps): that list is shown or hidden as a whole.
    {
        const model::UserRef u = h.store.conversation(h.conv("D0MIRA")).dmUser;
        h.store.user(u).bot    = true;
        CHECK_STR(
            labels(m.chatItems(h.conv("D0MIRA"))), "Star conversation|Move to section|-|Mute"
        );
        h.store.user(u).bot = false;
    }
    // showMpdmContextMenu
    CHECK_STR(
        labels(m.chatItems(h.conv("G0TRIO"))),
        "Name conversation…|-|Star conversation|Move to section|-|Notify you about…|"
        "All new posts(on)|"
        "Just mentions|Mute and hide|-|Leave conversation"
    );
    // main_window.cpp showWorkspaceMenu (me is not an admin: no "Workspace admin").
    // No sign-in yet: "Log out" shows, disabled.
    CHECK_STR(labels(m.workspaceItems()), "Change icon…|Mute|Log out from Lumen Studio(off)");
    CHECK(m.workspaceItems().back().danger);
    h.store.user(h.store.me).admin = true;
    CHECK(labels(m.workspaceItems()).rfind("Change icon…", 0) == 0); // no team URL, no item
    h.store.workspaceUrl = "https://lumen.slack.com/";
    CHECK(labels(m.workspaceItems()).rfind("Workspace admin|Change icon…", 0) == 0);
    // Muted: "Mute and hide" is the checked level; a muted DM offers Unmute.
    h.backend.setMuted(h.conv("C0ENG"), true);
    CHECK(m.chatItems(h.conv("C0ENG"))[6].checked);
    h.backend.setMuted(h.conv("D0MIRA"), true);
    CHECK_STR(
        labels(m.chatItems(h.conv("D0MIRA"))),
        "Star conversation|Move to section|-|Unmute|-|Close conversation"
    );
}

TEST("menus: conversation actions go through the backend") {
    Harness       h;
    shell::Menus &m   = h.sh->menus();
    const ConvRef eng = h.conv("C0ENG");
    m.run(shell::Menus::kStar, eng);
    CHECK(h.store.conversation(eng).starred);
    m.run(shell::Menus::kUnstar, eng);
    CHECK_FALSE(h.store.conversation(eng).starred);
    m.run(shell::Menus::kNotifyMentions, eng);
    CHECK(h.store.conversation(eng).notify == NotifyLevel::Mentions);
    CHECK(m.chatItems(eng)[5].checked);
    m.run(shell::Menus::kNotifyMute, eng); // "Mute and hide" = muted
    CHECK(h.store.conversation(eng).muted);
    m.run(shell::Menus::kNotifyAll, eng); // any level unmutes
    CHECK_FALSE(h.store.conversation(eng).muted);
    CHECK(h.store.conversation(eng).notify == NotifyLevel::All);
    const ConvRef mira = h.conv("D0MIRA");
    m.run(shell::Menus::kMute, mira);
    CHECK(h.store.conversation(mira).muted);
    m.run(shell::Menus::kUnmute, mira);
    CHECK_FALSE(h.store.conversation(mira).muted);

    // Leaving the open conversation moves to its neighbour, and the row goes.
    const ConvRef design = h.conv("C0DESIGN");
    REQUIRE(h.sh->current() == design);
    const auto order = h.sh->sidebar().order();
    const auto it    = std::find(order.begin(), order.end(), design);
    REQUIRE(it + 1 != order.end());
    const ConvRef next = *(it + 1);
    m.run(shell::Menus::kLeave, design);
    pump();
    CHECK_FALSE(h.store.conversation(design).member);
    CHECK_FALSE(h.sh->sidebar().rowState(design).exists);
    CHECK(h.sh->current() == next);
    // "Close conversation" on a DM: off the list.
    m.run(shell::Menus::kLeave, mira);
    pump();
    CHECK_FALSE(h.store.conversation(mira).member);
    CHECK_FALSE(h.sh->sidebar().rowState(mira).exists);
    // A group DM's local name ("Name conversation…"): the dialog saves it.
    const ConvRef trio = h.conv("G0TRIO");
    m.run(shell::Menus::kRename, trio);
    pump();
    REQUIRE(h.win->topPopup() != nullptr);
    CHECK(h.win->topPopup()->place() == ui::Popup::Place::Fill); // an in-window dialog
    plat::Event te;
    te.type   = plat::EventType::TextInput;
    te.window = &h.win->native();
    te.text   = "Crit crew";
    h.win->handle(te);
    for (plat::Key k : {plat::Key::Enter}) {
        app().platform().testHooks()->injectKey(h.win->native(), k, true);
        app().platform().testHooks()->injectKey(h.win->native(), k, false);
    }
    pump();
    CHECK_STR(h.store.displayName(trio), "Crit crew");
    CHECK(labels(m.chatItems(trio)).rfind("Rename conversation…|", 0) == 0);
}

TEST("menus: workspace actions") {
    Harness       h;
    shell::Menus &m = h.sh->menus();
    std::string   opened;
    h.ctx.openUrl                  = [&](const std::string &u) { opened = u; };
    h.store.user(h.store.me).admin = true;
    h.store.workspaceUrl           = "https://lumen.slack.com/";
    m.run(shell::Menus::kWorkspaceAdmin, 0);
    CHECK_STR(opened, h.store.workspaceLink() + "admin/settings");
    m.run(shell::Menus::kMuteWorkspace, 0);
    CHECK(h.store.workspaceMuted);
    CHECK_STR(m.workspaceItems()[2].label, "Unmute");
    m.run(shell::Menus::kUnmuteWorkspace, 0);
    CHECK_FALSE(h.store.workspaceMuted);
}

TEST("menus: an untouched conversation follows the default level; All opts it back in") {
    Harness       h;
    shell::Menus &m   = h.sh->menus();
    const ConvRef rel = h.conv("C0RELEASES"); // unread, no mention
    CHECK(h.store.conversation(rel).notify == NotifyLevel::Default);
    CHECK(m.chatItems(rel)[4].checked); // "All new posts", Settings' default
    CHECK(h.sh->sidebar().rowState(rel).dot);
    h.settings.notifyLevel = 1; // Settings → "Just mentions"
    h.sh->applySettings();
    pump();
    CHECK(m.chatItems(rel)[5].checked); // the effective level is ticked
    CHECK_FALSE(h.sh->sidebar().rowState(rel).dot);
    m.run(shell::Menus::kNotifyAll, rel);
    pump();
    CHECK(h.store.conversation(rel).notify == NotifyLevel::All);
    CHECK(m.chatItems(rel)[4].checked);
    CHECK(h.sh->sidebar().rowState(rel).dot); // explicit "All new posts" wins
}

TEST("attention: the rail, tray and badge count unread DMs, mentions and chats") {
    Harness       h;
    const auto    now = h.backend.nowSecs();
    const ConvRef eng = h.conv("C0ENG"), rel = h.conv("C0RELEASES"), mira = h.conv("D0MIRA");
    auto          count = [&](NotifyLevel fallback) {
        return shell::workspaceAttention(h.store, fallback, now);
    };
    const shell::Attention a = count(NotifyLevel::All);
    CHECK(a.important == 3 && a.unread);
    // "Just mentions" by default: channels only count their mentions, no blue.
    h.backend.markRead(mira, h.store.conversation(mira).latest);
    h.backend.markRead(eng, h.store.conversation(eng).latest);
    CHECK(count(NotifyLevel::All).unread);
    CHECK_FALSE(count(NotifyLevel::Mentions).unread);
    // "Nothing" counts for nothing; neither does a channel I left.
    h.backend.setNotifyLevel(rel, NotifyLevel::Nothing);
    CHECK_FALSE(count(NotifyLevel::All).unread);
    h.backend.setNotifyLevel(rel, NotifyLevel::Default);
    h.store.updateConversation(rel, [](model::Conversation &c) { c.member = false; });
    CHECK_FALSE(count(NotifyLevel::All).unread);
    h.store.updateConversation(rel, [](model::Conversation &c) { c.member = true; });
    // Idle past the 30-day notification window.
    CHECK_FALSE(shell::workspaceAttention(h.store, NotifyLevel::All, now + 40 * 86400).unread);
}

TEST("sidebar: a muted conversation shows a bell-off, so its row says why it stays quiet") {
    Harness       h;
    const ConvRef rel = h.conv("C0RELEASES"), mira = h.conv("D0MIRA");
    pump();
    REQUIRE(h.sh->sidebar().rowState(rel).exists);
    CHECK_FALSE(h.sh->sidebar().rowState(rel).muted);
    CHECK_FALSE(h.sh->sidebar().rowState(mira).muted);
    // A channel set to "Nothing": the bell-off, and no badge beside it.
    h.backend.setNotifyLevel(rel, NotifyLevel::Nothing);
    pump();
    CHECK(h.sh->sidebar().rowState(rel).muted);
    CHECK(h.sh->sidebar().rowState(rel).badge == 0);
    // Back to its default: gone.
    h.backend.setNotifyLevel(rel, NotifyLevel::Default);
    pump();
    CHECK_FALSE(h.sh->sidebar().rowState(rel).muted);
    // A muted DM (the service's own mute) shows it too.
    h.store.updateConversation(mira, [](model::Conversation &c) { c.muted = true; });
    pump();
    CHECK(h.sh->sidebar().rowState(mira).muted);
    h.store.updateConversation(mira, [](model::Conversation &c) { c.muted = false; });
    pump();
    CHECK_FALSE(h.sh->sidebar().rowState(mira).muted);
}

TEST("attention: the app icon badge, DMs and mentions only or all unread") {
    Harness          h;
    plat::TestHooks *hooks = app().platform().testHooks();
    REQUIRE(hooks != nullptr);
    // Unread changes are recounted after a 50 ms settle (Shell::attentionSoon).
    auto settles = [](const prim::Fn<bool()> &done) {
        for (int i = 0; i < 400 && !done(); ++i)
            app().pump(5);
        return done();
    };
    CHECK(settles([&] { return hooks->badgeCount() == 3; })); // the fixture's DMs and mentions
    CHECK_FALSE(hooks->badgeDot());
    // Read every DM and mention: other channels stay unread.
    for (ConvRef c = 0; c < h.store.conversationCount(); ++c) {
        const model::Conversation &cv = h.store.conversation(c);
        if (cv.unread && (cv.isDirect() || cv.mentions))
            h.backend.markRead(c, cv.latest);
    }
    CHECK(settles([&] { return hooks->badgeCount() == 0; }));
    CHECK_FALSE(hooks->badgeDot()); // "Direct messages and mentions only", the default
    h.settings.badgeLevel = 0;      // Settings → "All unread messages"
    h.sh->applySettings();
    CHECK(settles([&] { return hooks->badgeDot(); }));
    CHECK(hooks->badgeCount() == 0);
    // Everything read: nothing at all.
    for (ConvRef c = 0; c < h.store.conversationCount(); ++c)
        if (h.store.conversation(c).unread)
            h.backend.markRead(c, h.store.conversation(c).latest);
    CHECK(settles([&] { return !hooks->badgeDot(); }));
    CHECK(hooks->badgeCount() == 0);
}

TEST("menus: a sidebar row's menu works from the keyboard") {
    Harness h;
    h.sh->menus().showChat(h.conv("C0ENG"), {100, 100});
    pump();
    REQUIRE(h.win->topPopup() != nullptr);
    // Star channel, Move to section, then the three levels (the header is
    // skipped): Just mentions.
    for (plat::Key k :
         {plat::Key::Down, plat::Key::Down, plat::Key::Down, plat::Key::Down, plat::Key::Enter}) {
        app().platform().testHooks()->injectKey(h.win->native(), k, true);
        app().platform().testHooks()->injectKey(h.win->native(), k, false);
    }
    pump();
    CHECK(h.store.conversation(h.conv("C0ENG")).notify == NotifyLevel::Mentions);
    CHECK(h.win->topPopup() == nullptr);
}

TEST("profile card: a hover card — delay, grace period, Message") {
    Harness              h;
    shell::ProfileCards &pc   = h.sh->profiles();
    const UserRef        yuki = h.store.findUser("U0YUKI");
    pc.hover(yuki, {400, 400, 36, 36}, shell::ProfileCards::Hover);
    CHECK(pc.card() == nullptr); // 300 ms first
    for (int i = 0; i < 200 && !pc.card(); ++i)
        app().pump(5);
    REQUIRE(pc.card() != nullptr);
    CHECK(pc.card()->user() == yuki);
    CHECK_FALSE(pc.card()->modal()); // no focus grab
    // Beside the avatar: its left edge 16 px before the avatar's, above it.
    const ui::RectF r = pc.card()->windowRect();
    CHECK(r.x > 383 && r.x < 385);
    CHECK(r.y + r.h <= 400);
    // Leaving hides it after the grace period, unless the pointer comes back.
    pc.hover(yuki, {400, 400, 36, 36}, shell::ProfileCards::Leave);
    pc.cancelHide();
    pump();
    CHECK(pc.card() != nullptr);
    pc.scheduleHide();
    for (int i = 0; i < 200 && pc.card(); ++i)
        app().pump(5);
    CHECK(pc.card() == nullptr);
    // A click shows it at once; "Message" opens (here: creates) the DM.
    pc.hover(yuki, {400, 400, 36, 36}, shell::ProfileCards::Click);
    REQUIRE(pc.card() != nullptr);
    pump();
    const ui::RectF b  = pc.card()->messageButton();
    const ui::RectF cr = pc.card()->windowRect();
    auto           *th = app().platform().testHooks();
    th->injectPointerMove(h.win->native(), {cr.x + b.x + 10, cr.y + b.y + 10});
    th->injectButton(h.win->native(), plat::Button::Left, true);
    th->injectButton(h.win->native(), plat::Button::Left, false);
    for (int i = 0; i < 100 && h.store.conversation(h.sh->current()).dmUser != yuki; ++i)
        app().pump(5);
    CHECK(h.store.conversation(h.sh->current()).dmUser == yuki);
    pump();
    CHECK(pc.card() == nullptr);
}

TEST("composer: editing a message saves through the backend and gives the draft back") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    auto         &c      = h.sh->composer();
    bool          sent   = false;
    h.backend.send(
        design, "*bold* and <@U0MIRA> <https://x.test|link>", 0, [&](bool ok, const std::string &) {
            sent = ok;
        }
    );
    for (int i = 0; i < 200 && !sent; ++i)
        app().pump(5);
    const Ts mine = h.store.conversation(design).messages.back().ts;
    c.edit().insertText("half a thought");
    c.beginEdit(mine);
    CHECK(c.editing() == mine);
    // The message comes back with its marks, mention and link.
    CHECK_STR(c.mrkdwn(), "*bold* and <@U0MIRA> <https://x.test|link>");
    c.edit().insertText("!");
    CHECK(c.send());
    CHECK_STR(
        h.store.findMessage(design, mine)->text, "*bold* and <@U0MIRA> <https://x.test|link>!"
    );
    CHECK(h.store.findMessage(design, mine)->edited);
    CHECK(c.editing() == 0);
    CHECK_STR(c.edit().text(), "half a thought");
    // Escape cancels; someone else's message cannot be edited.
    c.beginEdit(mine);
    c.endEdit();
    CHECK_STR(c.edit().text(), "half a thought");
    c.beginEdit(h.store.conversation(design).messages.front().ts);
    CHECK(c.editing() == 0);
    // Direct beginEdit() (shell.cpp's onEdit path) must reject what editLast()
    // already filters out: a still-pending send, and a subtype/system message.
    h.store.conversation(design).messages.back().pending = true;
    c.beginEdit(mine);
    CHECK(c.editing() == 0);
    h.store.conversation(design).messages.back().pending          = false;
    h.store.conversation(design).messages.back().extras().subtype = "channel_join";
    c.beginEdit(mine);
    CHECK(c.editing() == 0);
    // A reply also sent to the channel is still the user's own words.
    h.store.conversation(design).messages.back().extras().subtype = "thread_broadcast";
    c.beginEdit(mine);
    CHECK(c.editing() == mine);
    c.endEdit();
}

// ── Markdown formatting (Settings → Appearance) ─────────────────────────────

TEST("composer: in Markdown formatting *x* goes out as italic, **x** as bold") {
    Harness       h;
    const ConvRef design          = h.conv("C0DESIGN");
    auto         &c               = h.sh->composer();
    h.settings.markdownFormatting = true;
    h.sh->applySettings();
    const size_t before = h.store.conversation(design).messages.size();
    c.edit().insertText("*it* and **bold**, ***both*** `*code*`");
    CHECK(c.send());
    for (int i = 0; i < 200 && h.store.conversation(design).messages.size() == before; ++i)
        app().pump(5);
    REQUIRE(h.store.conversation(design).messages.size() == before + 1);
    CHECK_STR(
        h.store.conversation(design).messages.back().text, "_it_ and *bold*, *_both_* `*code*`"
    );
    // Slack's formatting again: *x* is bold, as before.
    h.settings.markdownFormatting = false;
    h.sh->applySettings();
    c.edit().insertText("*bold*");
    CHECK(c.send());
    for (int i = 0; i < 200 && h.store.conversation(design).messages.size() == before + 1; ++i)
        app().pump(5);
    CHECK_STR(h.store.conversation(design).messages.back().text, "*bold*");
}

TEST("composer: in Markdown formatting an edit shows **bold** and saves the same mrkdwn") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    auto         &c      = h.sh->composer();
    bool          sent   = false;
    h.backend.send(design, "*bold* _it_ <@U0MIRA>", 0, [&](bool ok, const std::string &) {
        sent = ok;
    });
    for (int i = 0; i < 200 && !sent; ++i)
        app().pump(5);
    const Ts mine                 = h.store.conversation(design).messages.back().ts;
    h.settings.markdownFormatting = true;
    h.sh->applySettings();
    c.beginEdit(mine);
    CHECK_STR(c.edit().text(), "**bold** _it_ @Mira Okafor");
    c.edit().insertText(" *new*");
    CHECK(c.send());
    pump();
    CHECK_STR(h.store.findMessage(design, mine)->text, "*bold* _it_ <@U0MIRA> _new_");
}

TEST("composer: the Bold and Italic buttons type the formatting's marks") {
    Harness h;
    auto   &c = h.sh->composer();
    c.edit().insertText("x");
    c.edit().selectAll();
    c.button(shell::shortcuts::Id::Bold)->onClick();
    CHECK_STR(c.edit().text(), "*x*");
    h.settings.markdownFormatting = true;
    h.sh->applySettings();
    c.edit().clear();
    c.edit().insertText("x");
    c.edit().selectAll();
    c.button(shell::shortcuts::Id::Bold)->onClick();
    CHECK_STR(c.edit().text(), "**x**");
    c.edit().clear();
    c.edit().insertText("y");
    c.edit().selectAll();
    c.button(shell::shortcuts::Id::Italic)->onClick();
    CHECK_STR(c.edit().text(), "*y*");
    CHECK_STR(mrkdwn::compose(c.mrkdwn()).mrkdwn, "_y_");
}

TEST("settings: switching the formatting rewrites what is typed and the drafts") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN"), eng = h.conv("C0ENG");
    auto         &c = h.sh->composer();
    c.edit().insertText("*bold* draft _it_");
    h.sh->open(eng); // stashed
    c.edit().insertText("*typed* 2 * 3");
    h.settings.markdownFormatting = true;
    h.sh->applySettings();
    CHECK_STR(c.edit().text(), "**typed** 2 * 3");
    CHECK_STR(mrkdwn::compose(c.mrkdwn()).mrkdwn, "*typed* 2 * 3");
    h.sh->open(design);
    CHECK_STR(c.edit().text(), "**bold** draft _it_");
    CHECK_STR(mrkdwn::compose(c.mrkdwn()).mrkdwn, "*bold* draft _it_");
    // A draft typed in Markdown's formatting, back to Slack's.
    c.edit().clear();
    c.edit().insertText("*it* **bold**");
    h.settings.markdownFormatting = false;
    h.sh->applySettings();
    CHECK_STR(c.edit().text(), "_it_ **bold**");
    CHECK_STR(mrkdwn::compose(c.mrkdwn()).mrkdwn, "_it_ *bold*");
    // **x** is bold in Slack's formatting too: that draft stays as it is.
    h.sh->open(eng);
    CHECK_STR(c.edit().text(), "**typed** 2 * 3");
    CHECK_STR(mrkdwn::compose(c.mrkdwn()).mrkdwn, "*typed* 2 * 3");
}

TEST("files: the attach button asks the OS dialog, chips show, send carries the files") {
    Harness h;
    Files   f;
    auto   &c = h.sh->composer();
    REQUIRE(hooks().fileDialogRespond({f.at("notes.txt"), f.at("chart.png")}));
    c.chooseAttachments();
    pump();
    plat::FileDialogDesc d;
    REQUIRE(hooks().lastFileDialog(&d));
    CHECK(d.mode == plat::FileDialogDesc::Mode::OpenMultiple);
    CHECK(d.parent == &h.win->native()); // parented to the main window
    const std::vector<std::string> want = {f.at("notes.txt"), f.at("chart.png")};
    CHECK(c.attachments() == want);
    CHECK(c.attachmentStrip()->visible());
    CHECK(c.attachmentStrip()->childCount() == 2);
    // Folders and duplicates are not attached.
    CHECK(c.addAttachments({f.at("sub"), f.at("notes.txt"), f.at("missing")}) == 0);
    // Remove one with its chip's "x" path, send the other with no text.
    c.removeAttachment(1);
    CHECK(c.attachments().size() == 1);
    const ConvRef conv = h.conv("C0DESIGN");
    CHECK(c.send());
    CHECK(c.attachments().empty());
    CHECK_FALSE(c.attachmentStrip()->visible());
    const Message *m = lastMessage(h.store, conv);
    REQUIRE(m);
    CHECK(m->user == h.store.me);
    REQUIRE(m->files().size() == 1);
    CHECK_STR(m->files()[0].name, "notes.txt");
    CHECK(m->files()[0].size == 10);
    CHECK_STR(m->files()[0].path, f.at("notes.txt"));
}

TEST("files: a cancelled dialog attaches nothing") {
    Harness h;
    REQUIRE(hooks().fileDialogRespond({}));
    h.sh->composer().chooseAttachments();
    pump();
    CHECK(h.sh->composer().attachments().empty());
}

#if defined(MSGA_FREEDESKTOP) || defined(MSGA_PORT) // the in-app browser: not on Windows/macOS
TEST("files: no OS dialog shows the in-app browser, which answers the same way") {
    Harness h;
    Files   f;
    REQUIRE(hooks().setFileDialogAvailable(false));
    std::optional<std::vector<std::string>> got;
    screens::pickFiles(h.ctx, [&](std::vector<std::string> p) { got = std::move(p); });
    pump();
    auto *b = static_cast<ui::FileBrowser *>(h.win->topPopup());
    REQUIRE(b);
    CHECK(b->setDir(f.dir));
    const int i = b->find("notes.txt");
    REQUIRE(i >= 0);
    b->select(i);
    CHECK(b->accept());
    pump();
    REQUIRE(got.has_value());
    CHECK(*got == std::vector<std::string>{f.at("notes.txt")});
    CHECK(h.win->topPopup() == nullptr);
    // Every mode falls back: a folder too.
    std::string folder = "unset";
    screens::pickFolder(h.ctx, [&](std::string p) { folder = std::move(p); }, f.dir);
    pump();
    b = static_cast<ui::FileBrowser *>(h.win->topPopup());
    REQUIRE(b);
    CHECK_STR(b->dir(), f.dir);
    b->cancel();
    pump();
    CHECK(folder.empty());
    hooks().setFileDialogAvailable(true);
}
#endif

TEST("files: save as suggests the name in Downloads and answers the path") {
    Harness h;
    Files   f;
    // A change of the setting forgets earlier cases' last save.
    screens::setDownloadsFolder(f.dir);
    screens::setDownloadsFolder({});
    const std::string dest = f.at("copy.txt");
    REQUIRE(hooks().fileDialogRespond({dest}));
    std::optional<std::string> got;
    screens::saveFile(h.ctx, "report.txt", [&](std::string p) { got = std::move(p); });
    pump();
    plat::FileDialogDesc d;
    REQUIRE(hooks().lastFileDialog(&d));
    CHECK(d.mode == plat::FileDialogDesc::Mode::Save);
    CHECK_STR(d.suggestedName, "report.txt");
    CHECK_STR(d.initialDir, app().platform().standardDir(plat::StandardDir::Downloads));
    REQUIRE(got.has_value());
    CHECK_STR(*got, dest);
    // Cancel: "".
    REQUIRE(hooks().fileDialogRespond({}));
    got.reset();
    screens::saveFile(h.ctx, "report.txt", [&](std::string p) { got = std::move(p); });
    pump();
    REQUIRE(got.has_value());
    CHECK(got->empty());
    // That cancel started where the save before it went; so does the next.
    REQUIRE(hooks().lastFileDialog(&d));
    CHECK_STR(d.initialDir, f.dir);
    REQUIRE(hooks().fileDialogRespond({}));
    screens::saveFile(h.ctx, "report.txt", [](std::string) {}, "Save thread");
    pump();
    REQUIRE(hooks().lastFileDialog(&d));
    CHECK_STR(d.initialDir, f.dir);
    CHECK_STR(d.title, "Save thread");
    // A chosen downloads folder wins over the last save, while it exists.
    screens::setDownloadsFolder(f.at("sub"));
    CHECK_STR(screens::downloadsFolder(h.ctx), f.at("sub"));
    REQUIRE(hooks().fileDialogRespond({}));
    screens::saveFile(h.ctx, "report.txt", [](std::string) {});
    pump();
    REQUIRE(hooks().lastFileDialog(&d));
    CHECK_STR(d.initialDir, f.at("sub"));
    screens::setDownloadsFolder(f.at("missing"));
    CHECK_STR(
        screens::downloadsFolder(h.ctx), app().platform().standardDir(plat::StandardDir::Downloads)
    );
    screens::setDownloadsFolder({});
}

TEST("files: pick folder answers one folder") {
    Harness h;
    Files   f;
    REQUIRE(hooks().fileDialogRespond({f.at("sub")}));
    std::string got = "unset";
    screens::pickFolder(h.ctx, [&](std::string p) { got = std::move(p); });
    pump();
    plat::FileDialogDesc d;
    REQUIRE(hooks().lastFileDialog(&d));
    CHECK(d.mode == plat::FileDialogDesc::Mode::PickFolder);
    CHECK_STR(got, f.at("sub"));
}

TEST("files: attachments are part of the draft") {
    Harness h;
    Files   f;
    auto   &c = h.sh->composer();
    c.addAttachments({f.at("notes.txt")});
    h.sh->open(h.conv("C0RANDOM"));
    pump();
    CHECK(c.attachments().empty());
    h.sh->open(h.conv("C0DESIGN"));
    pump();
    CHECK(c.attachments() == std::vector<std::string>{f.at("notes.txt")});
}

TEST("files: dropping files on the composer or the message list attaches them") {
    Harness           h;
    Files             f;
    auto             &c = h.sh->composer();
    ui::RectF         r = c.windowRect();
    ui::PointF        p{r.x + r.w / 2, r.y + r.h / 2};
    const std::string uri = base::test::fileUri(f.at("notes.txt"));
    // DropEnter is accepted (Copy), the Drop adds the file.
    h.win->handle(dropEvent(*h.win, plat::EventType::DropEnter, p, {}));
    h.win->handle(dropEvent(*h.win, plat::EventType::Drop, p, {uri}));
    pump();
    CHECK(c.attachments() == std::vector<std::string>{f.at("notes.txt")});
#ifdef MSGA_HAVE_MESSAGES
    // Over the message list, through Context::attachFiles; the name is
    // percent-encoded in the URI.
    file::writeAtomic(f.at("a b.txt"), "x");
    ui::PointF above{r.x + r.w / 2, r.y - 120};
    h.win->handle(dropEvent(*h.win, plat::EventType::DropEnter, above, {}));
    h.win->handle(
        dropEvent(*h.win, plat::EventType::Drop, above, {base::test::fileUri(f.dir + "/a%20b.txt")})
    );
    pump();
    CHECK(c.attachments().size() == 2);
    CHECK(c.attachments().size() == 2 && c.attachments()[1] == f.at("a b.txt"));
    file::remove(f.at("a b.txt"));
#endif
    // Non-file URIs are ignored.
    h.win->handle(dropEvent(*h.win, plat::EventType::Drop, p, {"https://example.com/x"}));
    pump();
    CHECK(c.attachments().size() >= 1);
}

TEST("files: dropped URIs decode to local paths") {
    plat::Event e;
    e.uris = {
        "file:///tmp/a%20b.txt",
        "file://localhost/tmp/c.txt",
        "https://x.test/y",
        "file:///%E2%9C%93"
    };
    const auto                     p    = screens::droppedFiles(&e);
    const std::vector<std::string> want = {"/tmp/a b.txt", "/tmp/c.txt", "/\xE2\x9C\x93"};
    CHECK(p == want);
    CHECK(screens::dragOffersFiles(&e));
    plat::Event text;
    text.items = {{"text/plain;charset=utf-8", {}}};
    CHECK_FALSE(screens::dragOffersFiles(&text));
}

TEST("drafts: files are stashed with the text") {
    Store                        store;
    shell::DraftStash            d;
    const shell::DraftStash::Key k{3, 0};
    d.setStoreOf([&store](const std::string &) { return &store; });
    d.stash(k, "", {"/tmp/a"});
    CHECK(d.has(k));
    CHECK(d.files(k) == std::vector<std::string>{"/tmp/a"});
    d.stash(k, "", {});
    CHECK_FALSE(d.has(k));
}

TEST("drafts: a message put back goes in front, its files join") {
    Store                        ws, other;
    shell::DraftStash            d;
    const shell::DraftStash::Key k{3, 0};
    d.setScope("ws");
    d.setStoreOf([&](const std::string &scope) { return scope == "ws" ? &ws : &other; });
    d.putBack("ws", k, "lost", {"/tmp/a"});
    CHECK_STR(d.get(k), "lost");
    d.putBack("ws", k, "first", {"/tmp/a", "/tmp/b"});
    CHECK(d.get(k).find("first") < d.get(k).find("lost"));
    CHECK((d.files(k) == std::vector<std::string>{"/tmp/a", "/tmp/b"}));
    // Another workspace's draft, not this one's.
    d.putBack("other", k, "x", {});
    CHECK(d.get(k).find('x') == std::string::npos);
}

// ── Dialogs and the undo toast ──────────────────────────────────────────────

namespace {

void typeInto(ui::Window &w, const char *text) {
    plat::Event te;
    te.type   = plat::EventType::TextInput;
    te.window = &w.native();
    te.text   = text;
    w.handle(te);
    pump(2);
}

void press(ui::Window &w, plat::Key k) {
    app().platform().testHooks()->injectKey(w.native(), k, true);
    app().platform().testHooks()->injectKey(w.native(), k, false);
    pump(2);
}

// The text a forward posts for `m` of `conv`: its lines quoted under a line
// naming its author and, for a public channel, the conversation, with
// `comment` above it when there is one. `text` stands for `m.text` when the
// message crossed to another workspace (its portable mrkdwn).
std::string asForwardLines(
    const Store     &st,
    ConvRef          conv,
    const Message   &m,
    std::string_view text,
    std::string_view comment = {}
) {
    std::string out = comment.empty() ? std::string() : str::concat({comment, "\n\n"});
    // Only a public channel is named.
    out += str::concat(
        {"> *",
         st.user(m.user).label(),
         st.conversation(conv).kind == ConvKind::Channel
             ? str::concat({"* wrote in #", st.displayName(conv), ":"})
             : std::string("* wrote:")}
    );
    for (size_t at = 0; at < text.size();) {
        const size_t           nl   = text.find('\n', at);
        const size_t           end  = nl == std::string_view::npos ? text.size() : nl;
        const std::string_view line = text.substr(at, end - at);
        out += line.empty() ? std::string("\n>") : str::concat({"\n> ", line});
        at = end + 1;
    }
    return out;
}

// A message's own text, as it goes to its own workspace.
std::string
asForward(const Store &st, ConvRef conv, const Message &m, std::string_view comment = {}) {
    return asForwardLines(st, conv, m, m.text, comment);
}

} // namespace

TEST("forward: pick a channel, add a comment, the message is re-posted there") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN"), general = h.conv("C0GENERAL");
    const Ts      ts = h.store.conversation(design).messages.back().ts;
    REQUIRE(h.ctx.forwardMessage);
    h.ctx.forwardMessage(design, ts, {});
    pump();
    auto *dlg = static_cast<ui::Dialog *>(h.win->topPopup());
    REQUIRE(dlg != nullptr);
    typeInto(*h.win, "#gen");        // "#": channels only
    press(*h.win, plat::Key::Enter); // the first match
    const size_t                     before = h.store.conversation(general).messages.size();
    // Enter in the dialog's composer forwards.
    prim::Fn<ui::View *(ui::View *)> byName = [&](ui::View *v) -> ui::View * {
        if (v->accessibleName() == "Add a message, if you'd like.")
            return v;
        for (size_t i = 0; i < v->childCount(); ++i)
            if (ui::View *f = byName(v->child(i)))
                return f;
        return nullptr;
    };
    ui::View *comment = byName(dlg);
    REQUIRE(comment != nullptr);
    comment->focus();
    typeInto(*h.win, "fyi");
    press(*h.win, plat::Key::Enter);
    pump();
    REQUIRE(h.store.conversation(general).messages.size() == before + 1);
    CHECK_STR(
        h.store.conversation(general).messages.back().text,
        asForward(h.store, design, h.store.conversation(design).messages.back(), "fyi")
    );
    CHECK(h.store.conversation(general).messages.back().user == h.store.me);

    // The comment is converted like any message: in Markdown's formatting
    // **x** is bold and *x* italic.
    h.settings.markdownFormatting = true;
    h.sh->applySettings();
    h.ctx.forwardMessage(design, ts, {});
    pump();
    dlg = static_cast<ui::Dialog *>(h.win->topPopup());
    REQUIRE(dlg != nullptr);
    typeInto(*h.win, "#gen");
    press(*h.win, plat::Key::Enter);
    comment = byName(dlg);
    REQUIRE(comment != nullptr);
    comment->focus();
    typeInto(*h.win, "**fyi** *now*");
    press(*h.win, plat::Key::Enter);
    pump();
    REQUIRE(h.store.conversation(general).messages.size() == before + 2);
    CHECK_STR(
        h.store.conversation(general).messages.back().text,
        asForward(h.store, design, h.store.conversation(design).messages.back(), "*fyi* _now_")
    );
}

// The quote itself: every line of the message under one quote mark, a blank
// line kept a bare ">" so the quote does not end there, and a line that is
// already a quote nested inside it.
TEST("forward: the text is quoted, under its author's and the channel's names") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN"), general = h.conv("C0GENERAL");
    Message       m;
    m.ts   = h.store.conversation(design).messages.back().ts + 1000;
    m.user = h.store.findUser("U0MIRA");
    m.text = "one\n\ntwo\n> quoted already";
    h.store.addMessage(design, std::move(m));
    h.ctx.forwardMessage(design, h.store.conversation(design).messages.back().ts, {});
    pump();
    auto *dlg = static_cast<ui::Dialog *>(h.win->topPopup());
    REQUIRE(dlg != nullptr);
    typeInto(*h.win, "#gen");
    press(*h.win, plat::Key::Enter);
    const size_t                     before = h.store.conversation(general).messages.size();
    prim::Fn<ui::View *(ui::View *)> byName = [&](ui::View *v) -> ui::View * {
        if (v->accessibleName() == "Forward")
            return v;
        for (size_t i = 0; i < v->childCount(); ++i)
            if (ui::View *f = byName(v->child(i)))
                return f;
        return nullptr;
    };
    auto *fwd = static_cast<ui::Clickable *>(byName(dlg));
    REQUIRE(fwd != nullptr);
    REQUIRE(fwd->enabled());
    fwd->activate();
    pump();
    REQUIRE(h.store.conversation(general).messages.size() == before + 1);
    CHECK_STR(
        h.store.conversation(general).messages.back().text,
        "> *Mira Okafor* wrote in #design:\n> one\n>\n> two\n> > quoted already"
    );
}

// Where a message was written is named only for a public channel: a private
// channel's name, or who is in a DM, stays out of the forward. A name is
// escaped, so a "<!channel>" in it can't ping the target.
TEST("forward: a private channel or DM is not named, and the author's name is escaped") {
    Harness       h;
    const ConvRef general = h.conv("C0GENERAL");
    model::User   eve;
    eve.id               = "U0EVE";
    eve.name             = "eve";
    eve.displayName      = "Eve <!channel> & co";
    const UserRef eveRef = h.store.addUser(std::move(eve));
    h.store.usersChanged();
    model::Conversation secret;
    secret.id   = "C0SECRET";
    secret.name = "secret";
    secret.kind = ConvKind::Private;
    model::Conversation dm;
    dm.id     = "D0EVE";
    dm.kind   = ConvKind::Dm;
    dm.dmUser = eveRef;
    for (const ConvRef c :
         {h.store.addConversation(std::move(secret)), h.store.addConversation(std::move(dm))}) {
        Message m;
        m.ts   = 1700000000000;
        m.user = eveRef;
        m.text = "hush";
        h.store.addMessage(c, std::move(m));
        h.ctx.forwardMessage(c, h.store.conversation(c).messages.back().ts, {});
        pump();
        auto *dlg = static_cast<ui::Dialog *>(h.win->topPopup());
        REQUIRE(dlg != nullptr);
        typeInto(*h.win, "#gen");
        press(*h.win, plat::Key::Enter);
        const size_t                     before = h.store.conversation(general).messages.size();
        prim::Fn<ui::View *(ui::View *)> byName = [&](ui::View *v) -> ui::View * {
            if (v->accessibleName() == "Forward")
                return v;
            for (size_t i = 0; i < v->childCount(); ++i)
                if (ui::View *f = byName(v->child(i)))
                    return f;
            return nullptr;
        };
        auto *fwd = static_cast<ui::Clickable *>(byName(dlg));
        REQUIRE(fwd != nullptr);
        REQUIRE(fwd->enabled());
        fwd->activate();
        pump();
        REQUIRE(h.store.conversation(general).messages.size() == before + 1);
        CHECK_STR(
            h.store.conversation(general).messages.back().text,
            "> *Eve &lt;!channel&gt; &amp; co* wrote:\n> hush"
        );
    }
}

TEST("forward: the picker matches people case-insensitively beyond ASCII") {
    Harness     h;
    model::User u;
    u.id          = "U0ORJAN";
    u.name        = "orjan";
    u.displayName = "\xC3\x96rjan Berg"; // "Örjan Berg": no DM with us yet
    h.store.addUser(std::move(u));
    h.store.usersChanged();
    const ConvRef design = h.conv("C0DESIGN");
    h.ctx.forwardMessage(design, h.store.conversation(design).messages.back().ts, {});
    pump();
    auto *dlg = static_cast<ui::Dialog *>(h.win->topPopup());
    REQUIRE(dlg != nullptr);
    prim::Fn<ui::View *(ui::View *, std::string_view)> byName =
        [&](ui::View *v, std::string_view n) -> ui::View * {
        if (v->accessibleName() == n)
            return v;
        for (size_t i = 0; i < v->childCount(); ++i)
            if (ui::View *f = byName(v->child(i), n))
                return f;
        return nullptr;
    };
    auto *fwd = byName(dlg, "Forward");
    REQUIRE(fwd != nullptr);
    CHECK_FALSE(fwd->enabled());
    typeInto(*h.win, "@\xC3\xB6rj"); // "@örj"
    press(*h.win, plat::Key::Enter); // the first match: picked
    CHECK(fwd->enabled());
    dlg->reject();
    pump();
}

TEST("forward: a person with many group DMs is still pickable as themselves") {
    Harness     h;
    model::User nora;
    nora.id          = "U0NORA";
    nora.name        = "nora";
    nora.displayName = "Nora Voss";
    h.store.addUser(std::move(nora));
    // The roster's order: group DMs first, DMs last (im.list comes last), so
    // eight group DMs with Nora come before hers.
    for (int i = 0; i < 8; ++i) {
        model::Conversation g;
        g.id      = "G0NORA" + std::to_string(i);
        g.kind    = ConvKind::Group;
        g.members = {h.store.me, h.store.findUser("U0NORA"), h.store.findUser("U0MIRA")};
        h.store.addConversation(std::move(g));
    }
    model::Conversation dm;
    dm.id                = "D0NORA";
    dm.kind              = ConvKind::Dm;
    dm.dmUser            = h.store.findUser("U0NORA");
    const ConvRef noraDm = h.store.addConversation(std::move(dm));
    h.store.usersChanged();
    const ConvRef design = h.conv("C0DESIGN");
    h.ctx.forwardMessage(design, h.store.conversation(design).messages.back().ts, {});
    pump();
    auto *dlg = static_cast<ui::Dialog *>(h.win->topPopup());
    REQUIRE(dlg != nullptr);
    prim::Fn<ui::View *(ui::View *, std::string_view)> byName =
        [&](ui::View *v, std::string_view n) -> ui::View * {
        if (v->accessibleName() == n)
            return v;
        for (size_t i = 0; i < v->childCount(); ++i)
            if (ui::View *f = byName(v->child(i), n))
                return f;
        return nullptr;
    };
    auto *fwd = static_cast<ui::Clickable *>(byName(dlg, "Forward"));
    REQUIRE(fwd != nullptr);
    typeInto(*h.win, "@nora");       // her name: the groups match too
    press(*h.win, plat::Key::Enter); // the first match: picked
    CHECK(fwd->enabled());
    fwd->activate();
    pump();
    // Her DM, not one of the groups that merely has her in it.
    CHECK(h.store.conversation(noraDm).messages.size() == 1);
    for (int i = 0; i < 8; ++i)
        CHECK(h.store.conversation(h.store.findConversation("G0NORA" + std::to_string(i)))
                  .messages.empty());
}

TEST("forward: a person with many group DMs and no DM yet is still pickable") {
    Harness     h;
    model::User nora;
    nora.id          = "U0NORA";
    nora.name        = "nora";
    nora.displayName = "Nora Voss";
    h.store.addUser(std::move(nora));
    for (int i = 0; i < 8; ++i) {
        model::Conversation g;
        g.id      = "G0NORA" + std::to_string(i);
        g.kind    = ConvKind::Group;
        g.members = {h.store.me, h.store.findUser("U0NORA"), h.store.findUser("U0MIRA")};
        h.store.addConversation(std::move(g));
    }
    h.store.usersChanged();
    const ConvRef design = h.conv("C0DESIGN");
    h.ctx.forwardMessage(design, h.store.conversation(design).messages.back().ts, {});
    pump();
    auto *dlg = static_cast<ui::Dialog *>(h.win->topPopup());
    REQUIRE(dlg != nullptr);
    prim::Fn<ui::View *(ui::View *, std::string_view)> byName =
        [&](ui::View *v, std::string_view n) -> ui::View * {
        if (v->accessibleName() == n)
            return v;
        for (size_t i = 0; i < v->childCount(); ++i)
            if (ui::View *f = byName(v->child(i), n))
                return f;
        return nullptr;
    };
    auto *fwd = static_cast<ui::Clickable *>(byName(dlg, "Forward"));
    REQUIRE(fwd != nullptr);
    typeInto(*h.win, "@nora");       // the groups match too
    press(*h.win, plat::Key::Enter); // the first match: picked
    CHECK(fwd->enabled());
    fwd->activate();
    // A DM with her is opened for it, and gets the message.
    const auto sent = [&] {
        const ConvRef c = h.store.findConversation("DU0NORA");
        return c != kNoConv && !h.store.conversation(c).messages.empty();
    };
    const double end = app().nowMs() + 3000;
    while (!sent() && app().nowMs() < end)
        app().pump(2);
    const ConvRef noraDm = h.store.findConversation("DU0NORA");
    REQUIRE(noraDm != kNoConv);
    CHECK(h.store.conversation(noraDm).messages.size() == 1);
    for (int i = 0; i < 8; ++i)
        CHECK(h.store.conversation(h.store.findConversation("G0NORA" + std::to_string(i)))
                  .messages.empty());
}

TEST("forward: the picker's field follows the theme, so its text stays readable") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    const Ts      ts     = h.store.conversation(design).messages.back().ts;
    for (const ui::ThemeMode m : {ui::ThemeMode::Dark, ui::ThemeMode::Light}) {
        app().setThemeMode(m);
        h.ctx.forwardMessage(design, ts, {});
        pump();
        auto *dlg = static_cast<ui::Dialog *>(h.win->topPopup());
        REQUIRE(dlg != nullptr);
        prim::Fn<ui::View *(ui::View *, std::string_view)> byName =
            [&](ui::View *v, std::string_view n) -> ui::View * {
            if (v->accessibleName() == n)
                return v;
            for (size_t i = 0; i < v->childCount(); ++i)
                if (ui::View *f = byName(v->child(i), n))
                    return f;
            return nullptr;
        };
        auto *field = byName(dlg, "Search channels and people\xE2\x80\xA6");
        REQUIRE(field != nullptr);
        ui::View       *box = field->parent(); // the field around the editor
        const float     sc  = h.win->scale();
        const ui::RectF r   = box->windowRect();
        uint32_t        px  = 0;
        REQUIRE(
            hooks().readPixel(h.win->native(), int((r.x + r.w / 2) * sc), int((r.y + 3) * sc), &px)
        );
        // The form's field colour, as the comment box below it: the theme's
        // text and caret sit on it, so a fixed white would hide them in dark
        // mode (and a fixed dark one in light mode).
        CHECK(px == ui::color(ui::C::FormBg));
        // Its list too: the rows' text is the theme's.
        typeInto(*h.win, "#");
        pump();
        ui::View *list = h.win->topPopup();
        REQUIRE(list != nullptr);
        REQUIRE(list != dlg);
        const ui::RectF lr = list->windowRect();
        REQUIRE(
            hooks().readPixel(
                h.win->native(), int((lr.x + lr.w - 6) * sc), int((lr.y + lr.h / 2) * sc), &px
            )
        );
        CHECK(px == ui::color(ui::C::FormBg));
        dlg->reject();
        pump();
    }
    app().setThemeMode(ui::ThemeMode::System);
}

TEST("forward: Down moves the picker's highlight and Enter takes that row") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    h.ctx.forwardMessage(design, h.store.conversation(design).messages.back().ts, {});
    pump();
    auto *dlg = static_cast<ui::Dialog *>(h.win->topPopup());
    REQUIRE(dlg != nullptr);
    typeInto(*h.win, "#");             // every channel
    REQUIRE(h.win->topPopup() != dlg); // the list, over the dialog
    auto *list = static_cast<shell::PickerList *>(h.win->topPopup());
    REQUIRE(list != nullptr);
    REQUIRE(list->count() >= 2);
    CHECK(list->current() == 0);
    press(*h.win, plat::Key::Down);
    CHECK(list->current() == 1);
    const std::string second = list->label(1);
    press(*h.win, plat::Key::Enter);
    pump();
    CHECK(h.win->topPopup() == dlg); // the list closed on the pick
    // The chip shows the second row.
    prim::Fn<bool(ui::View *)> shows = [&](ui::View *v) -> bool {
        if (v->visible() && v->accessibleName() == second)
            return true;
        for (size_t i = 0; i < v->childCount(); ++i)
            if (shows(v->child(i)))
                return true;
        return false;
    };
    CHECK(shows(dlg));
    dlg->reject();
    pump();
}

TEST("forward: Escape with the picker's list open closes both") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    h.ctx.forwardMessage(design, h.store.conversation(design).messages.back().ts, {});
    pump();
    ui::Popup *dlg = h.win->topPopup();
    REQUIRE(dlg != nullptr);
    typeInto(*h.win, "@m"); // the list opens over the dialog
    REQUIRE(h.win->topPopup() != dlg);
    press(*h.win, plat::Key::Escape);
    pump();
    CHECK(h.win->topPopup() == nullptr);
}

TEST("forward: Copy link copies the message's permalink, link or not in its text") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    const Ts      ts     = h.store.conversation(design).messages.back().ts;
    h.ctx.forwardMessage(design, ts, {});
    pump();
    auto *dlg = static_cast<ui::Dialog *>(h.win->topPopup());
    REQUIRE(dlg != nullptr);
    prim::Fn<ui::View *(ui::View *)> byName = [&](ui::View *v) -> ui::View * {
        if (v->accessibleName() == "Copy link")
            return v;
        for (size_t i = 0; i < v->childCount(); ++i)
            if (ui::View *f = byName(v->child(i)))
                return f;
        return nullptr;
    };
    auto *copy = static_cast<ui::Clickable *>(byName(dlg));
    REQUIRE(copy != nullptr);
    copy->activate();
    std::string got;
    bool        done = false;
    app().platform().requestClipboard(
        "text/plain;charset=utf-8", [&](std::optional<std::string> s) {
            got  = s.value_or("");
            done = true;
        }
    );
    for (int i = 0; i < 100 && !done; ++i)
        pump();
    REQUIRE(done);
    CHECK_STR(got, h.store.permalink(design, ts));
    dlg->reject();
    pump();
}

namespace {

// The fixture's backend with a service that hosts files: downloads wait for
// the test to answer them; what is uploaded is recorded (with the bytes the
// file had then).
class HostingFake final : public fake::FakeBackend {
public:
    using FakeBackend::FakeBackend;
    struct Download {
        std::string url, toPath;
        Done        done;
    };
    std::vector<Download>    downloads;
    std::vector<std::string> sentPaths, sentBytes;
    int                      uploads    = 0;
    bool                     fileUpload = true;

    void downloadFile(const std::string &url, std::string toPath, Done done) override {
        downloads.push_back({url, std::move(toPath), std::move(done)});
    }
    void sendWithFiles(
        ConvRef conv, std::string text, Ts threadTs, std::vector<std::string> files, Done done
    ) override {
        if (!files.empty())
            ++uploads;
        for (const std::string &p : files) {
            std::string b;
            file::readAll(p, &b);
            sentPaths.push_back(p);
            sentBytes.push_back(std::move(b));
        }
        FakeBackend::sendWithFiles(
            conv, std::move(text), threadTs, std::move(files), std::move(done)
        );
    }
    Capabilities capabilities() const override {
        Capabilities c = FakeBackend::capabilities();
        c.fileUpload   = fileUpload;
        return c;
    }
};

struct HostingHarness {
    Store       store;
    HostingFake backend{store, app().platform()};
#ifdef MSGA_HAVE_MESSAGES
    screens::ImageCache images{app().platform()};
    screens::Context    ctx{app(), store, backend, images, {}, {}, {}, {}, {}};
#else
    alignas(16) char noCache[16]{};
    screens::Context ctx{
        app(), store, backend, *reinterpret_cast<screens::ImageCache *>(noCache), {}, {}, {}, {}, {}
    };
#endif
    shell::Settings               settings;
    std::unique_ptr<ui::Window>   win;
    std::unique_ptr<shell::Shell> sh;
    ConvRef                       design = kNoConv, general = kNoConv;
    Ts                            ts = 0; // the message with the hosted file, in #design

    explicit HostingHarness(std::string text = "see this") {
        backend.setFixture(MSGA_TEST_ASSETS, base::fromLocal(2026, 9, 21, 16, 0));
        bool done = false;
        backend.connect([&](bool ok, const std::string &) { done = ok; });
        for (int i = 0; i < 200 && !done; ++i)
            app().pump(5);
        plat::WindowDesc d;
        d.size        = {1200, 800};
        d.decorations = plat::Decorations::Custom;
        win           = std::make_unique<ui::Window>(d);
        sh            = std::make_unique<shell::Shell>(ctx, *win, settings, std::string());
        design        = store.findConversation("C0DESIGN");
        general       = store.findConversation("C0GENERAL");
        Message m;
        m.ts = ts = store.conversation(design).messages.back().ts + 1000;
        m.user    = store.me;
        m.text    = std::move(text);
        File f;
        f.id       = "F0HOSTED";
        f.name     = "photo.png";
        f.mime     = "image/png";
        f.path     = "https://files.example/F0HOSTED/photo_360.png"; // a thumbnail
        f.original = "https://files.example/F0HOSTED/photo.png";
        m.extras().files.push_back(std::move(f));
        store.addMessage(design, std::move(m));
        sh->open(design);
        pump();
    }
    // Forward dialog → #general, then Forward (Enter in its composer).
    void forward() {
        ctx.forwardMessage(design, ts, {});
        pump();
        auto *dlg = static_cast<ui::Dialog *>(win->topPopup());
        REQUIRE(dlg != nullptr);
        typeInto(*win, "#gen");
        press(*win, plat::Key::Enter);
        prim::Fn<ui::View *(ui::View *)> byName = [&](ui::View *v) -> ui::View * {
            if (v->accessibleName() == "Add a message, if you'd like.")
                return v;
            for (size_t i = 0; i < v->childCount(); ++i)
                if (ui::View *f = byName(v->child(i)))
                    return f;
            return nullptr;
        };
        ui::View *comment = byName(dlg);
        REQUIRE(comment != nullptr);
        comment->focus();
        press(*win, plat::Key::Enter);
        pump();
    }
    bool waitFor(const prim::Fn<bool()> &pred) {
        for (int i = 0; i < 500 && !pred(); ++i)
            app().pump(5);
        return pred();
    }
};

bool hasJob(std::string_view what) {
    for (const std::string &d : model::jobs().descriptions())
        if (d == what)
            return true;
    return false;
}

} // namespace

TEST("forward: a hosted file is downloaded, uploaded with the message, then its copy goes") {
    HostingHarness h;
    const size_t   before = h.store.conversation(h.general).messages.size();
    h.forward();
    // The original, not the thumbnail, fetched through the backend — a job
    // the footer lists while it runs.
    REQUIRE(h.backend.downloads.size() == 1);
    CHECK_STR(h.backend.downloads[0].url, "https://files.example/F0HOSTED/photo.png");
    const std::string tmp = h.backend.downloads[0].toPath;
    CHECK_STR(std::string(file::baseName(tmp)), "photo.png");
    CHECK(hasJob("Forwarding photo.png"));
    CHECK(h.store.conversation(h.general).messages.size() == before); // nothing yet
    REQUIRE(file::writeAtomic(tmp, "the original bytes"));
    h.backend.downloads[0].done(true, {});
    CHECK_FALSE(hasJob("Forwarding photo.png"));
    REQUIRE(h.backend.uploads == 1);
    REQUIRE(h.backend.sentPaths.size() == 1);
    CHECK_STR(h.backend.sentPaths[0], tmp);
    CHECK_STR(h.backend.sentBytes[0], "the original bytes");
    REQUIRE(h.store.conversation(h.general).messages.size() == before + 1);
    CHECK_STR(
        h.store.conversation(h.general).messages.back().text,
        asForward(h.store, h.design, *h.store.findMessage(h.design, h.ts), {})
    );
    // The downloaded copy is removed once the upload is over.
    REQUIRE(h.waitFor([&] { return !file::exists(tmp); }));
    CHECK_FALSE(file::exists(std::string(file::dirName(tmp))));
}

TEST("forward: a download that fails says so in the banner, and nothing is sent") {
    HostingHarness h;
    const size_t   before = h.store.conversation(h.general).messages.size();
    h.forward();
    REQUIRE(h.backend.downloads.size() == 1);
    h.backend.downloads[0].done(false, "http 404");
    pump();
    CHECK_FALSE(hasJob("Forwarding photo.png"));
    CHECK(h.backend.uploads == 0);
    CHECK(h.store.conversation(h.general).messages.size() == before);
    CHECK(h.sh->errorBanner()->visible());
    CHECK_STR(h.sh->errorBanner()->text(), "Couldn't forward the file.");
}

TEST("forward: a target that can't take uploads gets the file's link") {
    HostingHarness h;
    h.backend.fileUpload = false;
    const size_t before  = h.store.conversation(h.general).messages.size();
    h.forward();
    CHECK(h.backend.downloads.empty());
    CHECK(h.backend.uploads == 0);
    REQUIRE(h.waitFor([&] {
        return h.store.conversation(h.general).messages.size() == before + 1;
    }));
    CHECK_STR(
        h.store.conversation(h.general).messages.back().text,
        asForward(h.store, h.design, *h.store.findMessage(h.design, h.ts), {}) +
            "\nhttps://files.example/F0HOSTED/photo.png"
    );
}

TEST("forward: a message of files only is attributed too") {
    HostingHarness h("");
    h.backend.fileUpload = false;
    const size_t before  = h.store.conversation(h.general).messages.size();
    h.forward();
    REQUIRE(h.waitFor([&] {
        return h.store.conversation(h.general).messages.size() == before + 1;
    }));
    CHECK_STR(
        h.store.conversation(h.general).messages.back().text,
        str::concat(
            {"> *",
             h.store.user(h.store.me).label(),
             "* wrote in #design:\nhttps://files.example/F0HOSTED/photo.png"}
        )
    );
}

namespace {

ui::View *findNamed(ui::View *v, std::string_view name) {
    if (v->visible() && v->accessibleName() == name)
        return v;
    for (size_t i = 0; i < v->childCount(); ++i)
        if (ui::View *f = findNamed(v->child(i), name))
            return f;
    return nullptr;
}

} // namespace

TEST("find a channel: the rows — by name, Joined, members · topic; no strangers") {
    Store        store;
    Conversation a, b, d;
    a.id = "C1", a.name = "Zeta", a.memberCount = 1, a.topic = "last";
    b.id = "G1", b.name = "alpha", b.kind = ConvKind::Private, b.member = false;
    b.memberCount = 3;
    d.id = "D1", d.kind = ConvKind::Dm;
    store.addConversation(std::move(a));
    store.addConversation(std::move(b));
    store.addConversation(std::move(d));
    const auto ch = shell::channelItems(store);
    REQUIRE(ch.size() == 2);
    CHECK_STR(ch[0].title, "alpha");
    CHECK(ch[0].titleIcon == uint16_t(gfx::Icon::Lock));
    CHECK(ch[0].badge.empty());
    CHECK_STR(ch[0].subtitle, "3 members");
    CHECK_STR(ch[1].subtitle, "1 member \xC2\xB7 last");
    CHECK_STR(ch[1].badge, "Joined");
    // With a purpose as well: the topic, or for Mattermost the purpose.
    store.updateConversation(store.findConversation("C1"), [](Conversation &c) {
        c.purpose = "why";
    });
    CHECK_STR(shell::channelItems(store)[1].subtitle, "1 member \xC2\xB7 last");
    CHECK_STR(shell::channelItems(store, true)[1].subtitle, "1 member \xC2\xB7 why");
    User u1, u2, u3;
    u1.id = "U1", u1.name = "bob", u1.displayName = "Bob B";
    u2.id = "U2", u2.name = "gone", u2.deleted = true;
    u3.id = "U3", u3.name = "ext", u3.stranger = true;
    store.addUser(std::move(u1));
    store.addUser(std::move(u2));
    store.addUser(std::move(u3));
    store.internUser("U4"); // a placeholder: nobody to message yet
    const auto pe = shell::peopleItems(store);
    REQUIRE(pe.size() == 1);
    CHECK_STR(pe[0].title, "Bob B");
    CHECK_STR(pe[0].subtitle, "@bob");
    CHECK_STR(shell::channelName("  Plan Budget "), "plan-budget");
}

TEST("find a channel: an unjoined channel is joined and opens; People opens the DM") {
    Harness       h;
    const ConvRef random = h.conv("C0RANDOM");
    h.store.updateConversation(random, [](Conversation &c) { c.member = false; });
    h.sh->openBrowseDialog(0);
    pump();
    REQUIRE(h.win->topPopup() != nullptr);
    typeInto(*h.win, "rand");
    press(*h.win, plat::Key::Down); // the first match
    press(*h.win, plat::Key::Enter);
    pump(30);
    CHECK(h.win->topPopup() == nullptr);
    CHECK(h.store.conversation(random).member);
    CHECK(h.sh->current() == random);

    h.sh->openBrowseDialog(1); // the Direct messages "+": People
    pump();
    typeInto(*h.win, "jonas");
    press(*h.win, plat::Key::Down);
    press(*h.win, plat::Key::Enter);
    pump(30);
    CHECK(h.sh->current() == h.conv("D0JONAS"));
}

// The People tab's "New group DM": its rows are picks, and Message starts the
// conversation with all of them.
TEST("group DM: two people picked make the group of exactly them; a third makes a new one") {
    Harness    h;
    ui::Popup *dlg  = nullptr;
    const auto pick = [&](const char *query) {
        typeInto(*h.win, query);
        press(*h.win, plat::Key::Down);
        press(*h.win, plat::Key::Enter);
        for (size_t i = 0; i < std::string_view(query).size(); ++i)
            press(*h.win, plat::Key::Backspace);
    };
    const auto open = [&] {
        h.sh->openBrowseDialog(1);
        pump();
        auto *finder = h.win->topPopup();
        REQUIRE(finder != nullptr);
        auto *button = findNamed(finder, "New group DM");
        REQUIRE(button != nullptr);
        static_cast<ui::Clickable *>(button)->activate();
        pump();
        dlg = h.win->topPopup();
        REQUIRE(dlg != nullptr);
    };
    open();
    CHECK(findNamed(dlg, "Message") != nullptr);
    pick("jonas");
    CHECK(findNamed(dlg, "1 person") != nullptr);
    pick("mira");
    CHECK(findNamed(dlg, "2 people") != nullptr);
    auto *msg = findNamed(dlg, "Message");
    REQUIRE(msg != nullptr);
    CHECK(msg->enabled());
    static_cast<ui::Clickable *>(msg)->activate();
    pump(30);
    CHECK(h.win->topPopup() == nullptr); // both dialogs are gone
    // G0TRIO is the group of Jonas and Mira: reopened, not remade.
    CHECK(h.sh->current() == h.conv("G0TRIO"));
    CHECK(h.store.conversationCount() == 11);

    // Jonas and Priya have no group yet: conversations.open makes one.
    open();
    pick("jonas");
    pick("priya");
    msg = findNamed(dlg, "Message");
    REQUIRE(msg != nullptr);
    static_cast<ui::Clickable *>(msg)->activate();
    pump(30);
    const ConvRef made = h.sh->current();
    REQUIRE(made != h.conv("G0TRIO"));
    CHECK(h.store.conversation(made).kind == ConvKind::Group);
    CHECK(h.store.conversation(made).members.size() == 3); // me and the two

    // I am in every group I start, so I am not one of the rows to pick.
    open();
    const model::User &me = h.store.user(h.store.me);
    pick((me.displayName.empty() ? me.name : me.displayName).c_str());
    CHECK(findNamed(dlg, "1 person") == nullptr);
    msg = findNamed(dlg, "Message");
    REQUIRE(msg != nullptr);
    CHECK(!msg->enabled());
    press(*h.win, plat::Key::Escape);
    pump();
}

TEST("create a channel: a name, Next, Private, Create — the backend makes it") {
    Harness h;
    h.sh->openCreateChannel();
    pump();
    auto *dlg = h.win->topPopup();
    REQUIRE(dlg != nullptr);
    typeInto(*h.win, "Plan Budget");
    press(*h.win, plat::Key::Enter); // Next
    auto *priv = findNamed(dlg, "Private — only specific people");
    REQUIRE(priv != nullptr);
    static_cast<ui::Clickable *>(priv)->activate();
    REQUIRE(findNamed(dlg, "Public — anyone in Lumen Studio") != nullptr);
    auto *create = findNamed(dlg, "Create");
    REQUIRE(create != nullptr);
    static_cast<ui::Clickable *>(create)->activate();
    pump(30);
    CHECK(h.win->topPopup() == nullptr);
    ConvRef made = kNoConv;
    for (ConvRef c = 0; c < h.store.conversationCount(); ++c)
        if (h.store.conversation(c).name == "plan-budget")
            made = c;
    REQUIRE(made != kNoConv);
    CHECK(h.store.conversation(made).kind == ConvKind::Private);
    CHECK(h.store.conversation(made).member);
}

TEST("undo send: the pill for 5 s, Ctrl+Z or a click takes the message back") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    auto         &c      = h.sh->composer();
    c.edit().insertText("oops");
    REQUIRE(c.send());
    pump(2);
    CHECK(c.undoOffered());
    const Ts ts = h.store.conversation(design).messages.back().ts;
    CHECK(h.store.findMessage(design, ts)->text == "oops");
    c.undoSend();
    pump();
    CHECK(h.store.findMessage(design, ts) == nullptr);
    CHECK_STR(c.edit().text(), "oops");
    CHECK_FALSE(c.undoOffered());
    // Ctrl+Z only with an empty editor.
    REQUIRE(c.send());
    pump(2);
    const Ts ts2 = h.store.conversation(design).messages.back().ts;
    c.edit().focus();
    // The primary modifier: Cmd+Z on macOS.
    const plat::Key mod =
        plat::primaryMod() == plat::ModSuper ? plat::Key::SuperLeft : plat::Key::ControlLeft;
    app().platform().testHooks()->injectKey(h.win->native(), mod, true);
    app().platform().testHooks()->injectKey(h.win->native(), plat::Key::Z, true);
    app().platform().testHooks()->injectKey(h.win->native(), plat::Key::Z, false);
    app().platform().testHooks()->injectKey(h.win->native(), mod, false);
    pump();
    CHECK(h.store.findMessage(design, ts2) == nullptr);
    CHECK_STR(c.edit().text(), "oops");
    // The canvas tab hides the composer: that withdraws the offer (the
    // message stays sent).
    c.edit().clear();
    c.edit().insertText("keep");
    REQUIRE(c.send());
    pump(2);
    REQUIRE(c.undoOffered());
    const Ts ts3 = h.store.conversation(design).messages.back().ts;
    h.sh->showCanvas(true);
    pump();
    CHECK_FALSE(c.undoOffered());
    CHECK(h.store.findMessage(design, ts3) != nullptr);
    h.sh->showCanvas(false);
}

TEST("workspace icon: the dialog; the rail shows the saved picture") {
    Harness h;
    CHECK(shell::customWorkspaceIconPath(app().platform(), h.store.workspaceId).empty());
    REQUIRE(h.sh->menus().hooks.changeWorkspaceIcon);
    h.sh->menus().run(shell::Menus::kChangeIcon, 0);
    pump();
    auto *dlg = static_cast<ui::Dialog *>(h.win->topPopup());
    REQUIRE(dlg != nullptr);
    dlg->reject();
    pump();
    CHECK(h.win->topPopup() == nullptr);
}

// ── First load, remote avatars ──────────────────────────────────────────────

namespace {

// Is a label with exactly this text on screen?
bool showsText(ui::View *v, std::string_view text) {
    if (!v->visible())
        return false;
    if (v->role() == ui::Role::Text && static_cast<ui::Label *>(v)->text() == text)
        return true;
    for (size_t i = 0; i < v->childCount(); ++i)
        if (showsText(v->child(i), text))
            return true;
    return false;
}

bool until(const prim::Fn<bool()> &done, int ms = 3000) {
    const double end = app().nowMs() + ms;
    while (!done()) {
        if (app().nowMs() > end)
            return false;
        app().pump(2);
    }
    return true;
}

} // namespace

TEST("first load: no conversations yet hides the column and shows the loading state") {
    Store             store;
    fake::FakeBackend backend{store, app().platform()};
#ifdef MSGA_HAVE_MESSAGES
    screens::ImageCache images{app().platform()};
    screens::Context    ctx{app(), store, backend, images, {}, {}, {}, {}, {}};
#else
    alignas(16) char noCache[16]{};
    screens::Context ctx{
        app(), store, backend, *reinterpret_cast<screens::ImageCache *>(noCache), {}, {}, {}, {}, {}
    };
#endif
    shell::Settings  settings;
    plat::WindowDesc d;
    d.size = {1200, 800};
    ui::Window   win(d);
    shell::Shell sh(ctx, win, settings, std::string());
    pump();
    CHECK_FALSE(sh.waiting());
    // A workspace opens (Accounts::activate): nothing loaded yet.
    sh.setSignedIn(true);
    pump();
    CHECK(sh.waiting());
    CHECK_FALSE(sh.sidebar().visible());
    CHECK_FALSE(showsText(&win.root(), "Keyboard shortcuts"));
#ifdef MSGA_HAVE_MESSAGES
    const char *lost = "Lost connection to the servers, attempting to reconnect...";
    CHECK(until([&] { return showsText(&win.root(), "Loading your stuff..."); }, 2500));
    CHECK_FALSE(showsText(&win.root(), lost));
    sh.setWorkspaceConnectionLost(true);
    CHECK(showsText(&win.root(), lost));
    CHECK_FALSE(showsText(&win.root(), "Loading your stuff..."));
    sh.setWorkspaceConnectionLost(false);
    CHECK_FALSE(showsText(&win.root(), lost));
    CHECK(until([&] { return showsText(&win.root(), "Loading your stuff..."); }, 2500));
#endif
    // Connected: the column is back, and the shortcuts panel (nothing open).
    backend.setFixture(MSGA_TEST_ASSETS, base::fromLocal(2026, 9, 21, 16, 0));
    bool done = false;
    backend.connect([&](bool ok, const std::string &) { done = ok; });
    REQUIRE(until([&] { return done; }));
    sh.setLive(true);
    pump();
    CHECK_FALSE(sh.waiting());
    CHECK(sh.sidebar().visible());
    CHECK(showsText(&win.root(), "Keyboard shortcuts"));
    CHECK_FALSE(showsText(&win.root(), "Loading your stuff..."));
    // Signing out ends it too.
    sh.setSignedIn(false);
    sh.setSignedIn(true); // the store still has the workspace: no waiting
    sh.setWorkspaceConnectionLost(true);
    CHECK_FALSE(sh.waiting());
#ifdef MSGA_HAVE_MESSAGES
    CHECK_FALSE(showsText(&win.root(), lost));
#endif
}

TEST("workspace switch: the open chat and thread are left before the Store empties") {
    // Accounts::activate: leaveWorkspace, then Store::clear. The views that
    // still pointed into the old workspace rebuilt from it (a segfault on
    // adding the Claude Code workspace with a Slack chat open).
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    h.sh->open(h.conv("C0ENG"));
    h.sh->open(design);
    const Ts root = h.backend.findTs(design, "Proposal B");
    REQUIRE(root != 0);
    h.sh->openThread(design, root);
    REQUIRE(h.sh->threadOpen());
    h.sh->leaveWorkspace();
    h.store.clear();
    pump();
    CHECK(h.sh->current() == kNoConv);
    CHECK_FALSE(h.sh->threadOpen());
    CHECK_FALSE(h.sh->navigateHistory(true)); // the old workspace's chats are gone
    CHECK(showsText(&h.win->root(), "Keyboard shortcuts"));
    // The next workspace's data arrives and opens as usual.
    bool done = false;
    h.backend.connect([&](bool ok, const std::string &) { done = ok; });
    REQUIRE(until([&] { return done; }));
    h.sh->open(h.conv("C0DESIGN"));
    pump();
    CHECK(h.sh->current() == h.conv("C0DESIGN"));
}

// ── Workspace rail ──────────────────────────────────────────────────────────

namespace {

const std::string kSlackKey = "slack:T0LUMEN", kClaudeKey = "claude-code:local";

// The rail with a second workspace under the open one.
void twoWorkspaces(Harness &h) {
    h.sh->setWorkspaces(
        {{kSlackKey, "T0LUMEN", "Lumen Studio", "", false},
         {kClaudeKey, "local", "Claude Code", "", false}},
        kSlackKey
    );
    pump();
}

ui::PointF centre(ui::View *v) {
    const ui::RectF r = v->windowRect();
    return {r.x + r.w / 2, r.y + r.h / 2};
}

void moveTo(Harness &h, ui::PointF p) {
    app().platform().testHooks()->injectPointerMove(h.win->native(), {p.x, p.y});
    pump(2);
}

void button(Harness &h, plat::Button b, bool down) {
    app().platform().testHooks()->injectButton(h.win->native(), b, down);
    pump(2);
}

} // namespace

TEST("workspace rail: a tile per workspace; a click or its tray item switches") {
    Harness h;
    twoWorkspaces(h);
    std::vector<std::string> switched;
    h.sh->onSwitchWorkspace = [&](const std::string &k) { switched.push_back(k); };
    REQUIRE(h.sh->workspaceTile(kSlackKey));
    REQUIRE(h.sh->workspaceTile(kClaudeKey));
    CHECK(h.sh->railOrder() == std::vector<std::string>({kSlackKey, kClaudeKey}));
    CHECK_STR(h.sh->workspaceTile(kClaudeKey)->tooltip(), "Claude Code");
    // One under the other, kGap apart.
    const ui::RectF a = h.sh->workspaceTile(kSlackKey)->windowRect();
    const ui::RectF b = h.sh->workspaceTile(kClaudeKey)->windowRect();
    CHECK(b.y - a.y == 48);

    moveTo(h, centre(h.sh->workspaceTile(kSlackKey))); // the open one: nothing
    button(h, plat::Button::Left, true);
    button(h, plat::Button::Left, false);
    CHECK(switched.empty());
    moveTo(h, centre(h.sh->workspaceTile(kClaudeKey)));
    button(h, plat::Button::Left, true);
    button(h, plat::Button::Left, false);
    REQUIRE(switched.size() == 1);
    CHECK_STR(switched[0], kClaudeKey);

    // The tray menu: one item per workspace, in the rail's order.
    plat::Event e;
    e.type = plat::EventType::TrayMenuItem;
    e.id   = 101;
    h.sh->handleAppEvent(e);
    REQUIRE(switched.size() == 2);
    CHECK_STR(switched[1], kClaudeKey);
}

TEST("focus ring: apart from the open workspace's own ring; the pill's ink on the selected row") {
    Harness h;
    twoWorkspaces(h);
    const auto px = [&](const ui::View *v, float x, float y) {
        const ui::RectF r   = v->windowRect();
        const float     sc  = h.win->scale();
        uint32_t        out = 0;
        CHECK(hooks().readPixel(h.win->native(), int((r.x + x) * sc), int((r.y + y) * sc), &out));
        return out;
    };
    ui::View *tile = h.sh->workspaceTile(kSlackKey); // the open one
    REQUIRE(tile != nullptr);
    pump();
    const uint32_t edge = px(tile, 1, 20), dot = px(tile, 36, 36);
    CHECK(px(tile, -3, 20) != ui::color(ui::C::SidebarText));
    h.win->setFocus(tile, true);
    pump();
    CHECK(px(tile, -3, 20) == ui::color(ui::C::SidebarText));
    CHECK(px(tile, 1, 20) == edge);
    CHECK(px(tile, 36, 36) == dot); // the attention dot stays whole

    // A custom theme's pill may be the ring's usual blue.
    ui::CustomPalette t;
    t.highlight1 = ui::color(ui::C::FocusRing);
    ui::setCustomPalette(t);
    ui::setPalette(app().dark(), ui::Palette::Custom);
    ui::View *row = const_cast<ui::View *>(h.sh->sidebar().rowView(h.sh->current()));
    REQUIRE(row != nullptr);
    h.win->setFocus(row, true);
    row->update();
    pump();
    CHECK(px(row, 1, row->height() / 2) == ui::color(ui::C::SidebarSelectedText));
    ui::setCustomPalette({});
    shell::Settings().applyPalettes();
}

TEST("workspace rail: dragging a tile reorders the rail, without a click") {
    Harness h;
    twoWorkspaces(h);
    std::vector<std::string> switched, order;
    h.sh->onSwitchWorkspace   = [&](const std::string &k) { switched.push_back(k); };
    h.sh->onReorderWorkspaces = [&](const std::vector<std::string> &k) { order = k; };
    const ui::PointF from     = centre(h.sh->workspaceTile(kSlackKey));
    moveTo(h, from);
    button(h, plat::Button::Left, true);
    for (int dy = 6; dy <= 60; dy += 6) // past the drag distance, then over the next slot
        moveTo(h, {from.x, from.y + float(dy)});
    CHECK(order.empty()); // reported on the drop
    button(h, plat::Button::Left, false);
    CHECK(order == std::vector<std::string>({kClaudeKey, kSlackKey}));
    CHECK(h.sh->railOrder() == order);
    CHECK(switched.empty());
    // The tray follows; both settle into their new slots.
    CHECK_STR(h.sh->workspaces().front().key, kClaudeKey);
    REQUIRE(until([&] {
        return h.sh->workspaceTile(kSlackKey)->windowRect().y -
                   h.sh->workspaceTile(kClaudeKey)->windowRect().y ==
               48;
    }));

    // A drop back where it started reports nothing.
    order.clear();
    const ui::PointF p = centre(h.sh->workspaceTile(kSlackKey));
    moveTo(h, p);
    button(h, plat::Button::Left, true);
    moveTo(h, {p.x, p.y + 12});
    moveTo(h, {p.x, p.y + 2});
    button(h, plat::Button::Left, false);
    CHECK(order.empty());
    CHECK(switched.empty());
}

TEST("workspace rail: Cmd/Ctrl+1..9 switch to the Nth workspace on the rail") {
    Harness h;
    twoWorkspaces(h);
    std::vector<std::string> switched;
    h.sh->onSwitchWorkspace = [&](const std::string &k) { switched.push_back(k); };

    auto           *hooks = app().platform().testHooks();
    const plat::Key mod =
        plat::primaryMod() == plat::ModSuper ? plat::Key::SuperLeft : plat::Key::ControlLeft;
    auto chord = [&](plat::Key k) {
        hooks->injectKey(h.win->native(), mod, true);
        hooks->injectKey(h.win->native(), k, true);
        hooks->injectKey(h.win->native(), k, false);
        hooks->injectKey(h.win->native(), mod, false);
        pump();
    };

    // Cmd/Ctrl+1 is the open one: nothing happens.
    chord(plat::Key::Num1);
    CHECK(switched.empty());
    // Cmd/Ctrl+2 switches to the second tile.
    chord(plat::Key::Num2);
    REQUIRE(switched.size() == 1);
    CHECK_STR(switched[0], kClaudeKey);
    // A digit past the rail is a no-op.
    chord(plat::Key::Num3);
    CHECK(switched.size() == 1);

    // After a reorder the digits follow the rail's new order.
    h.sh->onReorderWorkspaces = [&](const std::vector<std::string> &) {};
    const ui::PointF from     = centre(h.sh->workspaceTile(kSlackKey));
    moveTo(h, from);
    button(h, plat::Button::Left, true);
    for (int dy = 6; dy <= 60; dy += 6)
        moveTo(h, {from.x, from.y + float(dy)});
    button(h, plat::Button::Left, false);
    REQUIRE(h.sh->railOrder() == std::vector<std::string>({kClaudeKey, kSlackKey}));
    switched.clear();
    chord(plat::Key::Num2); // the slack workspace is still open, now the 2nd tile
    CHECK(switched.empty());
    chord(plat::Key::Num1); // the 1st tile is now the Claude one
    REQUIRE(switched.size() == 1);
    CHECK_STR(switched[0], kClaudeKey);

    // Not under a dialog (the quick switcher here) nor under Settings.
    switched.clear();
    h.sh->showQuickSwitcher();
    pump();
    REQUIRE(h.sh->quickSwitcher());
    chord(plat::Key::Num1);
    CHECK(switched.empty());
    h.sh->quickSwitcher()->close();
    pump();
    h.sh->openSettings();
    pump();
    REQUIRE(h.sh->settingsDialog());
    chord(plat::Key::Num1);
    CHECK(switched.empty());
    h.sh->settingsDialog()->close();
    pump();
    chord(plat::Key::Num1);
    CHECK(switched.size() == 1);
}

TEST("workspace rail: a background workspace's menu acts on it") {
    Harness       h;
    shell::Menus &m = h.sh->menus();
    twoWorkspaces(h);
    std::string signedOut = "-", muted;
    bool        mutedOn   = false;
    m.hooks.signOut       = [&](const std::string &k) { signedOut = k; };
    m.hooks.muteWorkspace = [&](const std::string &k, bool on) {
        muted   = k;
        mutedOn = on;
    };
    // main_window.cpp showWorkspaceMenu, for a workspace that isn't open.
    CHECK_STR(
        labels(m.workspaceItems({kClaudeKey, "Claude Code", false, false})),
        "Change icon…|Mute|Log out from Claude Code"
    );
    CHECK_STR(m.workspaceItems({kClaudeKey, "Claude Code", true, false})[1].label, "Unmute");
    // A right click on its tile opens that menu.
    moveTo(h, centre(h.sh->workspaceTile(kClaudeKey)));
    button(h, plat::Button::Right, true);
    button(h, plat::Button::Right, false);
    m.run(shell::Menus::kMuteWorkspace, 0);
    CHECK_STR(muted, kClaudeKey);
    CHECK(mutedOn);
    CHECK_FALSE(h.store.workspaceMuted); // the open workspace is not the one muted
    m.run(shell::Menus::kSignOut, 0);    // the menu was used up: the open one's now
    CHECK_STR(signedOut, "");
}

TEST("notifications: pictures are a rounded square (roundedNotifIcon)") {
    gfx::Bitmap b(80, 64); // wider than tall: centre-cropped to 64
    for (int i = 0; i < 80 * 64; ++i)
        b.pixels()[i] = 0xffffffffu;
    const plat::Image img = shell::roundedNotificationImage(b);
    REQUIRE(img.width == 64 && img.height == 64);
    const auto at = [&](int x, int y) { return img.pixels[size_t(y) * 64 + x]; };
    CHECK(at(0, 0) == 0); // outside the 14 px corner arc
    CHECK(at(63, 63) == 0);
    CHECK(at(32, 32) == 0xffffffffu); // inside
    CHECK(at(0, 32) == 0xffffffffu);  // a straight edge
    const uint32_t edge = at(2, 6);   // on the arc: partly covered, premultiplied
    CHECK((edge >> 24) > 0 && (edge >> 24) < 255);
    CHECK((edge & 0xff) == (edge >> 24));
}

TEST("avatars: a URL hands out a blank that fills in place when the download lands") {
    const std::string dir = file::join(
        std::getenv("HOME") ? std::getenv("HOME") : "/tmp",
        "avatar-test-" + std::to_string(base::nowMicros())
    );
    {
        screens::RemoteImages remote(app().platform(), nullptr, dir);
        int                   asked = 0;
        remote.setFetch([&](net::Request q, prim::Fn<void(net::Response)> done) {
            ++asked;
            net::Response r;
            r.status = 200;
            if (q.url.find("/nope") != std::string::npos)
                r.status = 404;
            else
                file::readAll(std::string(MSGA_TEST_ASSETS) + "/avatars/mira.png", &r.body);
            app().platform().post([done, r] { done(r); });
        });
        screens::ImageCache images(app().platform());
        shell::Avatars      av(images);
        av.setRemote(&remote);
        int                                  loaded = 0;
        std::vector<shell::Avatars::Picture> landed;
        av.onLoaded = [&](const std::vector<shell::Avatars::Picture> &l) {
            ++loaded;
            landed = l;
        };
        const auto b = av.get("https://avatars.test/mira.png", 40);
        REQUIRE(b != nullptr);
        CHECK(b->empty()); // the placeholder shows meanwhile
        CHECK(av.get("https://avatars.test/mira.png", 40) == b);
        REQUIRE(until([&] { return loaded == 1; }));
        CHECK(b->width() == 40 && b->height() == 40);  // the same bitmap, filled
        CHECK((landed.size() == 1 && landed[0] == b)); // what the shell repaints
        CHECK(asked == 1);
        // On disk now: a fresh cache decodes it (on the worker), no download.
        shell::Avatars again(images);
        again.setRemote(&remote);
        const auto c = again.get("https://avatars.test/mira.png", 24);
        REQUIRE(c != nullptr);
        REQUIRE(until([&] { return !c->empty(); }));
        CHECK(c->width() == 24);
        CHECK(asked == 1);
        // A failed one keeps its blank; asking again during the cool-down
        // doesn't download again.
        const auto f = av.get("https://avatars.test/nope.png", 40);
        REQUIRE(until([&] { return asked == 2 && remote.pending() == 0; }));
        pump();
        CHECK(f->empty());
        av.get("https://avatars.test/nope.png", 40);
        pump(4);
        CHECK(asked == 2);
        // No RemoteImages: a URL is no picture.
        shell::Avatars none(images);
        CHECK(none.get("https://avatars.test/mira.png", 40) == nullptr);
        // whenReady: none while a URL downloads (the next notification has
        // it), the picture once it is there.
        int                     calls = 0;
        shell::Avatars::Picture got;
        av.whenReady("https://avatars.test/later.png", 40, [&](shell::Avatars::Picture p) {
            ++calls;
            got = p;
        });
        CHECK(calls == 1 && got == nullptr);
        av.whenReady("https://avatars.test/mira.png", 40, [&](shell::Avatars::Picture p) {
            ++calls;
            got = p;
        });
        CHECK(calls == 2 && got == b);
        REQUIRE(until([&] { return remote.pending() == 0 && images.pending() == 0; }));
    }
    std::vector<file::DirEntry> all;
    if (file::listDir(dir, &all))
        for (const auto &e : all)
            file::remove(file::join(dir, e.name));
    file::remove(dir);
}

TEST("avatars: files decode on the worker, never in get(); the cache is bounded") {
    screens::ImageCache images(app().platform());
    shell::Avatars      av(images);
    int                 loaded = 0;
    av.onLoaded                = [&](const std::vector<shell::Avatars::Picture> &) { ++loaded; };
    const std::string mira     = std::string(MSGA_TEST_ASSETS) + "/avatars/mira.png";
    // get() returns at once with a blank: the decode is the worker's.
    const auto        b        = av.get(mira, 40);
    REQUIRE(b != nullptr);
    CHECK(b->empty());
    CHECK(av.decodes() == 1);
    CHECK(images.pending() == 1);
    CHECK(av.get(mira, 40) == b); // asked again: the same blank, no second decode
    CHECK(av.decodes() == 1);
    // whenReady waits for it, and is never called inside the call.
    int                     calls = 0;
    shell::Avatars::Picture got;
    av.whenReady(mira, 40, [&](shell::Avatars::Picture p) {
        ++calls;
        got = p;
    });
    CHECK(calls == 0);
    REQUIRE(until([&] { return loaded == 1; }));
    CHECK(calls == 1 && got == b);
    CHECK(b->width() == 40 && b->height() == 40); // filled in place
    CHECK(av.bytes() == 40 * 40 * 4);
    // Decoded: whenReady answers at once.
    av.whenReady(mira, 40, [&](shell::Avatars::Picture p) {
        ++calls;
        got = p;
    });
    CHECK(calls == 2 && got == b);
    // Not an image: null from then on, and whenReady says so.
    const std::string junk = std::string(MSGA_TEST_ASSETS) + "/fixture.json";
    const auto        j    = av.get(junk, 40);
    REQUIRE(j != nullptr);
    av.whenReady(junk, 40, [&](shell::Avatars::Picture p) {
        ++calls;
        got = p;
    });
    REQUIRE(until([&] { return calls == 3; }));
    CHECK(got == nullptr);
    CHECK(j->empty());
    CHECK(av.get(junk, 40) == nullptr);
    // A budget of two 40 px pictures: the least recently asked for goes;
    // a view holding one keeps its pixels.
    av.setBudget(2 * 40 * 40 * 4);
    const std::string jonas = std::string(MSGA_TEST_ASSETS) + "/avatars/jonas.png";
    const std::string sam   = std::string(MSGA_TEST_ASSETS) + "/avatars/sam.png";
    const auto        jb    = av.get(jonas, 40);
    REQUIRE(until([&] { return !jb->empty(); }));
    const auto sb = av.get(sam, 40);
    REQUIRE(until([&] { return !sb->empty(); }));
    CHECK(av.bytes() <= 2 * 40 * 40 * 4);
    CHECK(b->width() == 40); // still held here
    CHECK(av.get(sam, 40) == sb);
    CHECK(av.get(jonas, 40) == jb);
    const size_t before = av.decodes();
    const auto   again  = av.get(mira, 40); // evicted: decoded anew
    CHECK(again != b);
    CHECK(av.decodes() == before + 1);
    REQUIRE(until([&] { return images.pending() == 0; }));
    CHECK(av.bytes() <= 2 * 40 * 40 * 4);
}

// ── The Threads page ────────────────────────────────────────────────────────

namespace {

// Pumps until the Threads page has answered (its status is no longer "Loading").
void waitForThreads(shell::ThreadsPage &page) {
    for (int i = 0; i < 200 && page.statusText() == "Loading threads…"; ++i)
        app().pump(5);
}

} // namespace

#ifdef MSGA_MULTIBACKEND
TEST("threads page: a mention in a thread lights the Threads entry, with its count") {
    // Mattermost can count a mention in a followed thread while it counts
    // no unread thread: the rail's red dot must still point somewhere.
    Harness h;
    REQUIRE(h.backend.capabilities().threadsView);
    using Nav = shell::Sidebar::Nav;
    h.store.setUnreadThreads(0);
    h.store.setUnreadThreadMentions(0);
    pump();
    CHECK_FALSE(h.sh->sidebar().threadsUnread());
    CHECK(h.sh->sidebar().navMentions(Nav::Threads) == 0);
    h.store.setUnreadThreadMentions(2);
    pump();
    CHECK(h.sh->sidebar().threadsUnread());
    CHECK(h.sh->sidebar().navMentions(Nav::Threads) == 2);
    // Read: dark again, no count.
    h.store.setUnreadThreadMentions(0);
    pump();
    CHECK_FALSE(h.sh->sidebar().threadsUnread());
    CHECK(h.sh->sidebar().navMentions(Nav::Threads) == 0);
    // Unread replies alone: lit, no count.
    h.store.setUnreadThreads(1);
    pump();
    CHECK(h.sh->sidebar().threadsUnread());
    CHECK(h.sh->sidebar().navMentions(Nav::Threads) == 0);
}
#endif

TEST("threads page: the sidebar entry opens the followed threads, newest first") {
    Harness h;
    REQUIRE(h.backend.capabilities().threadsView);
    h.sh->sidebar().onThreads(); // the entry's click
    CHECK(h.sh->pageOpen(shell::Shell::Page::Threads));
    CHECK(h.sh->sidebar().selectedNav() == shell::Sidebar::Nav::Threads);
    CHECK(h.sh->sidebar().selected() == kNoConv);
    CHECK(h.sh->current() == kNoConv);
    CHECK(!h.sh->composer().visible()); // the cards bring their own reply boxes
    shell::ThreadsPage &page = *h.sh->threadsPage();
    CHECK_STR(page.statusText(), "Loading threads…");
    waitForThreads(page);
    REQUIRE(page.cardCount() > 0);
    CHECK_STR(page.statusText(), "");
    Ts prev = INT64_MAX;
    for (size_t i = 0; i < page.cardCount(); ++i) {
        const auto *replies = h.store.replies(page.card(i).conv(), page.card(i).root());
        REQUIRE(replies && !replies->empty());
        CHECK(replies->back().ts <= prev);
        prev = replies->back().ts;
        CHECK(page.card(i).replyRows() == std::min<size_t>(replies->size(), 3));
        // Every fixture thread starts out read: no "New" pill.
        CHECK(!page.card(i).unread());
        CHECK(!page.card(i).newPill()->visible());
        CHECK(!page.card(i).participants().empty());
    }
    // Opening a conversation leaves the page and its highlight.
    h.sh->open(h.conv("C0DESIGN"));
    CHECK(!h.sh->pageOpen(shell::Shell::Page::Threads));
    CHECK(h.sh->sidebar().selectedNav() != shell::Sidebar::Nav::Threads);
    CHECK(h.sh->composer().visible());
}

TEST("threads page: a card's reply box posts into the thread and the card follows") {
    Harness h;
    h.sh->showPage(shell::Shell::Page::Threads);
    shell::ThreadsPage &page = *h.sh->threadsPage();
    waitForThreads(page);
    REQUIRE(page.cardCount() > 0);
    shell::ThreadsPage::Card &card = page.card(0);
    const size_t              rows = card.replyRows();
    CHECK(card.replyButton()->visible());
    card.showComposer();
    REQUIRE(card.composer());
    CHECK(!card.replyButton()->visible());
    CHECK(card.composer()->conv() == card.conv());
    CHECK(card.composer()->thread() == card.root());
    card.composer()->edit().insertText("from the threads page");
    CHECK(card.composer()->send());
    pump();
    CHECK(card.replyRows() == rows + 1);
    const auto *replies = h.store.replies(card.conv(), card.root());
    REQUIRE(replies);
    CHECK_STR(replies->back().text, "from the threads page");
    // Confirmed by the server: still one row for it.
    for (int i = 0; i < 100; ++i)
        app().pump(5);
    CHECK(card.replyRows() >= rows + 1);
    CHECK(!card.unread());
}

#ifdef MSGA_HAVE_MESSAGES
TEST("threads page: a card draws its messages as the list does, Reply in thread its reply box") {
    Harness h;
    h.sh->showPage(shell::Shell::Page::Threads);
    shell::ThreadsPage &page = *h.sh->threadsPage();
    waitForThreads(page);
    REQUIRE(page.cardCount() > 0);
    shell::ThreadsPage::Card &card    = page.card(0);
    // The root and the latest replies in fixed message lists (previews,
    // reactions and the hover toolbar as in a conversation).
    auto                     *root    = static_cast<screens::MessageList *>(card.rootList());
    auto                     *replies = static_cast<screens::MessageList *>(card.replyList());
    REQUIRE(root && replies);
    CHECK(root->fixed());
    CHECK(replies->fixed());
    REQUIRE(root->items().size() == 1);
    CHECK(root->items()[0].ts == card.root());
    CHECK(root->message(card.root()) != nullptr);
    CHECK(replies->items().size() == card.replyRows());
    CHECK(root->list().viewFor(0) != nullptr); // drawn
    CHECK(root->height() > 0);
    // The toolbar's Reply in thread: the card's own reply box, not the panel.
    REQUIRE(root->onReply);
    root->onReply(card.conv(), card.root());
    REQUIRE(card.composer());
    CHECK(card.composer()->thread() == card.root());
    CHECK(h.sh->pageOpen(shell::Shell::Page::Threads));
    CHECK(!h.sh->threadOpen());
}
#endif

TEST("threads page: a press anywhere in an unread card reads it, the press going on") {
    Harness h;
    h.sh->showPage(shell::Shell::Page::Threads);
    shell::ThreadsPage &page = *h.sh->threadsPage();
    waitForThreads(page);
    REQUIRE(page.cardCount() > 0);
    // Card 0's thread unread from its first reply, the page loaded again.
    const ConvRef conv    = page.card(0).conv();
    const Ts      root    = page.card(0).root();
    const auto   *replies = h.store.replies(conv, root);
    REQUIRE(replies && !replies->empty());
    REQUIRE(h.backend.canMarkThreadUnread(conv, root));
    h.backend.markThreadUnread(conv, root, replies->front().ts);
    page.open();
    waitForThreads(page);
    shell::ThreadsPage::Card *card = nullptr;
    for (size_t i = 0; i < page.cardCount(); ++i)
        if (page.card(i).conv() == conv && page.card(i).root() == root)
            card = &page.card(i);
    REQUIRE(card != nullptr);
    pump();
    REQUIRE(card->unread());
    CHECK(card->newPill()->visible());
    // A press outside it: nothing.
    page.notePress({-10, -10});
    CHECK(card->unread());
    // On its messages (here, in the middle of the card): read, the pill gone.
    const ui::RectF r = card->windowRect();
    page.notePress({r.x + r.w / 2, r.y + r.h / 2});
    CHECK_FALSE(card->unread());
    CHECK_FALSE(card->newPill()->visible());
    CHECK(h.sh->pageOpen(shell::Shell::Page::Threads)); // nothing opened
}

TEST("threads page: a message opens its thread; the channel name its channel") {
    Harness h;
    h.sh->showPage(shell::Shell::Page::Threads);
    shell::ThreadsPage &page = *h.sh->threadsPage();
    waitForThreads(page);
    REQUIRE(page.cardCount() > 0);
    const ConvRef conv = page.card(0).conv();
    page.card(0).openThread();
    CHECK(!h.sh->pageOpen(shell::Shell::Page::Threads));
    CHECK(h.sh->current() == conv);
    CHECK(h.sh->threadOpen());
    CHECK(h.sh->sidebar().selected() == conv);
    // Back to the page: reloaded, highlighted again, the thread closed.
    h.sh->showPage(shell::Shell::Page::Threads);
    CHECK(h.sh->sidebar().selectedNav() == shell::Sidebar::Nav::Threads);
    CHECK(!h.sh->threadOpen());
    waitForThreads(page);
    REQUIRE(page.cardCount() > 0);
    const Ts   root      = page.card(0).root();
    auto      &list      = *static_cast<screens::MessageList *>(h.sh->messagesView());
    // The thread's root on screen in the channel list, flashed.
    const auto rootShown = [&] { return until([&] { return showsJump(list, root); }); };
    // The channel's name: the channel alone, scrolled to the thread.
    auto      *name      = static_cast<ui::Clickable *>(page.card(0).channelLink());
    REQUIRE(name != nullptr);
    name->activate();
    CHECK(h.sh->current() == conv);
    CHECK(!h.sh->pageOpen(shell::Shell::Page::Threads));
    CHECK(!h.sh->threadOpen());
    CHECK(rootShown());
    // The name's flash over first: only a new jump flashes the root again
    // (the channel comes back where it was left, at the root).
    REQUIRE(until([&] { return !list.flashing(root); }));
    // "Open thread" beside the name: the thread in its channel.
    h.sh->showPage(shell::Shell::Page::Threads);
    waitForThreads(page);
    REQUIRE(page.cardCount() > 0);
    auto *open = static_cast<ui::Clickable *>(page.card(0).openThreadLink());
    REQUIRE(open != nullptr);
    CHECK(open->visible());
    open->activate();
    CHECK(h.sh->current() == conv);
    CHECK(h.sh->threadOpen());
    CHECK(rootShown()); // the channel behind the panel too
}

TEST("threads page: participants, and a feed that can't be loaded") {
    Store         store;
    const UserRef me   = store.addUser({.id = "U1", .name = "me"});
    const UserRef adam = store.addUser({.id = "U2", .name = "adam"});
    const UserRef bea  = store.addUser({.id = "U3", .name = "bea"});
    const UserRef cy   = store.addUser({.id = "U4", .name = "cy"});
    const UserRef dee  = store.addUser({.id = "U5", .name = "dee"});
    store.me           = me;
    Message root;
    root.user = adam;
    CHECK_STR(shell::threadParticipants(store, root), "adam");
    root.replyUsers = {me};
    CHECK_STR(shell::threadParticipants(store, root), "adam and you");
    root.user       = me;
    root.replyUsers = {};
    CHECK_STR(shell::threadParticipants(store, root), "you");
    root.user       = adam;
    root.replyUsers = {bea, cy, dee, me};
    CHECK_STR(shell::threadParticipants(store, root), "adam, bea, cy and 1 others");

    // The error line when the feed fails (and nothing was shown before).
    struct NoFeed : fake::FakeBackend {
        using FakeBackend::FakeBackend;
        void loadThreadsView(std::string, ThreadsViewDone done) override {
            app().platform().post([done] { done(false, {}); });
        }
    };
    Harness            h;
    NoFeed             nf{h.store, app().platform()};
    screens::Context   failing{app(), h.store, nf, h.ctx.images, {}, {}, {}, {}, {}};
    shell::ThreadsPage page(failing, h.sh->avatars(), h.sh->drafts(), nullptr);
    page.open();
    waitForThreads(page);
    CHECK_STR(page.statusText(), "Couldn't load threads. Try again later.");
    CHECK(page.cardCount() == 0);

    // Slack's code goes with it: the clue a bug report carries.
    struct RefusedFeed : fake::FakeBackend {
        using FakeBackend::FakeBackend;
        void loadThreadsView(std::string, ThreadsViewDone done) override {
            app().platform().post([done] {
                ThreadsView failed;
                failed.error = "enterprise_is_restricted";
                done(false, std::move(failed));
            });
        }
    };
    RefusedFeed        rf{h.store, app().platform()};
    screens::Context   refused{app(), h.store, rf, h.ctx.images, {}, {}, {}, {}, {}};
    shell::ThreadsPage page2(refused, h.sh->avatars(), h.sh->drafts(), nullptr);
    page2.open();
    waitForThreads(page2);
    CHECK_STR(
        page2.statusText(), "Couldn't load threads. Try again later. (enterprise_is_restricted)"
    );
}

TEST("threads page: Unread only filters the cards; Mark all as read reads them all") {
    Harness h;
    h.sh->showPage(shell::Shell::Page::Threads);
    shell::ThreadsPage &page = *h.sh->threadsPage();
    waitForThreads(page);
    REQUIRE(page.cardCount() > 0);
    const size_t all = page.cardCount();
    // All read: nothing to mark, and the filter shows nothing.
    CHECK(!page.markAllButton()->enabled());
    page.setUnreadOnly(true);
    CHECK(page.shownCount() == 0);
    CHECK_STR(page.statusText(), "You're all caught up.");
    page.setUnreadOnly(false);
    CHECK(page.shownCount() == all);
    CHECK_STR(page.statusText(), "");

    // The first card's thread unread again from its last reply.
    const ConvRef conv    = page.card(0).conv();
    const Ts      root    = page.card(0).root();
    const auto   *replies = h.store.replies(conv, root);
    REQUIRE(replies && !replies->empty());
    REQUIRE(h.backend.canMarkThreadUnread(conv, root));
    h.backend.markThreadUnread(conv, root, replies->back().ts);
    CHECK(h.store.unreadThreads() == 1);
    CHECK(page.markAllButton()->enabled()); // the entry's count, before any reload

    // Kept across a reload; only the unread card.
    page.setUnreadOnly(true);
    page.open();
    waitForThreads(page);
    REQUIRE(page.cardCount() == all);
    CHECK(page.unreadOnly());
    CHECK(page.shownCount() == 1);
    size_t unreadAt = all;
    for (size_t i = 0; i < all; ++i)
        if (page.card(i).visible())
            unreadAt = i;
    REQUIRE(unreadAt < all);
    CHECK(page.card(unreadAt).conv() == conv && page.card(unreadAt).root() == root);
    CHECK(page.card(unreadAt).newPill()->visible());
    CHECK_STR(page.statusText(), "");

    // All of it read at once: the cards, the Threads entry, the filter empty.
    page.markAllRead();
    CHECK(h.store.unreadThreads() == 0);
    CHECK(!page.card(unreadAt).unread());
    CHECK(!page.card(unreadAt).newPill()->visible());
    CHECK(page.shownCount() == 0);
    CHECK_STR(page.statusText(), "You're all caught up.");
    pump();
    CHECK(!page.markAllButton()->enabled());
    page.setUnreadOnly(false);
    CHECK(page.shownCount() == all);
}

TEST("threads page: Mark all as read refused says so") {
    struct Refusing : fake::FakeBackend {
        using FakeBackend::FakeBackend;
        void markAllThreadsRead(prim::Fn<void(bool)> done) override {
            app().platform().post([done] { done(false); });
        }
    };
    Harness            h;
    Refusing           rb{h.store, app().platform()};
    screens::Context   ctx{app(), h.store, rb, h.ctx.images, {}, {}, {}, {}, {}};
    shell::ThreadsPage page(ctx, h.sh->avatars(), h.sh->drafts(), nullptr);
    page.open();
    waitForThreads(page);
    page.markAllRead();
    pump();
    CHECK_STR(page.statusText(), "Couldn't mark threads as read. Try again later.");
}

// ── The Activity page ───────────────────────────────────────────────────────

namespace {

// Pumps until the Activity page has answered.
void waitForActivity(shell::ActivityPage &page) {
    for (int i = 0; i < 200 && page.statusText() == "Loading activity…"; ++i)
        app().pump(5);
}

// The first item of that kind (SIZE_MAX: none).
size_t firstOf(const shell::ActivityPage &page, model::Backend::ActivityItem::Kind k) {
    for (size_t i = 0; i < page.itemCount(); ++i)
        if (page.item(i).kind == k)
            return i;
    return SIZE_MAX;
}

} // namespace

TEST("activity page: the sidebar entry opens the feed, newest first; the tabs filter it") {
    using Kind = model::Backend::ActivityItem::Kind;
    Harness h;
    REQUIRE(h.backend.capabilities().activityView);
    h.sh->sidebar().onActivity(); // the entry's click
    CHECK(h.sh->pageOpen(shell::Shell::Page::Activity));
    CHECK(h.sh->sidebar().selectedNav() == shell::Sidebar::Nav::Activity);
    CHECK(h.sh->sidebar().selected() == kNoConv);
    CHECK(h.sh->current() == kNoConv);
    CHECK(!h.sh->composer().visible());
    shell::ActivityPage &page = *h.sh->activityPage();
    CHECK(page.tabs().tabCount() == 4);
    CHECK_STR(page.tabs().tabText(0), "All");
    CHECK_STR(page.tabs().tabText(3), "Threads");
    CHECK(page.tabs().active() == 0);
    CHECK_STR(page.statusText(), "Loading activity…");
    waitForActivity(page);
    REQUIRE(page.itemCount() > 0);
    CHECK_STR(page.statusText(), "");
    for (size_t i = 1; i < page.itemCount(); ++i)
        CHECK(page.item(i).ts <= page.item(i - 1).ts);
    // The fixture mentions me, has DMs and threads I'm in.
    const size_t mention = firstOf(page, Kind::Mention);
    REQUIRE(mention != SIZE_MAX);
    CHECK(page.row(mention).context().starts_with("Mention in #"));
    REQUIRE(firstOf(page, Kind::Dm) != SIZE_MAX);
    CHECK_STR(page.row(firstOf(page, Kind::Dm)).context(), "Direct message");
    REQUIRE(firstOf(page, Kind::Thread) != SIZE_MAX);
    CHECK(page.row(firstOf(page, Kind::Thread)).context().starts_with("Thread in #"));

    // A tab: its kind alone.
    const std::pair<shell::ActivityPage::Filter, Kind> tabs[] = {
        {shell::ActivityPage::Filter::Dms, Kind::Dm},
        {shell::ActivityPage::Filter::Mentions, Kind::Mention},
        {shell::ActivityPage::Filter::Threads, Kind::Thread},
    };
    for (const auto &[filter, kind] : tabs) {
        page.setFilter(filter);
        CHECK(page.filter() == filter);
        waitForActivity(page);
        REQUIRE(page.itemCount() > 0);
        for (size_t i = 0; i < page.itemCount(); ++i)
            CHECK(page.item(i).kind == kind);
    }
    // A click on a tab does the same.
    page.tabs().tab(0)->onClick();
    CHECK(page.filter() == shell::ActivityPage::Filter::All);
    waitForActivity(page);
    CHECK(firstOf(page, Kind::Dm) != SIZE_MAX);
    CHECK(firstOf(page, Kind::Thread) != SIZE_MAX);

    // Opening a conversation leaves the page and its highlight.
    h.sh->open(h.conv("C0DESIGN"));
    CHECK(!h.sh->pageOpen(shell::Shell::Page::Activity));
    CHECK(h.sh->sidebar().selectedNav() != shell::Sidebar::Nav::Activity);
    CHECK(h.sh->composer().visible());
}

TEST("activity page: an item opens its message or its thread and is read") {
    using Kind = model::Backend::ActivityItem::Kind;
    Harness h;
    h.sh->showPage(shell::Shell::Page::Activity);
    shell::ActivityPage &page = *h.sh->activityPage();
    waitForActivity(page);
    const size_t dm = firstOf(page, Kind::Dm);
    REQUIRE(dm != SIZE_MAX);
    const ConvRef dmConv = page.item(dm).conv;
#ifdef MSGA_HAVE_MESSAGES
    const Ts dmTarget = page.item(dm).ts;
#endif
    page.activate(dm);
    CHECK(!h.sh->pageOpen(shell::Shell::Page::Activity));
    CHECK(h.sh->current() == dmConv);
    CHECK(!h.sh->threadOpen());
#ifdef MSGA_HAVE_MESSAGES
    auto &messages = *static_cast<screens::MessageList *>(h.sh->messagesView());
    CHECK(until([&] { return showsJump(messages, dmTarget); }));
#endif

    // A thread: its thread panel. Read since: unread no more after a reload.
    h.sh->showPage(shell::Shell::Page::Activity);
    CHECK(h.sh->sidebar().selectedNav() == shell::Sidebar::Nav::Activity);
    waitForActivity(page);
    const size_t th = firstOf(page, Kind::Thread);
    REQUIRE(th != SIZE_MAX);
    const ConvRef thConv = page.item(th).conv;
    const Ts      root   = page.item(th).thread;
#ifdef MSGA_HAVE_MESSAGES
    const Ts reply = page.item(th).ts;
#endif
    const auto key = page.item(th).key;
    page.activate(th);
    CHECK(h.sh->current() == thConv);
    CHECK(h.sh->threadOpen());
#ifdef MSGA_HAVE_MESSAGES
    auto &list = static_cast<screens::ThreadPanel *>(h.sh->threadPanel())->list();
    CHECK(until([&] { return showsJump(list, reply); }));
#endif
    h.sh->showPage(shell::Shell::Page::Activity);
    waitForActivity(page);
    for (size_t i = 0; i < page.itemCount(); ++i)
        if (page.item(i).key == key)
            CHECK(!page.item(i).unread);
    CHECK(root != 0);
}

TEST("history: back and forward step through the Activity page (issue #127)") {
    Harness       h;
    const ConvRef eng    = h.conv("C0ENG");
    const ConvRef design = h.conv("C0DESIGN");
    h.sh->open(eng);
    h.sh->showPage(shell::Shell::Page::Activity);
    shell::ActivityPage &page = *h.sh->activityPage();
    waitForActivity(page);
    h.sh->open(design); // an item's click opens its conversation the same way
    // Back: the Activity page, not the chat before it.
    REQUIRE(h.sh->navigateHistory(true));
    CHECK(h.sh->pageOpen(shell::Shell::Page::Activity));
    CHECK(h.sh->sidebar().selectedNav() == shell::Sidebar::Nav::Activity);
    CHECK(h.sh->current() == kNoConv);
    REQUIRE(h.sh->navigateHistory(true));
    CHECK(!h.sh->pageOpen(shell::Shell::Page::Activity));
    CHECK(h.sh->current() == eng);
    // Forward: the page again, then the chat opened from it.
    REQUIRE(h.sh->navigateHistory(false));
    CHECK(h.sh->pageOpen(shell::Shell::Page::Activity));
    REQUIRE(h.sh->navigateHistory(false));
    CHECK(h.sh->current() == design);
    CHECK_FALSE(h.sh->navigateHistory(false));
    // Opening the page directly drops what was in front.
    REQUIRE(h.sh->navigateHistory(true));
    h.sh->showPage(shell::Shell::Page::Threads);
    CHECK_FALSE(h.sh->navigateHistory(false));
    REQUIRE(h.sh->navigateHistory(true));
    CHECK(h.sh->pageOpen(shell::Shell::Page::Activity));
}

TEST("activity page: a presence change keeps the rows; a new name redraws them") {
    Harness h;
    h.sh->sidebar().onActivity();
    shell::ActivityPage &page = *h.sh->activityPage();
    waitForActivity(page);
    REQUIRE(page.itemCount() > 0);
    h.store.usersChanged(); // the fixture's users, named since the rows came
    pump();
    // A hidden row is one this test touched: a rebuilt one is visible again
    // (addresses can't tell, a new row may take the old one's).
    page.row(0).setVisible(false);
    model::User &me = h.store.user(h.store.me);
    me.active       = !me.active;
    h.store.usersChanged(h.store.me);
    pump();
    CHECK_FALSE(page.row(0).visible()); // presence shows nowhere in a row
    me.displayName = "Someone new";
    h.store.usersChanged(h.store.me);
    pump();
    CHECK(page.row(0).visible());
}

TEST("activity page: mark as read / unread, and the unread filter") {
    Harness h;
    h.sh->showPage(shell::Shell::Page::Activity);
    shell::ActivityPage &page = *h.sh->activityPage();
    waitForActivity(page);
    REQUIRE(page.itemCount() > 1);
    // Item 0 read, item 1 unread: the toggle flips each, the row follows.
    if (page.item(0).unread)
        page.toggleRead(0);
    if (!page.item(1).unread)
        page.toggleRead(1);
    CHECK(!page.item(0).unread);
    CHECK(!page.row(0).unread());
    CHECK(page.row(1).unread());
    const auto readKey = page.item(0).key, unreadKey = page.item(1).key;

    // Unread only: only the unread ones (the backend kept the marks).
    page.setUnreadOnly(true);
    CHECK(page.unreadOnly());
    waitForActivity(page);
    bool sawUnread = false;
    for (size_t i = 0; i < page.itemCount(); ++i) {
        CHECK(page.item(i).unread);
        CHECK(page.item(i).key != readKey);
        sawUnread |= page.item(i).key == unreadKey;
    }
    CHECK(sawUnread);
    // All read: the caught-up line.
    while (page.itemCount() && page.item(0).unread) {
        for (size_t i = 0; i < page.itemCount(); ++i)
            if (page.item(i).unread)
                page.toggleRead(i);
        page.setUnreadOnly(false);
        page.setUnreadOnly(true);
        waitForActivity(page);
    }
    CHECK(page.itemCount() == 0);
    CHECK_STR(page.statusText(), "You're all caught up.");
}

TEST("activity page: the entry is bright while the feed has unread items; a failing feed") {
    Harness h;
    CHECK(!h.sh->sidebar().activityUnread());
    h.store.setUnreadActivity(2);
    CHECK(h.sh->sidebar().activityUnread());
    h.store.setUnreadActivity(0);
    CHECK(!h.sh->sidebar().activityUnread());

    struct RefusedFeed : fake::FakeBackend {
        using FakeBackend::FakeBackend;
        void loadActivity(ActivityFilter, bool, std::string, ActivityDone done) override {
            app().platform().post([done] {
                ActivityFeed failed;
                failed.error = "not_allowed_token_type";
                done(false, std::move(failed));
            });
        }
    };
    RefusedFeed         rf{h.store, app().platform()};
    screens::Context    refused{app(), h.store, rf, h.ctx.images, {}, {}, {}, {}, {}};
    shell::ActivityPage page(refused, h.sh->avatars());
    page.open();
    waitForActivity(page);
    CHECK_STR(
        page.statusText(), "Couldn't load activity. Try again later. (not_allowed_token_type)"
    );
    CHECK(page.itemCount() == 0);
}

TEST(
    "activity page: the conversation tabs still read Messages | canvas | Files | Bookmarks | "
    "Workflows"
) {
    Harness          h;
    shell::ConvTabs &tabs = h.sh->tabs();
    CHECK(tabs.tabCount() == 5);
    CHECK_STR(tabs.tabText(0), "Messages");
    CHECK_STR(tabs.tabText(2), "Files");
    CHECK_STR(tabs.tabText(3), "Bookmarks");
    CHECK_STR(tabs.tabText(4), "Workflows");
    tabs.setCanvas(true, true, "Plan");
    CHECK_STR(tabs.tabText(1), "Plan");
    tabs.setCanvas(true, false, {});
    CHECK_STR(tabs.tabText(1), "Add canvas");
}

// ── AI assistance → the LLM layer ───────────────────────────────────────────

TEST("settings: the AI providers reach the LLM layer; Summarize's notice opens their page") {
    Harness      h;
    llm::Service ai(app().platform());
    h.ctx.ai = &ai;
    h.sh->applySettings();
    CHECK_FALSE(ai.available()); // the presets, no keys
    REQUIRE(ai.providers().size() == 2);
    h.settings.provider("openai")->key = "sk-test";
    h.settings.ai.push_back({"custom-1", "Box", "http://localhost:8000/v1", {}, "qwen", {}});
    h.settings.aiDefault = "custom-1";
    h.settings.language  = "ja";
    h.sh->applySettings();
    REQUIRE(ai.active() != nullptr);
    CHECK_STR(ai.active()->id, "custom-1");
    CHECK_STR(ai.active()->model, "qwen");
    CHECK_STR(ai.language(), "ja"); // follows the app language until one is picked
    h.settings.aiLanguage = "sv";
    h.settings.aiDefault  = "openai";
    h.sh->applySettings();
    CHECK_STR(ai.language(), "sv");
    CHECK_STR(ai.active()->id, "openai");
    CHECK_STR(ai.active()->model, "gpt-5.6-terra");

    // "Open settings" on the notice: Settings on AI assistance, also when
    // it is open on another page already.
    REQUIRE(bool(h.ctx.openAiSettings));
    h.ctx.openAiSettings();
    pump();
    REQUIRE(h.sh->settingsDialog() != nullptr);
    CHECK(h.sh->settingsDialog()->page() == settings::SettingsDialog::Page::Ai);
    h.sh->settingsDialog()->showPage(settings::SettingsDialog::Page::Storage);
    h.ctx.openAiSettings();
    CHECK(h.sh->settingsDialog()->page() == settings::SettingsDialog::Page::Ai);
    h.ctx.ai = nullptr;
}

// ── Voice input ─────────────────────────────────────────────────────────────

namespace {

std::string toneWav(float amplitude) {
    std::string pcm;
    for (int i = 0; i < 16 * 600; ++i) {
        const int16_t v = int16_t(amplitude * 32767 * std::sin(i * 2 * 3.14159265 * 440 / 16000));
        pcm += char(v & 0xff);
        pcm += char((v >> 8) & 0xff);
    }
    return plat::audio::wavFromPcm16(pcm, 16000, 1);
}

} // namespace

TEST("composer: voice input — the mic, the strip, the dictation at the caret, Escape cancels") {
    const std::string &base = fakellm::server();
    if (base.empty()) {
        std::printf("skip: no python3 for the fake AI provider\n");
        return;
    }
    fakellm::ctl(app().platform(), "POST", "/_ctl/reset");
    const std::string speech = file::join(std::getenv("HOME"), "speech.wav");
    const std::string quiet  = file::join(std::getenv("HOME"), "quiet.wav");
    REQUIRE(file::writeAtomic(speech, toneWav(0.4f)));
    REQUIRE(file::writeAtomic(quiet, toneWav(0)));
    llm::Service ai(app().platform()); // outlives the shell's composers
    Harness      h(&ai);
    using shell::shortcuts::Id;
    auto &c   = h.sh->composer();
    auto *mic = c.button(Id::VoiceInput);
    REQUIRE(mic != nullptr);
    h.sh->applySettings();
    CHECK_FALSE(mic->visible()); // no provider with speech-to-text
    h.settings.provider("anthropic")->key = "sk-ant";
    h.sh->applySettings();
    CHECK_FALSE(mic->visible()); // Anthropic has none
    h.settings.ai.push_back({"custom-1", "Fake", base + "/v1", {}, "m", "gpt-transcribe"});
    h.settings.voiceGlossary = "msga\n  Zed  \n\n";
    h.settings.voiceCleanup  = false;
    h.sh->applySettings();
    CHECK(mic->visible());
    CHECK(ai.voice().glossary() == (std::vector<std::string>{"msga", "Zed"}));

    // Tap the mic: recording, the strip with its meter; tap again: the text
    // lands after what was typed, with a space.
    base::test::setEnv("MSGA_VOICE_FAKE_WAV", speech);
    c.edit().insertText("hello");
    mic->activate();
    shell::VoiceStrip *strip = c.voiceStrip();
    REQUIRE(strip != nullptr);
    CHECK(strip->mode() == shell::VoiceStrip::Mode::Recording);
    CHECK(strip->visible());
    CHECK(c.voiceActiveHere());
    CHECK(mic->tooltip().rfind("Stop and transcribe", 0) == 0);
    CHECK(strip->elapsedText() == "0:00");
    pump(20);
    mic->activate();
    CHECK(strip->mode() == shell::VoiceStrip::Mode::Transcribing);
    for (int i = 0; i < 2000 && c.voiceActiveHere(); ++i)
        app().pump(5);
    CHECK_FALSE(c.voiceActiveHere());
    CHECK(strip->mode() == shell::VoiceStrip::Mode::Hidden);
    CHECK_STR(c.edit().text(), "hello um so the deploy is uh ready");
    CHECK(mic->tooltip().rfind("Voice input", 0) == 0);
    json::Document log;
    REQUIRE(log.parse(fakellm::ctl(app().platform(), "GET", "/_ctl/log").body, nullptr));
    REQUIRE(log.root().size() == 1); // clean-up off: no chat request
    const std::string body(log.root()[0]["body"].str());
    CHECK(body.find("name=\"keywords[]\"\r\n\r\nmsga\r\n") != std::string::npos);
    CHECK(body.find("name=\"keywords[]\"\r\n\r\nZed\r\n") != std::string::npos);
    CHECK(body.find("Conversation: design") != std::string::npos);

    // Escape cancels a recording ahead of everything else.
    mic->activate();
    CHECK(c.voiceActiveHere());
    ui::Event esc{ui::EventType::KeyDown};
    esc.key = plat::Key::Escape;
    CHECK(c.edit().onKey(esc));
    CHECK_FALSE(c.voiceActiveHere());
    CHECK(strip->mode() == shell::VoiceStrip::Mode::Hidden);

    // A silent recording: the strip says so; × dismisses it.
    base::test::setEnv("MSGA_VOICE_FAKE_WAV", quiet);
    mic->activate();
    pump(4);
    mic->activate();
    for (int i = 0; i < 400 && c.voiceActiveHere(); ++i)
        app().pump(5);
    CHECK(strip->mode() == shell::VoiceStrip::Mode::Error);
    CHECK_STR(strip->error(), "No speech was recorded");
    REQUIRE(strip->onCancel);
    strip->onCancel();
    CHECK(strip->mode() == shell::VoiceStrip::Mode::Hidden);
    // Leaving never loses a dictation: the thread panel closing (an ancestor
    // hidden), the Threads page replacing the conversation, another
    // conversation opening — the recording stops, is transcribed all the
    // same, and the text lands where it was started.
    base::test::setEnv("MSGA_VOICE_FAKE_WAV", speech);
    const auto waitIdle = [&] {
        for (int i = 0; i < 2000 && ai.voice().state() != llm::VoiceInput::State::Idle; ++i)
            app().pump(5);
    };
    const model::ConvRef design  = h.sh->current();
    const model::ConvRef general = h.store.findConversation("C0GENERAL");
    const auto          &msgs    = h.store.conversation(design).messages;
    REQUIRE(!msgs.empty());
    const model::Ts root    = msgs.back().ts;
    // Slow answers, so the tests below see the transcriptions in flight.
    const char     *slowStt = R"([{"text":"um so the deploy is uh ready","__delay":0.6},
                              {"text":"um so the deploy is uh ready","__delay":0.6}])";
    fakellm::script(app().platform(), "/v1/audio/transcriptions", slowStt);
    h.sh->openThread(design, root);
    pump();
    shell::Composer *tc = h.sh->threadComposer();
    REQUIRE(tc != nullptr);
    REQUIRE(tc->button(Id::VoiceInput) != nullptr);
    tc->button(Id::VoiceInput)->activate();
    CHECK(tc->voiceActiveHere());
    pump(4);
    h.sh->closeThread();
    pump();
    CHECK(ai.voice().state() == llm::VoiceInput::State::Transcribing);
    // A new dictation meanwhile does not cancel it: both finish.
    c.edit().clear();
    mic->activate();
    CHECK(c.voiceActiveHere());
    pump(4);
    mic->activate();
    waitIdle();
    CHECK_STR(c.edit().text(), "um so the deploy is uh ready");
    h.sh->openThread(design, root);
    pump();
    CHECK_STR(tc->edit().text(), "um so the deploy is uh ready");
    tc->edit().clear();
    h.sh->closeThread();
    pump();
    // The Threads page, then back: the text is in the editor.
    c.edit().clear();
    mic->activate();
    pump(4);
    h.sh->showPage(shell::Shell::Page::Threads);
    pump();
    waitIdle();
    h.sh->open(design);
    pump();
    CHECK_STR(c.edit().text(), "um so the deploy is uh ready");
    // Another conversation: its composer shows nothing of it; the text goes
    // after design's draft.
    c.edit().setText("draft");
    fakellm::script(app().platform(), "/v1/audio/transcriptions", slowStt);
    mic->activate();
    pump(4);
    h.sh->open(general);
    pump();
    CHECK_FALSE(c.voiceActiveHere());
    CHECK(strip->mode() == shell::VoiceStrip::Mode::Hidden);
    CHECK(ai.voice().state() == llm::VoiceInput::State::Transcribing);
    // Back before it is done: the strip shows the transcription.
    h.sh->open(design);
    pump();
    CHECK(c.voiceActiveHere());
    CHECK(strip->mode() == shell::VoiceStrip::Mode::Transcribing);
    h.sh->open(general);
    pump();
    CHECK_STR(c.edit().text(), "");
    waitIdle();
    CHECK_STR(c.edit().text(), "");
    h.sh->open(design);
    pump();
    CHECK_STR(c.edit().text(), "draft um so the deploy is uh ready");
    c.edit().clear();
    // A failure after leaving is shown on coming back.
    base::test::setEnv("MSGA_VOICE_FAKE_WAV", quiet);
    mic->activate();
    pump(4);
    h.sh->open(general);
    pump();
    waitIdle();
    CHECK(strip->mode() == shell::VoiceStrip::Mode::Hidden);
    h.sh->open(design);
    pump();
    CHECK(strip->mode() == shell::VoiceStrip::Mode::Error);
    CHECK_STR(strip->error(), "No speech was recorded");
    strip->onCancel();
    base::test::unsetEnv("MSGA_VOICE_FAKE_WAV");

    // The provider goes: the mic hides.
    h.settings.ai.pop_back();
    h.sh->applySettings();
    CHECK_FALSE(mic->visible());
    file::remove(speech);
    file::remove(quiet);
}

// ── Running workspaces (a session per workspace) ────────────────────────────

namespace {

const std::string kKeyA = "slack:T0LUMEN", kKeyB = "slack:T0SECOND";

// The fixture's backend, counting what reaches its presence link.
struct LiveFake : fake::FakeBackend {
    using fake::FakeBackend::FakeBackend;
    void         setPresenceMode(PresenceMode m) override { mode = m; }
    void         noteUserActivity() override { ++activity; }
    Capabilities capabilities() const override {
        Capabilities c = fake::FakeBackend::capabilities();
        c.huddles      = huddles;
        c.fileUpload   = fileUpload;
        return c;
    }
    bool threadFollowed(ConvRef, Ts root) const override { return root == followedRoot; }
    void requestPresence(UserRef u) override { presenceAsked.push_back(u); }
    void loadFile(const std::string &id, FileDone done) override {
        requestedFile = id;
        done(fileForLink, {});
    }
    void downloadFile(const std::string &url, std::string toPath, Done done) override {
        if (!onFileDownload) {
            fake::FakeBackend::downloadFile(url, std::move(toPath), std::move(done));
            return;
        }
        onFileDownload(url, std::move(toPath), std::move(done));
    }
    void search(
        std::string query, prim::Fn<void(std::vector<SearchHit>)> done, ConvRef onlyIn
    ) override {
        if (searchHits.empty())
            fake::FakeBackend::search(std::move(query), std::move(done), onlyIn);
        else {
            std::vector<SearchHit> hits = searchHits;
            if (onlyIn != kNoConv)
                hits.erase(
                    std::remove_if(
                        hits.begin(),
                        hits.end(),
                        [onlyIn](const SearchHit &h) { return h.conv != onlyIn; }
                    ),
                    hits.end()
                );
            done(std::move(hits));
        }
    }
    void loadMessage(ConvRef c, Ts ts, MessageDone done) override {
        if (onLookupMessage)
            onLookupMessage(c, ts, std::move(done));
        else
            fake::FakeBackend::loadMessage(c, ts, std::move(done));
    }
    void loadThread(ConvRef c, Ts root, Done done) override {
        if (onLoadThread)
            onLoadThread(c, root);
        fake::FakeBackend::loadThread(c, root, std::move(done));
    }
    void loadHistory(ConvRef c, Ts before, Done done) override {
        if (onLoadHistory)
            onLoadHistory(c, before, std::move(done));
        else
            fake::FakeBackend::loadHistory(c, before, std::move(done));
    }
#ifdef MSGA_MULTIBACKEND
    // A service's own links (Mattermost's): taken when this says so.
    bool resolveLink(const std::string &url, LinkDone done) override {
        return onResolveLink && onResolveLink(url, std::move(done));
    }
    prim::Fn<bool(const std::string &, LinkDone)> onResolveLink;
#endif
    std::vector<SearchHit>                                 searchHits;
    prim::Fn<void(ConvRef, Ts, MessageDone)>               onLookupMessage;
    prim::Fn<void(ConvRef, Ts, Done)>                      onLoadHistory;
    prim::Fn<void(ConvRef, Ts)>                            onLoadThread;
    prim::Fn<void(const std::string &, std::string, Done)> onFileDownload;
    std::string                                            requestedFile;
    File                                                   fileForLink;
    std::vector<UserRef>                                   presenceAsked;
    PresenceMode                                           mode     = PresenceMode::Native;
    int                                                    activity = 0;
    bool huddles      = false; // Slack's: banner, pills, huddle notifications
    bool fileUpload   = true;  // false: a forward's files go as links
    Ts   followedRoot = 0;
};

// Two signed-in workspaces the way Accounts runs them: each its own Store
// and backend, attached to the shell; the screens' slots show one.
#ifdef MSGA_HAVE_MESSAGES
screens::ImageCache *gNotifyImages = nullptr; // the live TwoWorkspaces' cache
#endif

struct TwoWorkspaces {
    Store    blank, a, b;
    LiveFake fa{a, app().platform()}, fb{b, app().platform()};
#ifdef MSGA_HAVE_MESSAGES
    screens::ImageCache images{app().platform()};
    screens::Context    ctx{app(), a, fa, images, {}, {}, {}, {}, {}};
#else
    alignas(16) char noCache[16]{};
    screens::Context ctx{
        app(), a, fa, *reinterpret_cast<screens::ImageCache *>(noCache), {}, {}, {}, {}, {}
    };
#endif
    shell::Settings               settings;
    std::unique_ptr<ui::Window>   win;
    std::unique_ptr<shell::Shell> sh;
    std::vector<std::string>      switched;

    explicit TwoWorkspaces(const std::string &notifyPath = {}) {
#ifdef MSGA_HAVE_MESSAGES
        gNotifyImages = &images;
#endif
        for (LiveFake *f : {&fa, &fb}) {
            f->setFixture(MSGA_TEST_ASSETS, base::fromLocal(2026, 9, 21, 16, 0));
            bool done = false;
            f->connect([&](bool ok, const std::string &) { done = ok; });
            for (int i = 0; i < 200 && !done; ++i)
                app().pump(5);
        }
        b.workspaceId   = "T0SECOND";
        b.workspaceName = "Second Co";
        b.updateConversation(b.findConversation("C0DESIGN"), [](Conversation &c) {
            c.name = "second-design";
        });
        plat::WindowDesc d;
        d.size        = {1200, 800};
        d.decorations = plat::Decorations::Custom;
        win           = std::make_unique<ui::Window>(d);
        sh = std::make_unique<shell::Shell>(ctx, *win, settings, std::string(), notifyPath);
        sh->attachWorkspace(kKeyA, a, fa);
        sh->attachWorkspace(kKeyB, b, fb);
        sh->setWorkspaceLive(kKeyA, true);
        sh->setWorkspaceLive(kKeyB, true);
        sh->onSwitchWorkspace = [this](const std::string &key) {
            switched.push_back(key);
            show(key);
        };
        show(kKeyA);
        sh->open(a.findConversation("C0DESIGN"));
        pump();
    }
    ~TwoWorkspaces() {
#ifdef MSGA_HAVE_MESSAGES
        gNotifyImages = nullptr;
#endif
        sh->detachWorkspace(kKeyA);
        sh->detachWorkspace(kKeyB);
        sh.reset();
    }
    // Simulates a restart: a fresh Shell (and window) over the same Stores,
    // loading whatever `notifyPath` has on disk.
    void restart(const std::string &notifyPath) {
        sh->detachWorkspace(kKeyA);
        sh->detachWorkspace(kKeyB);
        sh.reset();
        win.reset();
        plat::WindowDesc d;
        d.size        = {1200, 800};
        d.decorations = plat::Decorations::Custom;
        win           = std::make_unique<ui::Window>(d);
        sh = std::make_unique<shell::Shell>(ctx, *win, settings, std::string(), notifyPath);
        sh->attachWorkspace(kKeyA, a, fa);
        sh->attachWorkspace(kKeyB, b, fb);
        sh->setWorkspaceLive(kKeyA, true);
        sh->setWorkspaceLive(kKeyB, true);
        sh->onSwitchWorkspace = [this](const std::string &key) {
            switched.push_back(key);
            show(key);
        };
        show(kKeyA);
        pump();
    }
    // Accounts::activate: the open one leaves, the slots follow.
    void show(const std::string &key) {
        sh->leaveWorkspace();
        ctx.backend.setTarget(key == kKeyA ? fa : fb);
        ctx.store.setTarget(key == kKeyA ? a : b);
        sh->setWorkspaces(
            {{kKeyA, "T0LUMEN", "Lumen Studio", "", false},
             {kKeyB, "T0SECOND", "Second Co", "", false}},
            key
        );
        sh->setSignedIn(true);
        sh->setLive(true);
        sh->workspaceChanged();
        pump();
    }
    // Someone else's message in `st` (a reply when `thread`).
    void post(Store &st, const char *conv, const char *text) {
        const ConvRef c = st.findConversation(conv);
        Message       m;
        m.ts   = st.conversation(c).latest + 1000;
        m.user = st.findUser("U0MIRA");
        m.text = text;
        st.addMessage(c, std::move(m));
    }
};

// The newest notification shown (0: none). A notification waits for its
// picture to be decoded (the ImageCache worker's job): let that finish first.
uint64_t lastNotification(plat::TestHooks::NotificationProbe *out) {
#ifdef MSGA_HAVE_MESSAGES
    if (gNotifyImages)
        until([] { return gNotifyImages->pending() == 0; });
#endif
    // Ids are caller-chosen (Shell, persisted) now, not a small per-backend
    // counter a scan from 1 could rely on -- maxNotificationId() is the
    // backend's own idea of "the latest one," no scanning needed.
    const uint64_t last = app().platform().testHooks()->maxNotificationId();
    if (last && out)
        app().platform().testHooks()->notificationProbe(last, out);
    return last;
}

} // namespace

#ifdef MSGA_MULTIBACKEND
TEST(
    "workspaces: a link a workspace resolves itself opens there; a late or cancelled answer doesn't"
) {
    TwoWorkspaces     w;
    const std::string kService = "mattermost:T0SECOND"; // not Slack: asked for its own links
    w.sh->detachWorkspace(kKeyB);
    w.sh->attachWorkspace(kService, w.b, w.fb);
    w.sh->setWorkspaceLive(kService, true);
    w.sh->onSwitchWorkspace = [&w](const std::string &key) {
        w.switched.push_back(key);
        w.show(key == kKeyA ? kKeyA : kKeyB);
    };
    model::Backend::LinkDone pending;
    w.fb.onResolveLink = [&pending](const std::string &url, model::Backend::LinkDone done) {
        if (!url.starts_with("https://chat.example.com/team/"))
            return false;
        pending = std::move(done);
        return true;
    };
    const std::string          link = "https://chat.example.com/team/channels/design";
    const ConvRef              here = w.a.findConversation("C0DESIGN");
    model::Backend::LinkTarget there;
    there.conv = w.b.findConversation("C0DESIGN");
    // Its link: opened in that workspace once the answer comes.
    REQUIRE(w.sh->openLink(link));
    pump();
    CHECK(w.switched.empty());
    std::exchange(pending, {})(there, {});
    pump();
    REQUIRE(w.switched.size() == 1);
    CHECK_STR(w.switched[0], kService);
    CHECK(w.sh->current() == there.conv);
    // A public channel I'm not in: joined, then opened.
    model::Backend::LinkTarget unjoined;
    unjoined.conv = w.b.findConversation("C0GENERAL");
    w.b.updateConversation(unjoined.conv, [](Conversation &c) { c.member = false; });
    REQUIRE(w.sh->openLink(link));
    std::exchange(pending, {})(unjoined, {});
    for (int i = 0; i < 200 && w.sh->current() != unjoined.conv; ++i)
        app().pump(5);
    CHECK(w.b.conversation(unjoined.conv).member);
    CHECK(w.sh->current() == unjoined.conv);
    // An answer to an older link than the newest is dropped, and so is one
    // that comes after the user went elsewhere.
    w.show(kKeyA);
    w.sh->open(here);
    pump();
    w.switched.clear();
    REQUIRE(w.sh->openLink(link));
    auto late = std::exchange(pending, {});
    REQUIRE(w.sh->openLink(link));
    auto newer = std::exchange(pending, {});
    late(there, {});
    pump();
    CHECK(w.switched.empty());
    w.sh->open(w.a.findConversation("C0GENERAL"));
    pump();
    newer(there, {});
    pump();
    CHECK(w.switched.empty());
    CHECK(w.sh->current() == w.a.findConversation("C0GENERAL"));
    // Cancelled (the workspace closing): nothing shown; not found: said so.
    REQUIRE(w.sh->openLink(link));
    std::exchange(pending, {})({}, "cancelled");
    pump();
    CHECK_FALSE(w.sh->errorBanner()->visible());
    REQUIRE(w.sh->openLink(link));
    std::exchange(pending, {})({}, "channel_not_found");
    pump();
    CHECK(w.sh->errorBanner()->visible());
    CHECK_STR(w.sh->errorBanner()->text(), "That message or channel isn't available here.");
    // Not its link: left to Slack's parser and the browser.
    CHECK_FALSE(w.sh->openLink("https://example.org/page"));
    w.sh->detachWorkspace(kService);
}
#endif

TEST("workspaces: a background workspace notifies, its name first; the click goes there") {
    TwoWorkspaces  w;
    const uint64_t before = lastNotification(nullptr);
    w.post(w.b, "C0GENERAL", "hello from the other side");
    pump();
    plat::TestHooks::NotificationProbe n;
    const uint64_t                     id = lastNotification(&n);
    REQUIRE(id > before);
    CHECK(n.title.rfind("Second Co \xC2\xB7 ", 0) == 0); // main_window.cpp: "Team · …"
    CHECK(n.body.find("hello from the other side") != std::string::npos);
    // The open workspace's own say nothing about where they come from.
    w.post(w.a, "C0GENERAL", "and from here");
    pump();
    const uint64_t here = lastNotification(&n);
    REQUIRE(here > id);
    CHECK(n.title.find("\xC2\xB7") == std::string::npos);
    // A click: that workspace opens, on that chat.
    plat::Event e;
    e.type = plat::EventType::NotificationActivated;
    e.id   = id;
    w.sh->handleAppEvent(e);
    pump();
    REQUIRE(w.switched.size() == 1);
    CHECK_STR(w.switched[0], kKeyB);
    CHECK(&w.ctx.store() == &w.b);
    CHECK(w.sh->current() == w.b.findConversation("C0GENERAL"));
    // A muted workspace says nothing.
    w.a.workspaceMuted = true;
    w.post(w.a, "C0GENERAL", "shh");
    pump();
    CHECK(lastNotification(nullptr) == here);
}

#ifdef MSGA_MULTIBACKEND
TEST("sort: the DMs of workspaces that share them sort by one choice") {
    TwoWorkspaces   w;
    shell::Sidebar &sb = w.sh->sidebar();
    w.a.directScope = w.b.directScope = "mattermost:https://chat.example.com|U1";
    w.show(kKeyA);
    sb.setSort("#direct", {shell::SectionSort::By::Alpha});
    sb.setSort("#channels", {shell::SectionSort::By::Recent});
    pump();
    // The DMs' choice under the scope, the channels' under the workspace.
    for (const auto &p : w.settings.sidebarSorts)
        CHECK_STR(p.workspace, p.section == "#direct" ? w.a.directScope : kKeyA);
    // The other team: the same DM sort, its own channels'.
    w.show(kKeyB);
    const shell::Sidebar::Sorts &b = sb.sorts();
    REQUIRE(b.count("#direct"));
    CHECK(b.at("#direct").by == shell::SectionSort::By::Alpha);
    CHECK_FALSE(b.count("#channels"));
    // Changed there: back in the first too.
    sb.setSort("#direct", {shell::SectionSort::By::Recent});
    pump();
    w.show(kKeyA);
    REQUIRE(sb.sorts().count("#direct"));
    CHECK(sb.sorts().at("#direct").by == shell::SectionSort::By::Recent);
    CHECK(sb.sorts().at("#channels").by == shell::SectionSort::By::Recent);
}

TEST("sort: a DM choice a team kept before it shared stands in, then moves to the scope") {
    TwoWorkspaces     w;
    shell::Sidebar   &sb    = w.sh->sidebar();
    const std::string scope = "mattermost:https://chat.example.com|U1";
    w.a.directScope = w.b.directScope = scope;
    w.settings.sidebarSorts.push_back(
        {kKeyB, "#direct", shell::SectionSort{shell::SectionSort::By::Alpha}.encode()}
    );
    w.show(kKeyB);
    REQUIRE(sb.sorts().count("#direct"));
    CHECK(sb.sorts().at("#direct").by == shell::SectionSort::By::Alpha);
    // The next save keeps it under the scope alone: the other team has it.
    sb.setSort("#channels", {shell::SectionSort::By::Recent});
    pump();
    for (const auto &p : w.settings.sidebarSorts)
        CHECK_STR(p.workspace, p.section == "#direct" ? scope : kKeyB);
    w.show(kKeyA);
    REQUIRE(sb.sorts().count("#direct"));
    CHECK(sb.sorts().at("#direct").by == shell::SectionSort::By::Alpha);
}

TEST("workspaces: DMs another workspace announces don't notify here, or count twice") {
    TwoWorkspaces    w;
    plat::TestHooks *hooks   = app().platform().testHooks();
    auto             settles = [](const prim::Fn<bool()> &done) {
        for (int i = 0; i < 400 && !done(); ++i)
            app().pump(5);
        return done();
    };
    // The app badge: the second workspace's unread DMs leave it (the
    // first's still count), and reading them there changes nothing.
    if (hooks && hooks->badgeCount() >= 0) {
        pump();
        const int both = hooks->badgeCount();
        w.b.setDirectElsewhere(true);
        REQUIRE(settles([&] { return hooks->badgeCount() < both; }));
        const int without = hooks->badgeCount();
        CHECK(without > 0); // the first workspace's DMs and mentions
        const ConvRef mira = w.b.findConversation("D0MIRA");
        w.b.markRead(mira, w.b.conversation(mira).latest);
        app().pump(100);
        CHECK(hooks->badgeCount() == without);
    }
    // A new DM there: no notification (the one that announces says it).
    w.b.setDirectElsewhere(true);
    const uint64_t before = lastNotification(nullptr);
    w.post(w.b, "D0MIRA", "only once");
    pump();
    CHECK(lastNotification(nullptr) == before);
    // Its channels still notify, and its DMs do once it announces them.
    w.post(w.b, "C0GENERAL", "a channel");
    pump();
    const uint64_t channel = lastNotification(nullptr);
    CHECK(channel > before);
    w.b.setDirectElsewhere(false);
    w.post(w.b, "D0MIRA", "now from here");
    pump();
    CHECK(lastNotification(nullptr) > channel);
}
#endif

TEST("notifications: keep-in-place focuses without the Wayland re-map") {
    TwoWorkspaces w;
    auto         *hooks = app().platform().testHooks();
    auto          click = [&](uint64_t id) {
        plat::Event e;
        e.type = plat::EventType::NotificationActivated;
        e.id   = id;
        w.sh->handleAppEvent(e);
        pump();
    };
    const uint64_t before = lastNotification(nullptr);
    w.post(w.b, "C0GENERAL", "come look");
    pump();
    const uint64_t id = lastNotification(nullptr);
    REQUIRE(id > before);
    // Settings → Notifications "keep the window in place": activateInPlace(),
    // so the compositor does not move the window to its workspace.
    w.settings.notifyKeepInPlace = true;
    click(id);
    CHECK(hooks->activatedInPlace(w.win->native()));
    // Default: the click raises the window through activate() (the Wayland
    // backend re-maps there).
    w.settings.notifyKeepInPlace = false;
    w.post(w.b, "D0MIRA", "and again"); // general is open now: no alert from it
    pump();
    const uint64_t id2 = lastNotification(nullptr);
    REQUIRE(id2 > id);
    click(id2);
    CHECK_FALSE(hooks->activatedInPlace(w.win->native()));
}

TEST("workspaces: each tile shows its own dot; the badge sums the unmuted ones") {
    TwoWorkspaces w;
    const ConvRef bGeneral = w.b.findConversation("C0GENERAL");
    const ConvRef aGeneral = w.a.findConversation("C0GENERAL");
    // Everything read in both, to start from nothing.
    for (Store *st : {&w.a, &w.b})
        for (ConvRef c = 0; c < st->conversationCount(); ++c)
            if (st->conversation(c).latest)
                st->markRead(c, st->conversation(c).latest);
    pump();
    REQUIRE(until([&] { return w.sh->workspaceDot(kKeyB) == 0; }));
    CHECK(w.sh->workspaceDot(kKeyA) == 0);
    CHECK(app().platform().testHooks()->badgeCount() == 0);

    // Plain activity in the background one: its tile turns blue, the open one stays.
    w.post(w.b, "C0GENERAL", "news");
    REQUIRE(until([&] { return w.sh->workspaceDot(kKeyB) == 1; }));
    CHECK(w.sh->workspaceDot(kKeyA) == 0);
    // A mention: red, and it counts on the launcher badge.
    w.post(w.b, "C0GENERAL", "<@U0ALEX> look");
    REQUIRE(w.b.conversation(bGeneral).mentions == 1);
    REQUIRE(until([&] { return w.sh->workspaceDot(kKeyB) == 2; }));
    CHECK(app().platform().testHooks()->badgeCount() == 1);
    // One in the open workspace too: both add up.
    // (The open workspace recounts after its burst too: attentionSoon.)
    w.post(w.a, "C0GENERAL", "<@U0ALEX> here too");
    REQUIRE(until([&] { return w.sh->workspaceDot(kKeyA) == 2; }));
    CHECK(app().platform().testHooks()->badgeCount() == 2);
    // A muted workspace keeps its dot but leaves the totals.
    w.b.workspaceMuted = true;
    w.a.markRead(aGeneral, w.a.conversation(aGeneral).latest);
    REQUIRE(until([&] { return app().platform().testHooks()->badgeCount() == 0; }));
    CHECK(w.sh->workspaceDot(kKeyB) == 2);
    w.b.workspaceMuted = false;
    // Switching keeps each one's state: the tiles trade places, nothing reloads.
    w.show(kKeyB);
    CHECK(w.sh->workspaceDot(kKeyB) == 2);
    CHECK(w.sh->workspaceDot(kKeyA) == 0);
    CHECK(app().platform().testHooks()->badgeCount() == 1);
}

TEST("workspaces: switching shows the other Store; each keeps its chat and drafts") {
    TwoWorkspaces w;
    const ConvRef design = w.a.findConversation("C0DESIGN");
    REQUIRE(w.sh->current() == design);
    w.sh->composer().edit().insertText("half a thought");
    w.show(kKeyB);
    CHECK(w.sh->current() == kNoConv);
    CHECK(w.sh->sidebar().rowState(w.b.findConversation("C0DESIGN")).exists);
    // The same ConvRef in the other workspace is another conversation: no draft.
    w.sh->open(w.b.findConversation("C0DESIGN"));
    pump();
    CHECK_STR(w.sh->composer().edit().text(), "");
    CHECK_STR(w.ctx.store().displayName(w.sh->current()), "second-design");
    w.show(kKeyA);
    w.sh->open(design);
    pump();
    CHECK_STR(w.sh->composer().edit().text(), "half a thought");
}

// The exit crash: ~Accounts moved the slot to the blank Store with a chat
// and its thread still open, and the Users it told the views rebuilt the
// message list from a ConvRef the blank Store lacks.
TEST("workspaces: the slot leaving for the blank Store under an open chat and thread") {
    TwoWorkspaces w;
    const ConvRef design = w.a.findConversation("C0DESIGN");
    const Ts      root   = w.fa.findTs(design, "Proposal B");
    REQUIRE(root != 0);
    w.sh->openThread(design, root);
    pump();
    REQUIRE(w.sh->threadOpen());
    // Without the screens letting go first: a stale ref reads as nothing.
    w.ctx.store.setTarget(w.blank);
    pump();
    w.ctx.store.setTarget(w.a);
    pump();
    // Accounts' teardown: the screens let go, then the slot moves.
    w.sh->leaveWorkspace();
    w.ctx.backend.setTarget(w.fa);
    w.ctx.store.setTarget(w.blank);
    pump();
    CHECK(w.sh->current() == kNoConv);
    CHECK_FALSE(w.sh->threadOpen());
}

TEST("history: back and forward cross workspaces; a signed-out one's entries go") {
    TwoWorkspaces w;
    const ConvRef aDesign  = w.a.findConversation("C0DESIGN");
    const ConvRef aGeneral = w.a.findConversation("C0GENERAL");
    const ConvRef bGeneral = w.b.findConversation("C0GENERAL");
    w.sh->open(aGeneral);
    w.show(kKeyB); // switching keeps the history (a location names its workspace)
    w.sh->open(bGeneral);
    pump();
    // Back: into the other workspace, on the chat open there, not its last.
    REQUIRE(w.sh->navigateHistory(true));
    pump();
    REQUIRE(!w.switched.empty());
    CHECK_STR(w.switched.back(), kKeyA);
    CHECK(&w.ctx.store() == &w.a);
    CHECK(w.sh->current() == aGeneral);
    REQUIRE(w.sh->navigateHistory(true));
    CHECK(w.sh->current() == aDesign);
    CHECK_FALSE(w.sh->navigateHistory(true));
    // Forward twice: back in the second workspace.
    REQUIRE(w.sh->navigateHistory(false));
    CHECK(w.sh->current() == aGeneral);
    REQUIRE(w.sh->navigateHistory(false));
    pump();
    CHECK(&w.ctx.store() == &w.b);
    CHECK(w.sh->current() == bGeneral);
    // A manual switch and a direct open; then the second signs out: its
    // entries go, back stays in this workspace.
    w.show(kKeyA);
    w.sh->open(aDesign);
    w.sh->purgeHistory(kKeyB);
    const size_t switches = w.switched.size();
    REQUIRE(w.sh->navigateHistory(true));
    CHECK(w.sh->current() == aGeneral);
    CHECK(w.switched.size() == switches);
    CHECK(&w.ctx.store() == &w.a);
}

TEST("zen mode: each workspace keeps its own") {
    TwoWorkspaces         w;
    shell::SidebarFooter &f = w.sh->sidebar().footer();
    REQUIRE(!f.zenOn());
    f.toggleZen();
    CHECK(w.settings.zenMode(kKeyA));
    CHECK_FALSE(w.settings.zenMode(kKeyB));
    w.show(kKeyB);
    CHECK_FALSE(f.zenOn());
    w.show(kKeyA);
    CHECK(f.zenOn());
}

namespace {
// Its sections (workspace, key) as the settings keep them.
std::vector<std::string> collapsedPrefs(const shell::Settings &s) {
    std::vector<std::string> out;
    for (const auto &p : s.sidebarCollapsed)
        out.push_back(p.workspace + " " + p.section);
    return out;
}
std::vector<std::string> sortPrefs(const shell::Settings &s) {
    std::vector<std::string> out;
    for (const auto &p : s.sidebarSorts)
        out.push_back(p.workspace + " " + p.section + " " + p.sort);
    return out;
}
} // namespace

TEST("collapse: each workspace keeps its own, across switches and a restart") {
    TwoWorkspaces   w;
    const ConvRef   engA = w.a.findConversation("C0ENG");
    const ConvRef   engB = w.b.findConversation("C0ENG");
    const ConvRef   dmB  = w.b.findConversation("D0MIRA");
    shell::Sidebar *sb   = &w.sh->sidebar();
    REQUIRE(sb->toggleSection("Channels"));
    pump();
    CHECK_FALSE(sb->rowState(engA).visible);
    CHECK(
        collapsedPrefs(w.settings) == std::vector<std::string>{kKeyA + std::string(" #channels")}
    );
    // The other one has nothing collapsed: none of the first one's leaks in.
    w.show(kKeyB);
    CHECK(sb->collapsed().empty());
    CHECK(sb->rowState(engB).visible);
    REQUIRE(sb->toggleSection("Direct messages"));
    pump();
    CHECK_FALSE(sb->rowState(dmB).visible);
    const std::vector<std::string> both = {
        kKeyA + std::string(" #channels"), kKeyB + std::string(" #direct")
    };
    CHECK(collapsedPrefs(w.settings) == both);
    w.show(kKeyA);
    CHECK_FALSE(sb->rowState(engA).visible);
    CHECK(sb->rowState(w.a.findConversation("D0MIRA")).visible);
    CHECK(collapsedPrefs(w.settings) == both);
    // A restart opens with each one's own.
    w.restart({});
    sb = &w.sh->sidebar();
    CHECK_FALSE(sb->rowState(engA).visible);
    w.show(kKeyB);
    CHECK(sb->rowState(engB).visible);
    CHECK_FALSE(sb->rowState(dmB).visible);
    CHECK(collapsedPrefs(w.settings) == both);
    // Expanded again: nothing left for it.
    REQUIRE(sb->toggleSection("Direct messages"));
    pump();
    CHECK(sb->rowState(dmB).visible);
    CHECK(
        collapsedPrefs(w.settings) == std::vector<std::string>{kKeyA + std::string(" #channels")}
    );
}

TEST("collapse: a chat opened in a collapsed section opens it up, not stored") {
    TwoWorkspaces   w;
    const ConvRef   eng = w.a.findConversation("C0ENG");
    shell::Sidebar &sb  = w.sh->sidebar();
    REQUIRE(sb.toggleSection("Channels"));
    pump();
    w.sh->open(eng);
    pump();
    CHECK(sb.rowState(eng).visible);
    CHECK(sb.collapsed().count("#channels"));
    // Open through rebuilds and the open workspace's own workspaceChanged
    // (connected, its icon), and another section's click stores only that.
    sb.rebuild();
    w.sh->workspaceChanged();
    pump();
    CHECK(sb.rowState(eng).visible);
    REQUIRE(sb.toggleSection("Direct messages"));
    pump();
    const std::vector<std::string> both = {
        kKeyA + std::string(" #channels"), kKeyA + std::string(" #direct")
    };
    CHECK(collapsedPrefs(w.settings) == both);
    // Back from another workspace, it is collapsed again.
    w.show(kKeyB);
    w.show(kKeyA);
    CHECK_FALSE(sb.rowState(eng).visible);
    // Opened up, one click collapses it (it already is, for the settings).
    w.sh->open(eng);
    pump();
    REQUIRE(sb.toggleSection("Channels"));
    pump();
    CHECK_FALSE(sb.rowState(eng).visible);
    CHECK(collapsedPrefs(w.settings) == both);
    REQUIRE(sb.toggleSection("Channels"));
    pump();
    CHECK(sb.rowState(eng).visible);
    CHECK(collapsedPrefs(w.settings) == std::vector<std::string>{kKeyA + std::string(" #direct")});
}

TEST("collapse: a deleted section's state and sort go, deleted here or while another is open") {
    TwoWorkspaces        w;
    shell::Sidebar      &sb   = w.sh->sidebar();
    const Store::Section work = {"S0WORK", "Work", "", {"C0ENG"}};
    const Store::Section play = {"S0PLAY", "Play", "", {"C0RANDOM"}};
    w.a.setSections({work, play}, true); // the server's whole list
    w.b.setSections({}, true);           // the other one has none
    pump();
    REQUIRE(sb.toggleSection("Work"));
    REQUIRE(sb.toggleSection("Play"));
    sb.setSort("S0PLAY", {shell::SectionSort::By::Alpha});
    pump();
    const std::vector<std::string> both = {kKeyA + " S0PLAY", kKeyA + " S0WORK"};
    CHECK(collapsedPrefs(w.settings) == both);
    CHECK(sortPrefs(w.settings) == std::vector<std::string>{kKeyA + " S0PLAY alpha"});
    // Deleted here or in another client: its state and its sort go.
    w.a.setSections({work});
    pump();
    CHECK(collapsedPrefs(w.settings) == std::vector<std::string>{kKeyA + " S0WORK"});
    CHECK(w.settings.sidebarSorts.empty());
    // Deleted while another workspace is open: gone on coming back, and
    // the other one's list never touched this one's.
    w.show(kKeyB);
    w.a.setSections({});
    pump();
    CHECK(collapsedPrefs(w.settings) == std::vector<std::string>{kKeyA + " S0WORK"});
    w.show(kKeyA);
    CHECK(collapsedPrefs(w.settings).empty());
    CHECK(sb.collapsed().empty());
}

TEST("collapse: nothing goes before the whole list came; then those deleted while closed do") {
    TwoWorkspaces        w;
    const Store::Section work   = {"S0WORK", "Work", "", {"C0ENG"}};
    // A restart: the settings name sections the Store has not listed yet
    // (the list is not cached).
    w.settings.sidebarCollapsed = {{kKeyA, "#channels"}, {kKeyA, "S0GONE"}, {kKeyA, "S0WORK"}};
    w.settings.sidebarSorts     = {{kKeyA, "S0GONE", "alpha"}, {kKeyA, "S0WORK", "alpha"}};
    w.restart({});
    shell::Sidebar &sb = w.sh->sidebar();
    sb.rebuild();
    CHECK(collapsedPrefs(w.settings).size() == 3);
    CHECK(sb.collapsed().size() == 3);
    // A section made here before the list came is no whole list either.
    w.a.setSections({work});
    pump();
    CHECK(collapsedPrefs(w.settings).size() == 3);
    CHECK(w.settings.sidebarSorts.size() == 2);
    CHECK_FALSE(sb.rowState(w.a.findConversation("C0ENG")).visible);
    // The server's answer: S0GONE was deleted while msga was closed.
    w.a.setSections({work}, true);
    pump();
    const std::vector<std::string> left = {kKeyA + " #channels", kKeyA + " S0WORK"};
    CHECK(collapsedPrefs(w.settings) == left);
    CHECK(sortPrefs(w.settings) == std::vector<std::string>{kKeyA + " S0WORK alpha"});
    CHECK_FALSE(sb.rowState(w.a.findConversation("C0ENG")).visible);
}

TEST("collapse: a detached workspace's Store prunes nothing until it is opened again") {
    TwoWorkspaces        w;
    shell::Sidebar      &sb   = w.sh->sidebar();
    const Store::Section work = {"S0WORK", "Work", "", {"C0ENG"}};
    const Store::Section play = {"S0PLAY", "Play", "", {"C0RANDOM"}};
    w.a.setSections({work, play}, true);
    pump();
    REQUIRE(sb.toggleSection("Play"));
    pump();
    w.sh->detachWorkspace(kKeyA); // signed out after its session expired
    w.a.setSections({work});
    pump();
    sb.rebuild();
    CHECK(collapsedPrefs(w.settings) == std::vector<std::string>{kKeyA + " S0PLAY"});
    CHECK(sb.collapsed().count("S0PLAY"));
    // Attached and opened again, its whole list counts.
    w.sh->attachWorkspace(kKeyA, w.a, w.fa);
    w.show(kKeyB);
    w.show(kKeyA);
    CHECK(collapsedPrefs(w.settings).empty());
}

TEST("collapse: a signed-out workspace's go; signed in again it starts afresh") {
    TwoWorkspaces   w;
    shell::Sidebar &sb = w.sh->sidebar();
    REQUIRE(sb.toggleSection("Channels"));
    sb.setSort("#direct", {shell::SectionSort::By::Alpha});
    pump();
    w.show(kKeyB);
    REQUIRE(sb.toggleSection("Channels"));
    sb.setSort("#direct", {shell::SectionSort::By::Recent});
    pump();
    w.show(kKeyA);
    w.sh->forgetSidebarPrefs(kKeyB);
    CHECK(collapsedPrefs(w.settings) == std::vector<std::string>{kKeyA + " #channels"});
    CHECK(sortPrefs(w.settings) == std::vector<std::string>{kKeyA + " #direct alpha"});
    CHECK_FALSE(sb.rowState(w.a.findConversation("C0ENG")).visible);
    // The open one: nothing of it is stored back afterwards.
    w.sh->forgetSidebarPrefs(kKeyA);
    CHECK(collapsedPrefs(w.settings).empty());
    CHECK(w.settings.sidebarSorts.empty());
    CHECK(sb.collapsed().empty());
    CHECK(sb.rowState(w.a.findConversation("C0ENG")).visible);
    w.show(kKeyB);
    w.show(kKeyA);
    CHECK(sb.rowState(w.a.findConversation("C0ENG")).visible);
    CHECK(collapsedPrefs(w.settings).empty());
}

TEST("profile card: someone's presence is asked for as it opens; mine isn't") {
    TwoWorkspaces w;
    const UserRef mira = w.a.findUser("U0MIRA");
    w.fa.presenceAsked.clear();
    w.sh->profiles().hover(mira, {400, 400, 36, 36}, shell::ProfileCards::Click);
    REQUIRE(w.sh->profiles().card() != nullptr);
    REQUIRE(w.fa.presenceAsked.size() == 1);
    CHECK(w.fa.presenceAsked[0] == mira);
    w.sh->profiles().hover(w.a.me, {400, 400, 36, 36}, shell::ProfileCards::Click);
    REQUIRE(w.sh->profiles().card() != nullptr);
    CHECK(w.fa.presenceAsked.size() == 1);
}

TEST("header: names, presence, DND and my phantom state follow the Store") {
    TwoWorkspaces w;
    Store        &st   = w.a;
    const ConvRef dm   = st.findConversation("D0MIRA");
    const UserRef mira = st.findUser("U0MIRA");
    w.fa.presenceAsked.clear();
    w.sh->open(dm);
    pump();
    // The peer's presence is asked for on open.
    REQUIRE(w.fa.presenceAsked.size() == 1);
    CHECK(w.fa.presenceAsked[0] == mira);
    using P              = shell::Avatar::Presence;
    st.user(mira).active = true;
    st.usersChanged();
    pump();
    CHECK(w.sh->header().avatarPresence() == int(P::Active));
    st.user(mira).active = false;
    st.usersChanged();
    pump();
    CHECK(w.sh->header().avatarPresence() == int(P::Away));
    st.user(mira).dnd = true;
    st.usersChanged();
    pump();
    CHECK(w.sh->header().avatarPresence() == int(P::Dnd));
    st.user(mira).dnd         = false;
    st.user(mira).unavailable = true; // an unreachable peer is phantom too
    st.usersChanged();
    pump();
    CHECK(w.sh->header().avatarPresence() == int(P::Phantom));
    // A name that changes later: the title and "Message …" follow.
    st.user(mira).displayName = "Mira O.";
    st.usersChanged();
    pump();
    CHECK_STR(w.sh->header().title()->text(), st.displayName(dm));
    CHECK(w.sh->header().title()->text().find("Mira O.") != std::string::npos);
    CHECK(w.sh->composer().edit().accessibleName().find("Mira O.") != std::string::npos);
}

#ifdef MSGA_SELF_UPDATE
TEST("updates: opening chats leaves the update check and its events alone") {
    Harness         h;
    net::Client     client(app().platform());
    update::Updater u(app().platform(), client, 1);
    u.setUrls("http://127.0.0.1:9/msga.manifest", "http://127.0.0.1:9/msga");
    h.sh->setUpdater(&u);
    // Every open stamps a visit (Sidebar::onVisitedChanged).
    h.sh->open(h.conv("C0GENERAL"));
    h.sh->open(h.conv("D0MIRA"));
    pump();
    REQUIRE(!h.sh->errorBanner()->visible());
    u.checkNow(); // nothing listens on 127.0.0.1:9: Failed reaches the banner
    for (int i = 0; i < 400 && !h.sh->errorBanner()->visible(); ++i)
        app().pump(5);
    CHECK(h.sh->errorBanner()->visible());
    CHECK_FALSE(h.sh->errorBanner()->text().empty());
    h.sh->setUpdater(nullptr);
}
#endif

#ifdef MSGA_HAVE_MESSAGES
TEST("thread panel: a reply isn't read while the window is in the background, nor once closed") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    const Ts      root   = h.backend.findTs(design, "Proposal B");
    REQUIRE(root != 0);
    h.backend.setThreadFollowed(design, root, true);
    const UserRef mira  = h.store.findUser("U0MIRA");
    auto          focus = [&](bool in) {
        plat::Event e;
        e.type   = in ? plat::EventType::FocusIn : plat::EventType::FocusOut;
        e.window = &h.win->native();
        h.win->handle(e);
    };
    auto wait = [] { // well past the list's edge check
        for (int i = 0; i < 60; ++i)
            app().pump(5);
    };
    h.sh->openThread(design, root);
    wait();
    REQUIRE(h.store.unreadThreads() == 0);
    // Left open in the background: the reply stays unread...
    focus(false);
    h.backend.postAs(design, mira, "one more thing", root);
    h.backend.setThreadFollowed(design, root, true); // the fake counts again
    wait();
    CHECK(h.store.unreadThreads() == 1);
    // ...until the window is back in front.
    focus(true);
    CHECK(until([&] { return h.store.unreadThreads() == 0; }));
    // Focused: read as it lands.
    h.backend.postAs(design, mira, "and another", root);
    h.backend.setThreadFollowed(design, root, true);
    CHECK(until([&] { return h.store.unreadThreads() == 0; }));
    // Closed: the panel keeps the thread, but nobody sees it.
    h.sh->closeThread();
    h.backend.postAs(design, mira, "still with me?", root);
    h.backend.setThreadFollowed(design, root, true);
    wait();
    CHECK(h.store.unreadThreads() == 1);
    focus(false);
    focus(true);
    wait();
    CHECK(h.store.unreadThreads() == 1);
    h.sh->openThread(design, root);
    CHECK(until([&] { return h.store.unreadThreads() == 0; }));
}
#endif

TEST("thread panel: a narrow window keeps it inside, a wider one brings the saved width back") {
    if (!app().platform().hasWindows())
        return; // it resizes the window: a single surface keeps the size the OS gives
    Harness       h;
    plat::Window &w      = h.win->native();
    const ConvRef design = h.conv("C0DESIGN");
    const Ts      root   = h.backend.findTs(design, "Proposal B");
    REQUIRE(root != 0);
    h.sh->openThread(design, root);
    pump();
    REQUIRE(h.sh->threadPanel());
    CHECK(int(std::lround(h.sh->threadPanel()->width())) == h.settings.threadWidth);
    w.setSize({900, 600});
    pump();
    const ui::RectF r = h.sh->threadPanel()->windowRect();
    CHECK(r.x + r.w <= 900.5f); // not past the window's right edge
    CHECK(r.w > 0);
    CHECK(h.settings.threadWidth == 360); // the saved width is untouched
    w.setSize({1600, 900});
    pump();
    CHECK(int(std::lround(h.sh->threadPanel()->width())) == 360);
}

TEST("thread panel: in a narrow window it opens at half and the splitter still moves it") {
    if (!app().platform().hasWindows())
        return; // it resizes the window: a single surface keeps the size the OS gives
    Harness       h;
    plat::Window &w      = h.win->native();
    const ConvRef design = h.conv("C0DESIGN");
    const Ts      root   = h.backend.findTs(design, "Proposal B");
    REQUIRE(root != 0);
    w.setSize({900, 600});
    h.sh->openThread(design, root);
    pump();
    REQUIRE(h.sh->threadPanel());
    ui::View   *area = h.sh->threadPanel()->parent();
    const float body = area->parent()->width() - 7; // the splitter
    REQUIRE(body < 360 + 360);                      // too narrow for the saved 360
    CHECK(std::fabs(area->width() - std::floor(body / 2)) <= 1);
    h.settings.threadWidth = 220; // as a drag would leave it
    area->parent()->invalidateLayout();
    pump();
    CHECK(int(std::lround(area->width())) == 220);
}

TEST("thread panel: dragged well past its widest it takes the whole room, and drags back") {
    if (!app().platform().hasWindows())
        return; // it resizes the window: a single surface keeps the size the OS gives
    Harness       h;
    plat::Window &w      = h.win->native();
    const ConvRef design = h.conv("C0DESIGN");
    const Ts      root   = h.backend.findTs(design, "Proposal B");
    REQUIRE(root != 0);
    w.setSize({900, 600});
    h.sh->openThread(design, root);
    pump();
    REQUIRE(h.sh->threadPanel());
    ui::View *area     = h.sh->threadPanel()->parent();
    ui::View *body     = area->parent();
    ui::View *splitter = body->child(1);
    ui::View *messages = body->child(0);
    auto      send     = [&](plat::EventType t, float x, float y) {
        plat::Event e;
        e.type   = t;
        e.window = &w;
        e.pos    = {x, y};
        h.win->handle(e);
    };
    auto drag = [&](float dx) {
        const ui::RectF r = splitter->windowRect();
        const float     x = r.x + r.w / 2, y = r.y + r.h / 2;
        send(plat::EventType::PointerMove, x, y);
        send(plat::EventType::PointerDown, x, y);
        for (int i = 1; i <= 10; ++i)
            send(plat::EventType::PointerMove, x + dx * i / 10, y);
        send(plat::EventType::PointerUp, x + dx, y);
        pump();
    };
    const float room = body->width() - 7;
    drag(-60); // within range: the line follows the pointer
    CHECK(messages->visible());
    CHECK(std::fabs(area->width() - std::floor(room / 2)) <= 1); // already at its widest here
    drag(-(room / 2));                                           // far past it
    CHECK(!messages->visible());
    CHECK(std::fabs(area->width() - room) <= 1);
    drag(room / 2); // back
    CHECK(messages->visible());
    CHECK(area->width() < room - 100);
    drag(-(room / 2));
    REQUIRE(!messages->visible());
    h.sh->closeThread(); // closing ends it: the next thread opens beside the messages
    pump();
    CHECK(messages->visible());
}

TEST("thread panel: at full width, whatever needs the messages brings them back") {
    Harness       h;
    plat::Window &w      = h.win->native();
    const ConvRef design = h.conv("C0DESIGN");
    const Ts      root   = h.backend.findTs(design, "Proposal B");
    REQUIRE(root != 0);
    w.setSize({900, 600});
    h.sh->openThread(design, root);
    pump();
    REQUIRE(h.sh->threadPanel());
    ui::View *area     = h.sh->threadPanel()->parent();
    ui::View *body     = area->parent();
    ui::View *splitter = body->child(1);
    ui::View *messages = body->child(0);
    auto      send     = [&](plat::EventType t, float x, float y) {
        plat::Event e;
        e.type   = t;
        e.window = &w;
        e.pos    = {x, y};
        h.win->handle(e);
    };
    auto full = [&] {
        const ui::RectF r = splitter->windowRect();
        const float     x = r.x + r.w / 2, y = r.y + r.h / 2;
        send(plat::EventType::PointerMove, x, y);
        send(plat::EventType::PointerDown, x, y);
        send(plat::EventType::PointerMove, x - body->width(), y);
        send(plat::EventType::PointerUp, x - body->width(), y);
        pump();
        return !messages->visible();
    };
    // The focus in the messages' composer moves to the thread's, not nowhere.
    h.sh->composer().edit().focus();
    REQUIRE(full());
    ui::View *f = h.win->focusView();
    CHECK(f && area->isAncestorOf(f));
    // The search opens over the messages, shown and focused.
    h.sh->openSearch();
    pump();
    CHECK(messages->visible());
    f = h.win->focusView();
    CHECK(f && messages->isAncestorOf(f) && !h.sh->composer().isAncestorOf(f));
    // Going full again closes that search: the next one opens rather than closes.
    REQUIRE(full());
    h.sh->openSearch();
    pump();
    CHECK(messages->visible());
    f = h.win->focusView();
    CHECK(f && messages->isAncestorOf(f) && !h.sh->composer().isAncestorOf(f));
    // The header's tabs, the same conversation picked again, a jump in it.
    REQUIRE(full());
    h.sh->showCanvas(false);
    pump();
    CHECK(messages->visible());
    REQUIRE(full());
    h.sh->open(design);
    pump();
    CHECK(messages->visible());
    CHECK(h.sh->threadOpen()); // the thread stays, beside them
    REQUIRE(full());
    h.sh->jumpToMessage(design, root, 0);
    pump();
    CHECK(messages->visible());
}

TEST("thread panel: a window too narrow for both covers the messages, a wider one splits again") {
    if (!app().platform().hasWindows())
        return; // it resizes the window: a single surface keeps the size the OS gives
    Harness       h;
    plat::Window &w      = h.win->native();
    const ConvRef design = h.conv("C0DESIGN");
    const Ts      root   = h.backend.findTs(design, "Proposal B");
    REQUIRE(root != 0);
    w.setSize({640, 600});
    h.sh->composer().edit().focus(); // where a reply bar's click leaves it
    h.sh->openThread(design, root);
    pump();
    REQUIRE(h.sh->threadPanel());
    ui::View *area     = h.sh->threadPanel()->parent();
    ui::View *body     = area->parent();
    ui::View *messages = body->child(0);
    ui::View *splitter = body->child(1);
    REQUIRE(body->width() < 360 + 200 + 7);
    CHECK(!messages->visible());
    CHECK(!splitter->visible());
    CHECK(std::fabs(area->width() - body->width()) <= 1);
    ui::View *f = h.win->focusView();
    CHECK(f && area->isAncestorOf(f)); // the thread's composer, not nowhere
#ifdef MSGA_HAVE_MESSAGES
    auto *panel = static_cast<screens::ThreadPanel *>(h.sh->threadPanel());
    CHECK(panel->backButton()->visible());
    CHECK(!panel->closeButton()->visible()); // the back arrow stands in for it
#endif
    w.setSize({1600, 900});
    pump();
    CHECK(messages->visible());
    CHECK(splitter->visible());
    CHECK(int(std::lround(area->width())) == h.settings.threadWidth);
#ifdef MSGA_HAVE_MESSAGES
    CHECK(!panel->backButton()->visible());
    CHECK(panel->closeButton()->visible());
#endif
    // Narrowed under a modal popup, the focus stays in the popup.
    h.sh->showQuickSwitcher();
    pump();
    ui::Popup *qs = h.win->topPopup();
    REQUIRE(qs);
    ui::View *held = h.win->focusView();
    REQUIRE(held && qs->isAncestorOf(held));
    w.setSize({640, 600});
    pump();
    CHECK(!messages->visible());
    CHECK(h.win->focusView() == held);
    h.win->closePopup(qs);
    pump();
    w.setSize({1600, 900});
    pump();
    REQUIRE(messages->visible());
    // Narrow again, the messages are only back with the thread closed.
    w.setSize({640, 600});
    pump();
    REQUIRE(!messages->visible());
    h.sh->openSearch();
    pump();
    CHECK(messages->visible());
    CHECK_FALSE(h.sh->threadOpen());
}

TEST("thread panel: Esc closes it once the focused view has no use for the key") {
    Harness       h;
    plat::Window &w      = h.win->native();
    const ConvRef design = h.conv("C0DESIGN");
    const Ts      root   = h.backend.findTs(design, "Proposal B");
    REQUIRE(root != 0);
    auto esc = [&] {
        plat::Event e;
        e.type   = plat::EventType::KeyDown;
        e.window = &w;
        e.key    = plat::Key::Escape;
        h.win->handle(e);
        pump();
    };
    h.sh->openThread(design, root);
    pump();
    REQUIRE(h.sh->threadOpen());
    // From the channel's composer (a draft there), Esc leaves the thread be.
    h.sh->composer().edit().focus();
    esc();
    CHECK(h.sh->threadOpen());
    h.sh->threadComposer()->edit().focus();
    esc();
    CHECK_FALSE(h.sh->threadOpen());
    // A modal popup goes first; the thread stays for the next Esc.
    h.sh->openThread(design, root);
    pump();
    h.sh->showQuickSwitcher();
    pump();
    ui::Popup *p = h.win->topPopup();
    REQUIRE(p);
    REQUIRE(p->modal());
    esc();
    CHECK(h.win->topPopup() != p);
    CHECK(h.sh->threadOpen());
    h.sh->threadComposer()->edit().focus();
    esc();
    CHECK_FALSE(h.sh->threadOpen());
}

TEST("details panel: shows and edits the texts beside the messages, following the chat") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN"), eng = h.conv("C0ENG"), dm = h.conv("D0MIRA");
    const auto about  = [&](ConvRef c) -> const Conversation  &{ return h.store.conversation(c); };
    const auto settle = [&](const prim::Fn<bool()> &done) {
        for (int i = 0; i < 400 && !done(); ++i)
            app().pump(5);
        return done();
    };
    h.sh->openDetails(eng); // opens the channel too
    pump();
    REQUIRE(h.sh->detailsOpen());
    CHECK(h.sh->current() == eng);
    shell::ChannelDetails &d = *h.sh->details();
    CHECK(d.conv() == eng);
    CHECK(d.width() > 100 && h.sh->composer().visible()); // beside the chat
    // One panel at a time.
    const Ts root = h.backend.findTs(design, "Proposal B");
    h.sh->openThread(design, root);
    pump();
    CHECK(h.sh->threadOpen());
    CHECK_FALSE(h.sh->detailsOpen());
    h.sh->openDetails(design);
    pump();
    CHECK_FALSE(h.sh->threadOpen());
    REQUIRE(h.sh->detailsOpen());

    // Only what was changed goes out; saved, the panel shows it.
    d.edit();
    CHECK_STR(d.topicField().text(), about(design).topic);
    CHECK(d.purposeField().text().empty());
    const std::string topic = about(design).topic;
    d.purposeField().setText("  Where designs are discussed ");
    h.store.updateConversation(design, [](Conversation &c) { c.topic = "Changed by Mira"; });
    d.save();
    REQUIRE(settle([&] { return !d.editing(); }));
    CHECK_STR(about(design).purpose, "Where designs are discussed");
    CHECK_STR(about(design).topic, "Changed by Mira");

    // Refused: said there, what was typed kept.
    h.backend.aboutError = "You can't";
    d.edit();
    d.topicField().setText("Mine");
    d.save();
    REQUIRE(settle([&] { return !d.errorText().empty(); }));
    CHECK(d.editing());
    CHECK_STR(d.errorText(), "Couldn't save the details: You can't");
    CHECK_STR(d.topicField().text(), "Mine");
    CHECK_STR(about(design).topic, "Changed by Mira");
    h.backend.aboutError.clear();

    // It follows the chat; the edit waits where it was left, closed or not.
    h.sh->open(eng);
    pump();
    CHECK(h.sh->detailsOpen() && d.conv() == eng);
    CHECK_FALSE(d.editing());
    h.sh->closeDetails();
    h.sh->openDetails(design);
    pump();
    REQUIRE(d.editing());
    CHECK_STR(d.topicField().text(), "Mine");
    d.cancel();
    CHECK_FALSE(d.editing());
    h.sh->open(eng);
    h.sh->open(design);
    CHECK_FALSE(d.editing()); // given up: gone
    // A DM has none here.
    h.sh->open(dm);
    pump();
    CHECK_FALSE(h.sh->detailsOpen());
    h.sh->openDetails(dm);
    CHECK_FALSE(h.sh->detailsOpen());

    // Escape, from inside.
    h.sh->openDetails(eng);
    pump();
    d.tabStop()->focus();
    plat::Event e;
    e.type   = plat::EventType::KeyDown;
    e.window = &h.win->native();
    e.key    = plat::Key::Escape;
    h.win->handle(e);
    pump();
    CHECK_FALSE(h.sh->detailsOpen());
}

TEST("details panel: a save refused after moving on says so, and the edit is still there") {
    Harness                h;
    const ConvRef          design = h.conv("C0DESIGN"), eng = h.conv("C0ENG");
    shell::ChannelDetails &d = *h.sh->details();
    std::string            said;
    d.onError            = [&](const std::string &m) { said = m; };
    h.backend.aboutError = "You can't";
    h.sh->openDetails(design);
    d.edit();
    d.topicField().setText("Mine");
    d.save();
    h.sh->open(eng);
    for (int i = 0; i < 400 && said.empty(); ++i)
        app().pump(5);
    CHECK_STR(said, "Couldn't save the details: You can't");
    CHECK(d.errorText().empty());
    h.sh->open(design);
    REQUIRE(d.editing());
    CHECK_STR(d.topicField().text(), "Mine");
}

TEST("details panel: a channel is renamed, as the service spells names") {
    Harness                h;
    const ConvRef          design = h.conv("C0DESIGN");
    shell::ChannelDetails &d      = *h.sh->details();
    const auto             name   = [&] { return h.store.conversation(design).name; };
    const auto             saved  = [&] {
        d.save();
        for (int i = 0; i < 400 && d.editing() && d.errorText().empty(); ++i)
            app().pump(5);
        return !d.editing();
    };
    h.sh->openDetails(design);
    d.edit();
    CHECK_STR(d.nameField().text(), "design");
    CHECK(d.tabStop() == &d.nameField().edit());
    // Never without one: said at once, nothing sent.
    d.nameField().setText("  ");
    CHECK_FALSE(saved());
    CHECK_STR(d.errorText(), "A channel needs a name.");
    CHECK_STR(name(), "design");
    d.nameField().setText("Product Design");
    REQUIRE(saved());
    CHECK_STR(name(), "product-design");
    pump();
    // Everything that names it follows.
    CHECK_STR(h.sh->header().title()->text(), "#product-design");
    CHECK_STR(h.sh->composer().edit().accessibleName(), "Message #product-design");

    // The name went through and the topic was refused: trying again sends the
    // topic alone, not the name over what someone made it since.
    h.backend.aboutError = "You can't";
    d.edit();
    d.nameField().setText("atlas");
    d.topicField().setText("New topic");
    d.save();
    h.store.updateConversation(design, [](Conversation &c) { c.name = "atlas"; });
    CHECK_FALSE(saved());
    h.backend.aboutError.clear();
    h.store.updateConversation(design, [](Conversation &c) { c.name = "by-mira"; });
    REQUIRE(saved());
    CHECK_STR(name(), "by-mira");
    CHECK_STR(h.store.conversation(design).topic, "New topic");
}

TEST("topic line: under the title where there is a topic, unless Settings hides it") {
    Harness           h;
    const ConvRef     design = h.conv("C0DESIGN");
    shell::TopicLine &line   = *h.sh->topicLine();
    pump();
    CHECK(line.visible());
    CHECK_STR(line.shownText(), h.store.conversation(design).topic);
    // On one line, whatever it holds; gone with the topic.
    h.store.updateConversation(design, [](Conversation &c) { c.topic = "one\ntwo"; });
    pump();
    CHECK_STR(line.shownText(), "one two");
    h.store.updateConversation(design, [](Conversation &c) { c.topic.clear(); });
    pump();
    CHECK_FALSE(line.visible());
    h.store.updateConversation(design, [](Conversation &c) { c.topic = "see https://x.io now"; });
    pump();
    REQUIRE(line.visible());
    // A click opens the details, and closes them; one on a link opens the link.
    std::string opened;
    h.ctx.openUrl    = [&](const std::string &u) { opened = u; };
    const auto click = [&](float x) {
        const ui::RectF r = line.windowRect();
        for (const auto type : {plat::EventType::PointerDown, plat::EventType::PointerUp}) {
            plat::Event e;
            e.type   = type;
            e.window = &h.win->native();
            e.button = plat::Button::Left;
            e.clicks = 1;
            e.pos    = {double(r.x + x), double(r.y + r.h / 2 - 3)};
            h.win->handle(e);
        }
        pump();
    };
    click(20);
    CHECK(h.sh->detailsOpen());
    CHECK(opened.empty());
    click(20);
    CHECK_FALSE(h.sh->detailsOpen());
    click(60);
    CHECK_STR(opened, "https://x.io");
    CHECK_FALSE(h.sh->detailsOpen());
    // Someone it mentions whose name comes later, there and in the panel.
    h.store.internUser("ULATE");
    h.store.updateConversation(design, [](Conversation &c) {
        c.topic   = "ask <@ULATE>";
        c.purpose = "run by <@ULATE>";
    });
    h.sh->openDetails(design);
    pump();
    const auto showing = [&](std::string_view what) {
        std::vector<const ui::View *> stack{h.sh->details()};
        while (!stack.empty()) {
            const ui::View *v = stack.back();
            stack.pop_back();
            if (v->accessibleName().find(what) != std::string::npos)
                return true;
            for (size_t i = 0; i < v->childCount(); ++i)
                stack.push_back(v->child(i));
        }
        return false;
    };
    CHECK(line.shownText().find("Late Larry") == std::string::npos);
    User late;
    late.id = "ULATE", late.name = "larry", late.displayName = "Late Larry";
    h.store.addUser(std::move(late));
    h.store.usersChanged();
    pump();
    CHECK(line.shownText().find("Late Larry") != std::string::npos);
    CHECK(showing("run by @Late Larry"));
    h.sh->closeDetails();
    h.store.updateConversation(design, [](Conversation &c) { c.topic = "  "; });
    pump();
    CHECK_FALSE(line.visible()); // nothing to see
    h.store.updateConversation(design, [](Conversation &c) { c.topic = "back"; });
    pump();
    h.settings.showTopic = false;
    h.sh->applySettings();
    CHECK_FALSE(line.visible());
    h.settings.showTopic = true;
    h.sh->applySettings();
    CHECK(line.visible());
    // Nor over a page, or a DM without one.
    h.sh->open(h.conv("D0MIRA"));
    pump();
    CHECK_FALSE(line.visible());
}

TEST("sidebar footer: the avatar menu hides the workspace rail and remembers it") {
    Harness h;
    CHECK(h.sh->rail()->visible());
    shell::SidebarFooter &f = h.sh->sidebar().footer();
    CHECK(f.railShown());
    f.toggleRail();
    pump();
    CHECK_FALSE(h.sh->rail()->visible());
    CHECK_FALSE(h.settings.showRail);
    CHECK_FALSE(f.railShown());
    // Signed out the sidebar, and with it the avatar menu, is gone: the rail
    // comes back meanwhile, the setting stays.
    h.sh->setSignedIn(false);
    pump();
    CHECK(h.sh->rail()->visible());
    CHECK_FALSE(h.settings.showRail);
    h.sh->setSignedIn(true);
    pump();
    CHECK_FALSE(h.sh->rail()->visible());
    f.toggleRail();
    pump();
    CHECK(h.sh->rail()->visible());
    CHECK(h.settings.showRail);
}

#ifdef __APPLE__
TEST("window: full screen drops the title bar strip and puts the header over the right pane") {
    Harness       h;
    plat::Window &w = h.win->native();
    pump();
    const float stripH = h.sh->header().windowRect().h;
    CHECK(h.sh->sidebar().windowRect().y >= stripH - 1); // under the strip
    w.setFullscreen(true);
    pump();
    CHECK(h.sh->sidebar().windowRect().y == 0); // up to the top
    const ui::RectF hr = h.sh->header().windowRect();
    CHECK(hr.y == 0);
    CHECK(hr.x >= h.sh->sidebar().windowRect().x + h.sh->sidebar().windowRect().w);
    CHECK(h.sh->hitTest({10, 10}) == plat::HitArea::Client); // the sidebar, not a caption
    w.setFullscreen(false);
    pump();
    CHECK(h.sh->sidebar().windowRect().y >= stripH - 1);
    CHECK(h.sh->header().windowRect().x == 0); // back in the strip, window-wide
}
#endif

TEST("title strip: every desktop keeps it and its buttons; a single surface (PEOS) has none") {
    Harness h;
    pump();
    const bool windows = app().platform().hasWindows();
    CHECK(h.sh->titleStripShown() == windows);
    // The rail and the sidebar start under the strip, or at the top without it.
    if (windows)
        CHECK(h.sh->sidebar().windowRect().y > 0);
    else
        CHECK(h.sh->sidebar().windowRect().y == 0);
#ifndef __APPLE__ // macOS draws its own traffic lights
    // The strip's Minimize and Close, shown only where it is.
    prim::Fn<bool(const ui::View &, const char *)> shown = [&](const ui::View &v, const char *tip) {
        if (!v.visible())
            return false;
        if (v.tooltip() == tip)
            return true;
        for (size_t i = 0; i < v.childCount(); ++i)
            if (shown(*v.child(i), tip))
                return true;
        return false;
    };
    CHECK(shown(h.win->root(), "Minimize") == windows);
    CHECK(shown(h.win->root(), "Close") == windows);
#endif
}

TEST("window: fit to screen — shrink to the work area, pull back, refit (issue #45)") {
    if (!app().platform().hasWindows())
        return; // it resizes the window: a single surface keeps the size the OS gives
    Harness       h;
    plat::Window &w = h.win->native();
    // Headless: monitor 1 is 1920×1080 with a 1040-high work area at 0,0;
    // monitor 2 is 1280×720 at 1920,0.
    w.setSize({3000, 2000});
    w.setPosition({100, 100});
    pump();
    plat::Event e;
    e.type = plat::EventType::MonitorsChanged;
    h.sh->handleAppEvent(e);
    pump();
    CHECK(w.size().w == 1920);
    CHECK(w.size().h == 1040);
    REQUIRE(w.position().has_value());
    CHECK(w.position()->x == 0);
    CHECK(w.position()->y == 0);
    // One that fits stays exactly where it is.
    w.setSize({900, 600});
    w.setPosition({200, 150});
    h.sh->fitToScreen();
    pump();
    CHECK((w.size().w == 900 && w.size().h == 600));
    CHECK((w.position()->x == 200 && w.position()->y == 150));
    // Dragged onto the smaller monitor, hanging off its bottom: pulled back.
    w.setSize({1200, 700});
    w.setPosition({2000, 100});
    pump();
    CHECK((w.size().w == 1200 && w.size().h == 700));
    CHECK(w.position()->x == 2000);
    CHECK(w.position()->y == 20);
    // Maximised: the window system's business.
    w.setMaximized(true);
    w.setPosition({5000, 5000});
    h.sh->fitToScreen();
    CHECK(w.position()->x == 5000);
    w.setMaximized(false);
}

TEST("tray: on macOS the plane is a template the menu bar tints") {
    Harness h;
    pump();
    REQUIRE(h.sh->tray() != nullptr);
    plat::TestHooks::TrayProbe p;
    REQUIRE(app().platform().testHooks()->trayProbe(*h.sh->tray(), &p));
    CHECK(!p.iconSizes.empty());
#ifdef __APPLE__
    CHECK(p.isTemplate);
#else
    CHECK_FALSE(p.isTemplate); // the coloured plane and dot elsewhere
#endif
}

TEST("workspaces: the quick switcher has a tab per workspace; ←/→ and typing move it") {
    TwoWorkspaces w;
    w.sh->showQuickSwitcher();
    pump();
    shell::QuickSwitcher *qs = w.sh->quickSwitcher();
    REQUIRE(qs);
    CHECK(qs->tab() == 0); // the open one's
    CHECK(showsText(
        w.win->topPopup(),
        "\xE2\x86\x91\xE2\x86\x93 to move \xC2\xB7 \xE2\x86\x90\xE2\x86\x92 to switch workspace "
        "\xC2\xB7 " +
            shell::shortcuts::nativeKeys(shell::shortcuts::Id::SendMessage) + " to open"
    ));
    press(*w.win, plat::Key::Right);
    CHECK(qs->tab() == 1);
    press(*w.win, plat::Key::Left);
    CHECK(qs->tab() == 0);
    press(*w.win, plat::Key::Tab); // Tab too, not the next focus
    CHECK(qs->tab() == 1);
    press(*w.win, plat::Key::Tab); // wrapping
    CHECK(qs->tab() == 0);
    // Only the second workspace has it: the tab follows the query.
    qs->field().insertText("second-des");
    CHECK(qs->tab() == 1);
    REQUIRE(qs->results().size() == 1);
    // Back on the first by hand: nothing here, the others have some.
    press(*w.win, plat::Key::Left);
    CHECK(qs->tab() == 0);
    CHECK(qs->results().empty());
    CHECK_STR(qs->emptyText(), "No matches in Lumen Studio. Other workspaces have some.");
    qs->field().insertText("zzz");
    CHECK_STR(qs->emptyText(), "No conversations match.");
    // A pick in another workspace's tab switches there and opens it.
    qs->field().setText("second-des"); // runs dry here: the tab moves on
    CHECK(qs->tab() == 1);
    REQUIRE(qs->results().size() == 1);
    qs->choose(0);
    pump();
    REQUIRE(w.switched.size() == 1);
    CHECK_STR(w.switched[0], kKeyB);
    CHECK(w.sh->current() == w.b.findConversation("C0DESIGN"));
}

TEST("workspaces: Workspace admin for a background workspace you administer") {
    TwoWorkspaces w;
    w.b.user(w.b.me).admin = true;
    w.b.workspaceUrl       = "https://second.slack.com/";
    std::string opened;
    w.ctx.openUrl             = [&](const std::string &u) { opened = u; };
    shell::Menus           &m = w.sh->menus();
    shell::Menus::Workspace bg{kKeyB, "Second Co", false, false, &w.b};
    REQUIRE(labels(m.workspaceItems(bg)).rfind("Workspace admin|", 0) == 0);
    m.showWorkspace(bg, {100, 100});
    pump();
    m.run(shell::Menus::kWorkspaceAdmin, 0);
    CHECK_STR(opened, "https://second.slack.com/admin/settings");
    // Not running (no Store): no item.
    CHECK(
        labels(m.workspaceItems({kKeyB, "Second Co", false, false})).rfind("Change icon", 0) == 0
    );
    w.win->closeAllPopups();
}

TEST("forward: portable text for another workspace — mentions become words") {
    TwoWorkspaces w;
    CHECK_STR(
        shell::portableMrkdwn(
            w.a,
            "<@U0MIRA> see <#C0DESIGN|design> and <!here>, <!subteam^S1|@devs>: "
            "*bold* <https://x.test|link> :tada: <!date^1^{date}|Sep 1>"
        ),
        "@" + std::string(w.a.user(w.a.findUser("U0MIRA")).label()) +
            " see #design and @here, @devs: *bold* <https://x.test|link> :tada: Sep 1"
    );
    CHECK_STR(shell::portableMrkdwn(w.a, "<@U0NOBODY|ghost> &lt;b&gt;"), "@ghost &lt;b&gt;");
}

TEST("forward: an attachment-only Slack alert shares the original message link") {
    TwoWorkspaces w;
    const ConvRef source = w.a.findConversation("C0DESIGN");
    const ConvRef dest   = w.a.findConversation("C0GENERAL");
    w.a.workspaceUrl     = "https://lumen.slack.com/";
    Message alert;
    alert.ts                                       = w.a.conversation(source).latest + 1000;
    alert.extras().attachments.emplace_back().text = "*Service alert*";
    const Ts ts                                    = alert.ts;
    w.a.addMessage(source, std::move(alert));
    w.ctx.forwardMessage(source, ts, {});
    pump();
    auto *dlg = w.win->topPopup();
    REQUIRE(dlg != nullptr);
    typeInto(*w.win, "#gen");
    press(*w.win, plat::Key::Enter);
    auto *button = static_cast<ui::Clickable *>(findNamed(dlg, "Forward"));
    REQUIRE(button != nullptr && button->enabled());
    const size_t before = w.a.conversation(dest).messages.size();
    button->onClick();
    pump();
    REQUIRE(w.a.conversation(dest).messages.size() == before + 1);
    CHECK_STR(w.a.conversation(dest).messages.back().text, w.a.permalink(source, ts));
}

TEST("forward: an attachment-only Slack alert with a file shares its link under the header") {
    TwoWorkspaces w;
    w.fa.fileUpload      = false; // the file as a link: nothing to download
    const ConvRef source = w.a.findConversation("C0DESIGN");
    const ConvRef dest   = w.a.findConversation("C0GENERAL");
    w.a.workspaceUrl     = "https://lumen.slack.com/";
    Message alert;
    alert.ts                                       = w.a.conversation(source).latest + 1000;
    alert.user                                     = w.a.me;
    alert.extras().attachments.emplace_back().text = "*Service alert*";
    File f;
    f.id       = "F0GRAPH";
    f.name     = "graph.png";
    f.original = "https://files.example/F0GRAPH/graph.png";
    alert.extras().files.push_back(std::move(f));
    const Ts ts = alert.ts;
    w.a.addMessage(source, std::move(alert));
    w.ctx.forwardMessage(source, ts, {});
    pump();
    auto *dlg = w.win->topPopup();
    REQUIRE(dlg != nullptr);
    typeInto(*w.win, "#gen");
    press(*w.win, plat::Key::Enter);
    auto *button = static_cast<ui::Clickable *>(findNamed(dlg, "Forward"));
    REQUIRE(button != nullptr && button->enabled());
    const size_t before = w.a.conversation(dest).messages.size();
    button->onClick();
    for (int i = 0; i < 200 && w.a.conversation(dest).messages.size() == before; ++i)
        app().pump(5);
    REQUIRE(w.a.conversation(dest).messages.size() == before + 1);
    CHECK_STR(
        w.a.conversation(dest).messages.back().text,
        str::concat(
            {"> *",
             w.a.user(w.a.me).label(),
             "* wrote in #design:\n",
             w.a.permalink(source, ts),
             "\nhttps://files.example/F0GRAPH/graph.png"}
        )
    );
}

TEST("forward: with two workspaces a picker sends it into the other one") {
    TwoWorkspaces w;
    const ConvRef design = w.a.findConversation("C0DESIGN");
    Message       m;
    m.ts   = w.a.conversation(design).latest + 1000;
    m.user = w.a.me;
    m.text = "ask <@U0MIRA>";
    w.a.addMessage(design, std::move(m));
    const Ts ts = w.a.conversation(design).messages.back().ts;
    w.ctx.forwardMessage(design, ts, {});
    pump();
    auto *dlg = static_cast<ui::Dialog *>(w.win->topPopup());
    REQUIRE(dlg != nullptr);
    // A dropdown of workspaces, on the message's own.
    prim::Fn<ui::View *(ui::View *, std::string_view)> named =
        [&](ui::View *v, std::string_view name) -> ui::View * {
        if (v->accessibleName() == name)
            return v;
        for (size_t i = 0; i < v->childCount(); ++i)
            if (ui::View *f = named(v->child(i), name))
                return f;
        return nullptr;
    };
    auto *ws = static_cast<ui::Dropdown *>(named(dlg, "Lumen Studio")); // its selected option
    REQUIRE(ws != nullptr);
    CHECK(ws->options() == std::vector<std::string>({"Lumen Studio", "Second Co"}));
    CHECK(ws->selected() == 0);
    ws->setSelected(1);
    ws->onChange(1);
    pump();
    typeInto(*w.win, "#second-des"); // the other workspace's channels now
    press(*w.win, plat::Key::Enter);
    const ConvRef target = w.b.findConversation("C0DESIGN");
    const size_t  before = w.b.conversation(target).messages.size();
    const size_t  inA    = w.a.conversation(design).messages.size();
    REQUIRE(w.win->topPopup() == dlg);
    auto *fwd = static_cast<ui::Clickable *>(named(dlg, "Forward"));
    REQUIRE(fwd != nullptr);
    REQUIRE(fwd->enabled());
    fwd->onClick();
    pump();
    REQUIRE(w.b.conversation(target).messages.size() == before + 1);
    // The mention became the words it reads as here, inside the quote too.
    CHECK_STR(
        w.b.conversation(target).messages.back().text,
        asForwardLines(
            w.a,
            design,
            *w.a.findMessage(design, ts),
            "ask @" + std::string(w.a.user(w.a.findUser("U0MIRA")).label())
        )
    );
    CHECK(w.a.conversation(design).messages.size() == inA); // nothing in the source
}

#ifdef MSGA_HAVE_MESSAGES
TEST("search: opening it in a chat scopes to that chat until unticked") {
    TwoWorkspaces w;
    const ConvRef design = w.a.findConversation("C0DESIGN");
    const ConvRef mira   = w.a.findConversation("D0MIRA");
    REQUIRE(!w.a.conversation(design).messages.empty());
    REQUIRE(!w.a.conversation(mira).messages.empty());
    w.fa.searchHits = {
        {mira, w.a.conversation(mira).messages.back().ts, 0, "A hit in the DM"},
        {design, w.a.conversation(design).messages.back().ts, 0, "A hit in the channel"},
    };
    w.sh->open(mira);
    w.sh->openSearch();
    auto &search = *w.sh->messageSearch();
    REQUIRE(search.shown());
    CHECK(search.onlyHere());
    CHECK(search.scopeConv() == mira);

    search.runSearch("hit");
    REQUIRE(until([&] { return search.results().size() == 1; }));
    CHECK(search.results()[0].conv == mira);

    // Untick: the same query goes workspace-wide again.
    search.field().setText("hit");
    search.setOnlyHere(false);
    REQUIRE(until([&] { return search.results().size() == 2; }));
    bool channelHit = false;
    for (const auto &hit : search.results())
        channelHit = channelHit || hit.conv == design;
    CHECK(channelHit);
}

TEST("search: reopened in another chat, it searches that chat again") {
    TwoWorkspaces w;
    const ConvRef design = w.a.findConversation("C0DESIGN");
    const ConvRef mira   = w.a.findConversation("D0MIRA");
    REQUIRE(!w.a.conversation(design).messages.empty());
    REQUIRE(!w.a.conversation(mira).messages.empty());
    w.fa.searchHits = {
        {mira, w.a.conversation(mira).messages.back().ts, 0, "A hit in the DM"},
        {design, w.a.conversation(design).messages.back().ts, 0, "A hit in the channel"},
    };
    w.sh->open(mira);
    w.sh->openSearch();
    auto &search = *w.sh->messageSearch();
    search.field().setText("hit");
    search.runSearch("hit");
    REQUIRE(until([&] { return search.results().size() == 1; }));
    REQUIRE(search.results()[0].conv == mira);

    // Opening the channel hides the search; reopening keeps the text but
    // not the DM's results.
    w.sh->open(design);
    w.sh->openSearch();
    REQUIRE(search.shown());
    CHECK(search.scopeConv() == design);
    CHECK(search.results().empty());
    REQUIRE(until([&] { return search.results().size() == 1; }));
    CHECK(search.results()[0].conv == design);

    // Unticked, closed and reopened in the same chat: as it was left.
    search.setOnlyHere(false);
    REQUIRE(until([&] { return search.results().size() == 2; }));
    w.sh->openSearch(); // a second press closes it
    REQUIRE(!search.visible());
    w.sh->openSearch();
    REQUIRE(search.shown());
    CHECK_FALSE(search.onlyHere());
    CHECK(search.results().size() == 2);
}
#endif

#ifdef MSGA_HAVE_MESSAGES
TEST("search jumps: a reply result opens its thread and shows the exact reply") {
    TwoWorkspaces        w;
    const ConvRef        conv   = w.a.findConversation("C0DESIGN");
    const Ts             root   = w.a.conversation(conv).messages.front().ts;
    const Ts             target = root + 70000000;
    std::vector<Message> replies;
    for (int i = 1; i <= 100; ++i) {
        Message reply;
        reply.ts       = root + i * 1000000;
        reply.threadTs = root;
        reply.user     = w.a.me;
        reply.text     = reply.ts == target ? "Needle in this thread" : "Another reply";
        replies.push_back(std::move(reply));
    }
    w.a.addPage(conv, std::move(replies));
    w.sh->openSearch();
    auto &search = *w.sh->messageSearch();
    search.runSearch("Needle in this thread");
    REQUIRE(until([&] { return search.results().size() == 1; }));
    CHECK(search.results().front().thread == root);
    search.activate(0);
    REQUIRE(w.sh->threadOpen());
    auto &list = static_cast<screens::ThreadPanel *>(w.sh->threadPanel())->list();
    CHECK(list.threadRoot() == root);
    REQUIRE(until([&] { return showsJump(list, target); }));
}

TEST("search jumps: a result in the current channel switches back from Canvas to Messages") {
    TwoWorkspaces w;
    const ConvRef conv   = w.a.findConversation("C0DESIGN");
    const Ts      target = w.a.conversation(conv).messages.front().ts;
    for (int i = 0; i < 60; ++i)
        w.post(w.a, "C0DESIGN", "A more recent message");
    auto &list = *static_cast<screens::MessageList *>(w.sh->messagesView());
    list.list().scrollToBottom();
    w.sh->showCanvas(true);
    REQUIRE(!list.visible());
    w.fa.searchHits = {{conv, target, 0, "A hit in the current channel"}};
    w.sh->openSearch();
    auto &search = *w.sh->messageSearch();
    search.runSearch("query");
    search.activate(0);
    REQUIRE(until([&] { return showsJump(list, target); }));
}

TEST("search jumps: an old result opens by timestamp without adding gaps to the channel") {
    TwoWorkspaces w;
    const ConvRef conv   = w.a.findConversation("C0DESIGN");
    const Ts      target = w.a.conversation(conv).messages.front().ts - 1000000000;
    w.a.updateConversation(conv, [](Conversation &c) { c.hasMoreBefore = true; });
    w.fa.searchHits = {{conv, target, 0, "An old result"}};
    model::Backend::MessageDone lookup;
    w.fa.onLookupMessage = [&](ConvRef got, Ts ts, model::Backend::MessageDone done) {
        CHECK(got == conv);
        CHECK(ts == target);
        lookup = std::move(done);
    };
    const auto select = [&] {
        w.sh->openSearch();
        auto &search = *w.sh->messageSearch();
        search.runSearch("query");
        search.activate(0);
    };
    const auto answer = [&] {
        Message old;
        old.ts   = target;
        old.user = w.a.me;
        old.text = "An old result";
        std::exchange(lookup, {})(true, std::move(old));
    };

    select();
    REQUIRE(until([&] { return bool(lookup); }));
    w.sh->showCanvas(true); // the old result must not take over a later navigation
    answer();
    CHECK_FALSE(w.sh->threadOpen());
    CHECK(w.a.findMessage(conv, target) == nullptr);

    select();
    REQUIRE(until([&] { return bool(lookup); }));
    answer();
    REQUIRE(w.sh->threadOpen());
    auto &list = static_cast<screens::ThreadPanel *>(w.sh->threadPanel())->list();
    REQUIRE(until([&] { return showsJump(list, target); }));
    CHECK(w.a.indexOf(conv, target) == SIZE_MAX); // history can still page from its real beginning
}

TEST("search jumps: a result a few pages back scrolls the chat itself to it") {
    TwoWorkspaces w;
    const ConvRef conv = w.a.findConversation("D0MIRA");
    REQUIRE(conv != kNoConv);
    REQUIRE(!w.a.conversation(conv).messages.empty());
    w.sh->open(conv);
    pump();
    const Ts                          front  = w.a.conversation(conv).messages.front().ts;
    const Ts                          target = front - 90000000;
    // Three older pages of 30 behind the loaded one; the hit is the
    // oldest message of the third page.
    std::vector<std::vector<Message>> older;
    for (int page = 0; page < 3; ++page) {
        std::vector<Message> p;
        for (int i = 0; i < 30; ++i) {
            Message m;
            m.ts   = front - (page * 30 + 30 - i) * 1000000;
            m.user = w.a.me;
            m.text = m.ts == target ? "An old result" : "older";
            p.push_back(std::move(m));
        }
        older.push_back(std::move(p));
    }
    w.a.updateConversation(conv, [](Conversation &c) { c.hasMoreBefore = true; });
    w.fa.searchHits    = {{conv, target, 0, "An old result"}};
    int asked          = 0;
    w.fa.onLoadHistory = [&](ConvRef c, Ts, model::Backend::Done done) {
        ++asked;
        app().platform().post([&, c, done = std::move(done)]() mutable {
            if (!older.empty()) {
                w.a.addPage(c, std::move(older.front()));
                older.erase(older.begin());
            }
            const bool more = !older.empty();
            w.a.updateConversation(c, [more](Conversation &x) { x.hasMoreBefore = more; });
            if (done)
                done(true, {});
        });
    };
    w.sh->openSearch();
    auto &search = *w.sh->messageSearch();
    search.runSearch("query");
    search.activate(0);
    auto &list = *static_cast<screens::MessageList *>(w.sh->messagesView());
    REQUIRE(until([&] { return showsJump(list, target); }));
    CHECK_FALSE(w.sh->threadOpen()); // the chat itself scrolled, not the thread viewer
    CHECK(w.a.indexOf(conv, target) != SIZE_MAX);
    CHECK(asked >= 2);
}

TEST("search jumps: past five pages it asks before looking back further") {
    TwoWorkspaces w;
    const ConvRef conv = w.a.findConversation("D0MIRA");
    REQUIRE(conv != kNoConv);
    REQUIRE(!w.a.conversation(conv).messages.empty());
    w.sh->open(conv);
    pump();
    const Ts                          front  = w.a.conversation(conv).messages.front().ts;
    const Ts                          target = front - 210000000;
    // Seven older pages of 30; the hit is in the seventh, past the
    // five-page look-back.
    std::vector<std::vector<Message>> older;
    for (int page = 0; page < 7; ++page) {
        std::vector<Message> p;
        for (int i = 0; i < 30; ++i) {
            Message m;
            m.ts   = front - (page * 30 + 30 - i) * 1000000;
            m.user = w.a.me;
            m.text = m.ts == target ? "An old result" : "older";
            p.push_back(std::move(m));
        }
        older.push_back(std::move(p));
    }
    w.a.updateConversation(conv, [](Conversation &c) { c.hasMoreBefore = true; });
    w.fa.searchHits    = {{conv, target, 0, "An old result"}};
    int asked          = 0;
    w.fa.onLoadHistory = [&](ConvRef c, Ts, model::Backend::Done done) {
        ++asked;
        app().platform().post([&, c, done = std::move(done)]() mutable {
            if (!older.empty()) {
                w.a.addPage(c, std::move(older.front()));
                older.erase(older.begin());
            }
            const bool more = !older.empty();
            w.a.updateConversation(c, [more](Conversation &x) { x.hasMoreBefore = more; });
            if (done)
                done(true, {});
        });
    };
    w.sh->openSearch();
    auto &search = *w.sh->messageSearch();
    search.runSearch("query");
    search.activate(0);
    REQUIRE(until([&] { return w.win->topPopup() != nullptr; }));
    auto *dlg = static_cast<ui::Dialog *>(w.win->topPopup());
    REQUIRE(dlg != nullptr);
    dlg->accept();
    auto &list = *static_cast<screens::MessageList *>(w.sh->messagesView());
    REQUIRE(until([&] { return showsJump(list, target); }));
    CHECK_FALSE(w.sh->threadOpen());
    CHECK(w.a.indexOf(conv, target) != SIZE_MAX);
    CHECK(asked >= 5);
}

TEST("activity and saved pages: a right click opens the message's menu, loading an old one") {
    TwoWorkspaces w;
    const ConvRef conv = w.a.findConversation("C0DESIGN");
    const Ts      old  = w.a.conversation(conv).messages.front().ts - 1000000000;
    const auto    make = [&](Ts ts, Ts thread) {
        Message m;
        m.ts       = ts;
        m.threadTs = thread;
        m.user     = w.a.me;
        m.text     = "An old message";
        return m;
    };
    w.fa.onLookupMessage = [&](ConvRef, Ts ts, model::Backend::MessageDone done) {
        done(true, make(ts, 0));
    };
    w.fa.onLoadThread = [&](ConvRef c, Ts root) {
        w.a.setThreadRoot(c, make(root, 0));
        w.a.addMessage(c, make(root + 1, root));
    };
    const auto menu = [&](ui::View *v) {
        const ui::RectF r = v->windowRect();
        auto           *h = app().platform().testHooks();
        h->injectPointerMove(w.win->native(), {r.x + r.w / 2, r.y + r.h / 2});
        h->injectButton(w.win->native(), plat::Button::Right, true);
        h->injectButton(w.win->native(), plat::Button::Right, false);
        until([&] { return w.win->topPopup() != nullptr; });
        return static_cast<ui::Menu *>(w.win->topPopup());
    };
    const auto pick = [&](ui::Menu *m, std::string_view label) {
        REQUIRE(m != nullptr);
        const auto &items = m->items();
        const auto  it    = std::find_if(items.begin(), items.end(), [&](const ui::MenuItem &i) {
            return i.label == label;
        });
        REQUIRE(it != items.end());
        m->setCurrent(int(it - items.begin()));
        ui::Event enter{ui::EventType::KeyDown};
        enter.key = plat::Key::Enter;
        m->onEvent(enter);
        pump();
    };

    w.a.setSavedItem(conv, old, true, 0, 5);
    w.sh->showPage(shell::Shell::Page::Saved);
    pump();
    shell::SavedPage &saved = *w.sh->savedPage();
    REQUIRE(saved.cardCount() == 1);
    ui::Menu *m = menu(saved.card(0));
    REQUIRE(m != nullptr);
    for (const ui::MenuItem &i : m->items())
        CHECK(i.label != "Edit message" && i.label != "Summarize down");
    pick(m, "Pin to channel");
    REQUIRE(w.a.findMessage(conv, old) != nullptr);
    CHECK(w.a.findMessage(conv, old)->pinned);
    CHECK(w.a.indexOf(conv, old) == SIZE_MAX); // no gap in the channel
    pick(menu(saved.card(0)), "Remove from saved");
    CHECK(saved.cardCount() == 0);

    // A reply comes with its thread.
    w.a.setSavedItem(conv, old - 999, true, 0, 5); // its thread: old - 1000
    const Message reply = make(old - 999, old - 1000);
    w.a.setSavedPreview(conv, reply.ts, &reply);
    pump();
    REQUIRE(saved.cardCount() == 1);
    pick(menu(saved.card(0)), "Delete message\xE2\x80\xA6");
    CHECK(w.a.findMessage(conv, old - 999) != nullptr);
    REQUIRE(w.win->topPopup() != nullptr); // asks first
    w.win->topPopup()->close();

    w.sh->showPage(shell::Shell::Page::Activity);
    shell::ActivityPage &page = *w.sh->activityPage();
    waitForActivity(page);
    const size_t dm = firstOf(page, model::Backend::ActivityItem::Kind::Dm);
    REQUIRE(dm != SIZE_MAX);
    pump();
    pick(menu(&page.row(dm)), "Save for later");
    CHECK(w.a.findSaved(page.item(dm).conv, page.item(dm).ts) != nullptr);
    CHECK(w.sh->pageOpen(shell::Shell::Page::Activity)); // not the click's jump
}

// The Saved messages page with one message on it that isn't loaded, right
// clicked: `asked` holds the lookup until the test answers it.
struct ColdSaved {
    TwoWorkspaces               w;
    const ConvRef               conv = w.a.findConversation("C0DESIGN");
    const Ts                    old  = w.a.conversation(conv).messages.front().ts - 1000000000;
    model::Backend::MessageDone asked;

    ColdSaved() {
        save(old);
        w.fa.onLookupMessage = [this](ConvRef, Ts, model::Backend::MessageDone done) {
            asked = std::move(done);
        };
        w.sh->showPage(shell::Shell::Page::Saved);
        pump();
    }
    Message message(Ts ts, Ts thread = 0) const {
        Message m;
        m.ts       = ts;
        m.threadTs = thread;
        m.user     = w.a.me;
        m.text     = "An old message";
        return m;
    }
    void save(Ts ts) {
        const Message m = message(ts); // the page doesn't learn of a thread
        w.a.setSavedItem(conv, ts, true, 0, 5);
        w.a.setSavedPreview(conv, ts, &m);
    }
    void rightClick(size_t card) {
        const ui::RectF r = w.sh->savedPage()->card(card)->windowRect();
        auto           *h = app().platform().testHooks();
        h->injectPointerMove(w.win->native(), {r.x + r.w / 2, r.y + r.h / 2});
        h->injectButton(w.win->native(), plat::Button::Right, true);
        h->injectButton(w.win->native(), plat::Button::Right, false);
        pump();
    }
};

TEST("saved page: a right click finds the thread of a reply the page doesn't know as one") {
    ColdSaved s;
    const Ts  root      = s.old - 1000;
    s.w.fa.onLoadThread = [&](ConvRef c, Ts ts) {
        CHECK(ts == root);
        s.w.a.setThreadRoot(c, s.message(root));
        s.w.a.addMessage(c, s.message(s.old, root));
    };
    s.rightClick(0);
    REQUIRE(bool(s.asked));
    s.asked(true, s.message(s.old, root));
    until([&] { return s.w.win->topPopup() != nullptr; });
    CHECK(s.w.win->topPopup() != nullptr);
}

TEST("saved page: a message's menu that comes late doesn't open over what came after it") {
    ColdSaved s;
    s.rightClick(0);
    REQUIRE(bool(s.asked));
    const auto first = std::exchange(s.asked, {});
    // Another card's menu.
    s.save(s.w.a.conversation(s.conv).messages.back().ts);
    pump();
    shell::SavedPage &page = *s.w.sh->savedPage();
    REQUIRE(page.cardCount() == 2);
    s.rightClick(0);
    if (s.asked) // the cards' order: the loaded one is the other
        s.rightClick(1);
    ui::Popup *open = s.w.win->topPopup();
    REQUIRE(open != nullptr);
    first(true, s.message(s.old));
    pump();
    CHECK(s.w.win->topPopup() == open);
}

TEST("saved page: a message's menu that comes after the page was left doesn't open") {
    ColdSaved s;
    s.rightClick(0);
    REQUIRE(bool(s.asked));
    s.w.sh->open(s.conv);
    s.w.sh->showPage(shell::Shell::Page::Saved);
    pump();
    s.asked(true, s.message(s.old));
    pump();
    CHECK(s.w.win->topPopup() == nullptr);
}

TEST("saved page: a message's menu that comes late doesn't open over a dialog") {
    ColdSaved s;
    s.rightClick(0);
    REQUIRE(bool(s.asked));
    s.w.ctx.forwardMessage(s.conv, s.w.a.conversation(s.conv).messages.back().ts, {});
    pump();
    ui::Popup *dialog = s.w.win->topPopup();
    REQUIRE(dialog != nullptr);
    s.asked(true, s.message(s.old));
    pump();
    CHECK(s.w.win->topPopup() == dialog);
}

TEST("saved page: a right click on a message that is gone says so") {
    ColdSaved s;
    s.rightClick(0);
    REQUIRE(bool(s.asked));
    CHECK_FALSE(s.w.sh->errorBanner()->visible());
    s.asked(false, {});
    pump();
    CHECK(s.w.win->topPopup() == nullptr);
    CHECK(s.w.sh->errorBanner()->visible());
    CHECK_STR(s.w.sh->errorBanner()->text(), "Couldn't find the message.");
}

TEST("message jumps: a permalink without thread metadata can still reach a cold reply") {
    TwoWorkspaces w;
    const ConvRef conv   = w.a.findConversation("C0DESIGN");
    const Ts      root   = w.a.conversation(conv).messages.back().ts;
    const Ts      target = root + 1500000;
    w.a.workspaceUrl     = "https://lumen.slack.com/";
    w.fa.onLookupMessage = [&](ConvRef got, Ts ts, model::Backend::MessageDone done) {
        CHECK(got == conv);
        CHECK(ts == target);
        Message reply;
        reply.ts       = target;
        reply.threadTs = root;
        reply.user     = w.a.me;
        reply.text     = "The omitted original reply";
        done(true, std::move(reply));
    };
    REQUIRE(w.sh->openSlackLink(w.a.permalink(conv, target)));
    REQUIRE(w.sh->threadOpen());
    Message reply;
    reply.ts       = target;
    reply.threadTs = root;
    reply.user     = w.a.me;
    reply.text     = "The omitted original reply";
    w.a.addMessage(conv, std::move(reply));
    auto &list = static_cast<screens::ThreadPanel *>(w.sh->threadPanel())->list();
    CHECK(list.threadRoot() == root);
    REQUIRE(until([&] { return showsJump(list, target); }));
}

TEST("message jumps: a cold reply inside the loaded history opens its thread without asking") {
    TwoWorkspaces w;
    const ConvRef conv   = w.a.findConversation("C0DESIGN");
    const Ts      root   = w.a.conversation(conv).messages.back().ts;
    const Ts      target = root + 1500000;
    w.a.workspaceUrl     = "https://lumen.slack.com/";
    w.a.updateConversation(conv, [](Conversation &c) { c.hasMoreBefore = true; });
    w.fa.onLookupMessage = [&](ConvRef, Ts, model::Backend::MessageDone done) {
        Message reply;
        reply.ts       = target;
        reply.threadTs = root;
        reply.user     = w.a.me;
        reply.text     = "The omitted original reply";
        done(true, std::move(reply));
    };
    REQUIRE(w.sh->openSlackLink(w.a.permalink(conv, target)));
    REQUIRE(until([&] { return w.sh->threadOpen() || w.win->topPopup() != nullptr; }));
    CHECK(w.win->topPopup() == nullptr); // paging back can't reach a newer message
    CHECK(w.sh->threadOpen());
}

TEST("message jumps: Saved and Threads reveal the selected reply") {
    TwoWorkspaces        w;
    const ConvRef        conv   = w.a.findConversation("C0DESIGN");
    const Ts             root   = w.a.conversation(conv).messages.front().ts;
    const Ts             target = root + 90000000;
    std::vector<Message> replies;
    for (int i = 1; i <= 90; ++i) {
        Message reply;
        reply.ts       = root + i * 1000000;
        reply.threadTs = root;
        reply.user     = w.a.me;
        reply.text     = "A reply in the followed thread";
        replies.push_back(std::move(reply));
    }
    w.a.addPage(conv, std::move(replies));
    w.a.setSavedItem(conv, target, true);
    w.a.setSavedPreview(conv, target, w.a.findMessage(conv, target));
    w.sh->showPage(shell::Shell::Page::Saved);
    auto &saved = *w.sh->savedPage();
    REQUIRE(saved.cardCount() == 1);
    saved.activate(0);
    REQUIRE(w.sh->threadOpen());
    auto &list = static_cast<screens::ThreadPanel *>(w.sh->threadPanel())->list();
    REQUIRE(until([&] { return showsJump(list, target); }));

    w.fa.setThreadFollowed(conv, root, true);
    w.sh->showPage(shell::Shell::Page::Threads);
    auto &threads = *w.sh->threadsPage();
    REQUIRE(until([&] { return threads.cardCount() != 0; }));
    for (size_t i = 0; i < threads.cardCount(); ++i)
        if (threads.card(i).root() == root) {
            threads.card(i).openThread(target - 1000000);
            break;
        }
    REQUIRE(w.sh->threadOpen());
    REQUIRE(until([&] { return showsJump(list, target - 1000000); }));
}

TEST("workspaces: a labeled Slack permalink opens the original thread in its workspace") {
    TwoWorkspaces w;
    w.a.workspaceUrl   = "https://lumen.slack.com/";
    w.b.workspaceUrl   = "https://second.slack.com/";
    const ConvRef dest = w.b.findConversation("C0DESIGN");
    const Ts      root = w.b.conversation(dest).messages.back().ts + 1000000;
    Message       parent;
    parent.ts   = root;
    parent.user = w.b.me;
    parent.text = "Original thread";
    w.b.addMessage(dest, std::move(parent));
    const Ts                 replyTs = root + 30000000;
    std::vector<std::string> opened;
    w.ctx.openUrl = [&](const std::string &url) { opened.push_back(url); };

    const auto followOriginal = [&](const std::string &url) {
        std::vector<screens::LinkTarget> targets;
        const auto                       label =
            screens::richText(w.ctx, "<" + url + "|View original message>", {}, nullptr, &targets);
        CHECK_STR(label.text, "View original message");
        REQUIRE(targets.size() == 1);
        screens::activateTarget(w.ctx, targets.front(), w.win.get(), {}, {});
    };
    // Both workspaces have this channel ID. The permalink names the second.
    const std::string original = w.b.permalink(dest, replyTs, root);
    followOriginal(original);
    CHECK(opened.empty());
    CHECK(&w.ctx.store() == &w.b);
    CHECK(w.sh->current() == dest);
    auto *thread = static_cast<screens::ThreadPanel *>(w.sh->threadPanel());
    REQUIRE(thread != nullptr);
    CHECK(thread->list().threadRoot() == root);
    REQUIRE(thread->list().state() == screens::MessageList::State::Loading);
    // Slack writes the fetched replies to the store before the load callback.
    std::vector<Message> replies;
    for (int i = 1; i <= 80; ++i) {
        Message reply;
        reply.ts       = root + i * 1000000;
        reply.threadTs = root;
        reply.user     = w.b.me;
        reply.text     = reply.ts == replyTs ? "The original message" : "Another reply";
        replies.push_back(std::move(reply));
    }
    w.b.addPage(dest, std::move(replies));
    auto      &messages = thread->list();
    const auto showing  = [&](Ts ts) {
        for (int i = std::max(0, messages.list().firstVisible());
             i <= messages.list().lastVisible();
             ++i)
            if (messages.items()[size_t(i)].ts == ts)
                return messages.flashing(ts);
        return false;
    };
    REQUIRE(until([&] { return showing(replyTs); }));

    // A cached thread still refreshes if the linked reply is missing.
    const Ts uncachedTs = root + 70500000;
    followOriginal(w.b.permalink(dest, uncachedTs, root));
    CHECK(messages.state() == screens::MessageList::State::None);
    Message uncached;
    uncached.ts       = uncachedTs;
    uncached.threadTs = root;
    uncached.user     = w.b.me;
    uncached.text     = "Original reply absent from the cache";
    w.b.addMessage(dest, std::move(uncached));
    REQUIRE(until([&] { return showing(uncachedTs); }));

    // A neutral host cannot identify one of two workspaces with the same channel.
    const std::string neutral = "https://slack.com" + original.substr(w.b.workspaceUrl.size() - 1);
    screens::activateTarget(w.ctx, {mrkdwn::Kind::Link, neutral}, w.win.get(), {}, {});
    REQUIRE(opened.size() == 1);
    CHECK_STR(opened.back(), neutral);
}

TEST("workspaces: Slack message permalinks open in channels and DMs") {
    TwoWorkspaces w;
    w.a.workspaceUrl = "https://lumen.slack.com/";
    struct Chat {
        const char *id;
        ConvKind    kind;
    };
    const Chat chats[] = {
        {"C0PUBLIC", ConvKind::Channel},
        {"G0PRIVATE", ConvKind::Private},
        {"D0DIRECT", ConvKind::Dm},
        {"G0GROUP", ConvKind::Group},
    };
    std::vector<std::string> opened;
    w.ctx.openUrl = [&](const std::string &url) { opened.push_back(url); };

    constexpr Ts root = 1786008939071009;
    for (const Chat &chat : chats) {
        Conversation conversation;
        conversation.id    = chat.id;
        conversation.name  = chat.id;
        conversation.kind  = chat.kind;
        const ConvRef dest = w.a.addConversation(std::move(conversation));
        Message       message;
        message.ts   = root;
        message.user = w.a.me;
        message.text = "Original";
        w.a.addMessage(dest, std::move(message));

        const std::string original = w.a.permalink(dest, root);
        const auto        chip     = mrkdwn::refToToken(mrkdwn::parseMessageLink(original));
        screens::activateTarget(w.ctx, {mrkdwn::Kind::MessageLink, chip}, w.win.get(), {}, {});
        CHECK(w.sh->current() == dest);
        CHECK(!w.sh->threadOpen());

        const std::string reply = w.a.permalink(dest, root + 1000, root);
        screens::activateTarget(w.ctx, {mrkdwn::Kind::Link, reply}, w.win.get(), {}, {});
        REQUIRE(w.sh->threadOpen());
        auto *thread = static_cast<screens::ThreadPanel *>(w.sh->threadPanel());
        REQUIRE(thread != nullptr);
        CHECK(thread->list().threadRoot() == root);
    }
    CHECK(opened.empty());
}

TEST("workspaces: a Slack desktop message link scrolls and flashes its target") {
    TwoWorkspaces w;
    const ConvRef dest    = w.b.findConversation("C0DESIGN");
    const Ts      root    = w.b.conversation(dest).messages.front().ts;
    const Ts      replyTs = root + 1000;
    Message       reply;
    reply.ts       = replyTs;
    reply.threadTs = root;
    reply.user     = w.b.me;
    reply.text     = "A thread reply";
    w.b.addMessage(dest, std::move(reply));
    for (int i = 0; i < 60; ++i)
        w.post(w.b, "C0DESIGN", "A more recent message");
    w.show(kKeyB);
    w.sh->open(dest);
    pump();
    auto *messages = static_cast<screens::MessageList *>(w.sh->messagesView());
    messages->list().scrollToBottom();
    pump();
    const auto rootVisible = [&] {
        for (int i = std::max(0, messages->list().firstVisible());
             i <= messages->list().lastVisible() && size_t(i) < messages->items().size();
             ++i)
            if (messages->items()[size_t(i)].ts == root)
                return true;
        return false;
    };
    REQUIRE(!rootVisible());

    const std::string channel = "slack://channel?team=T0SECOND&id=C0DESIGN&host=slack.com";
    REQUIRE(w.sh->openSlackLink(channel + "&message=" + model::formatTs(root)));
    CHECK(messages->flashing(root));
    REQUIRE(until(rootVisible));
    CHECK(!w.sh->threadOpen());

    REQUIRE(w.sh->openSlackLink(
        channel + "&message=" + model::formatTs(replyTs) + "&thread_ts=" + model::formatTs(root)
    ));
    auto *thread = static_cast<screens::ThreadPanel *>(w.sh->threadPanel());
    REQUIRE(thread != nullptr && w.sh->threadOpen());
    CHECK(thread->root() == root);
    REQUIRE(until([&] { return thread->list().flashing(replyTs); }));
}
#endif
TEST("workspaces: Slack deep links switch workspaces, open conversations and open DMs") {
    TwoWorkspaces            w;
    std::vector<std::string> opened;
    w.ctx.openUrl = [&](const std::string &url) { opened.push_back(url); };

    CHECK(w.sh->openSlackLink("slack://open?team=T0SECOND"));
    CHECK(&w.ctx.store() == &w.b);
    CHECK(w.sh->openSlackLink("slack://open"));
    CHECK(&w.ctx.store() == &w.b);

    w.sh->setWorkspaceLive(kKeyB, false);
    w.show(kKeyA);
    CHECK(w.sh->openSlackLink("slack://channel?team=T0SECOND&id=C0DESIGN"));
    CHECK(&w.ctx.store() == &w.a); // cold launch, the target is still connecting
    w.sh->setWorkspaceLive(kKeyB, true);
    CHECK(&w.ctx.store() == &w.b);
    CHECK(w.sh->current() == w.b.findConversation("C0DESIGN"));

    CHECK(w.sh->openSlackLink("https://slack.com/app_redirect?channel=general&team=T0SECOND"));
    CHECK(w.sh->current() == w.b.findConversation("C0GENERAL"));

    CHECK(w.sh->openSlackLink("slack://user?id=U0MIRA&team=T0SECOND"));
    REQUIRE(until([&] { return w.sh->current() == w.b.findConversation("D0MIRA"); }));
    const Conversation &dm = w.b.conversation(w.sh->current());
    CHECK(dm.kind == ConvKind::Dm);
    CHECK(dm.dmUser == w.b.findUser("U0MIRA"));
    CHECK(opened.empty());
}

TEST("workspaces: Slack App Home links hand the requested tab to the web client") {
    TwoWorkspaces w;
    std::string   opened;
    w.ctx.openUrl = [&](const std::string &url) { opened = url; };
    for (const std::string tab : {"home", "about", "messages"}) {
        CHECK(w.sh->openSlackLink("slack://app?team=T0SECOND&id=A0TEST&tab=" + tab));
        CHECK_STR(opened, "https://app.slack.com/client/T0SECOND/A0TEST?tab=" + tab);
    }
    CHECK(w.sh->openSlackLink("https://slack.com/app_redirect?team=T0SECOND&app=A0TEST"));
    CHECK_STR(opened, "https://app.slack.com/client/T0SECOND/A0TEST");
}

TEST("workspaces: a Slack video handoff opens local media without reopening the file page") {
    TwoWorkspaces w;
    auto         &video            = w.fb.fileForLink;
    video.id                       = "F0VIDEO";
    video.name                     = "Demo clip.mp4";
    video.mime                     = "video/mp4";
    video.path                     = "https://files.slack.com/files-pri/T0SECOND-F0VIDEO/Demo.mp4";
    video.permalink                = "https://second.slack.com/files/U0MIRA/F0VIDEO";
    const std::string    native    = "slack://file?team=T0SECOND&id=F0VIDEO";
    int                  downloads = 0;
    std::string          destination;
    model::Backend::Done complete;
    w.fb.onFileDownload = [&](const std::string &from, std::string to, model::Backend::Done done) {
        CHECK_STR(from, video.path);
        ++downloads;
        destination = std::move(to);
        complete    = std::move(done);
    };
    std::vector<std::string> urls;
    w.ctx.openUrl = [&](const std::string &url) {
        urls.push_back(url);
        // Model Slack Web handing this same file back to its desktop handler.
        if (url == video.permalink && urls.size() == 1)
            CHECK(w.sh->openSlackLink(native));
    };
    REQUIRE(w.sh->openSlackLink(native));
    REQUIRE(complete);
    REQUIRE(w.sh->openSlackLink(native)); // another click while the same file is downloading
    CHECK(downloads == 1);
    CHECK(urls.empty());
    REQUIRE(file::writeAtomic(destination, "synthetic video bytes"));
    complete(true, {});
    REQUIRE(until([&] { return !urls.empty(); }));
    REQUIRE(urls.size() == 1);
    CHECK(downloads == 1);
    CHECK(&w.ctx.store() == &w.b);
    const std::string local = file::fromFileUrl(urls.front());
    REQUIRE(!local.empty());
    CHECK(file::extension(local) == "mp4");
    std::string bytes;
    CHECK(file::readAll(local, &bytes));
    CHECK_STR(bytes, "synthetic video bytes");
    REQUIRE(w.sh->openSlackLink(native)); // the completed local copy is reusable
    CHECK(downloads == 1);
    REQUIRE(urls.size() == 2);
    CHECK_STR(urls[0], urls[1]);
    file::remove(local);

    // Failed downloads don't send the user back into Slack Web either.
    w.fb.onFileDownload = [&](const std::string &, std::string, model::Backend::Done done) {
        ++downloads;
        done(false, "not_authed");
    };
    REQUIRE(w.sh->openSlackLink(native));
    REQUIRE(until([&] { return downloads == 2; }));
    CHECK(urls.size() == 2);
}

#ifdef MSGA_HAVE_MESSAGES
TEST("workspaces: Word attachments save the original from messages, Files and Slack links") {
    TwoWorkspaces w;
    w.show(kKeyB);
    w.b.workspaceUrl = "https://second.slack.com/";
    auto &doc        = w.fb.fileForLink;
    doc.id           = "F0WORD";
    doc.name         = "Report.docx";
    doc.mime         = "application/vnd.openxmlformats-officedocument.wordprocessingml.document";
    doc.permalink    = "https://second.slack.com/files/U0MIRA/F0WORD/report.docx";
    doc.path         = "https://files.slack.com/files-pri/T0SECOND-F0WORD/report.docx";
    doc.original     = "https://files.slack.com/files-pri/T0SECOND-F0WORD/download/report.docx";

    Conversation chat;
    chat.id            = "C0FILES";
    chat.name          = "files";
    const ConvRef conv = w.b.addConversation(std::move(chat));
    Message       msg;
    msg.ts   = 1786000000000000;
    msg.user = w.b.me;
    msg.extras().files.push_back(doc);
    w.b.addMessage(conv, std::move(msg));
    w.sh->open(conv);
    pump();
    auto *messages = w.sh->messagesView();
    auto *card     = static_cast<ui::Clickable *>(findNamed(messages, doc.name));
    REQUIRE(card);
    auto *page = w.win->root().add<shell::FilesPage>(w.ctx);
    page->open(conv);
    REQUIRE(page->rowCount() == 1);
    const std::string native    = "slack://file?team=T0SECOND&id=F0WORD";
    int               downloads = 0;
    w.fb.onFileDownload =
        [&](const std::string &from, std::string path, model::Backend::Done done) {
            CHECK_STR(from, doc.original);
            ++downloads;
            done(file::writeAtomic(path, "Word upload bytes"), {});
        };
    std::vector<std::string> urls;
    w.ctx.openUrl         = [&](const std::string &url) { urls.push_back(url); };
    const std::string dir = base::test::makeTempDir("word-attachment-");
    for (const auto &activate : std::vector<prim::Fn<void()>>{
             [&] { card->activate(); },
             [&] { page->activate(0); },
             [&] { CHECK(w.sh->openSlackLink(native)); },
             [&] { CHECK(w.sh->openSlackLink(doc.permalink)); }
         }) {
        const std::string path = file::join(dir, std::to_string(downloads) + ".docx");
        REQUIRE(hooks().fileDialogRespond({path}));
        activate();
        REQUIRE(until([&] { return file::exists(path); }));
        plat::FileDialogDesc d;
        REQUIRE(hooks().lastFileDialog(&d));
        CHECK(d.mode == plat::FileDialogDesc::Mode::Save);
        CHECK_STR(d.suggestedName, doc.name);
        std::string bytes;
        CHECK(file::readAll(path, &bytes));
        CHECK_STR(bytes, "Word upload bytes");
    }
    CHECK(downloads == 4);
    REQUIRE(hooks().fileDialogRespond({}));
    CHECK(w.sh->openSlackLink(native));
    pump();
    CHECK(downloads == 4);
    CHECK(urls.empty());

    // A cached card with only an ID gets fresh metadata once from its own workspace.
    File partial;
    partial.id              = doc.id;
    const std::string fresh = file::join(dir, "resolved.docx");
    w.fb.requestedFile.clear();
    REQUIRE(hooks().fileDialogRespond({fresh}));
    static_cast<screens::MessageList *>(messages)->openFile(partial);
    REQUIRE(until([&] { return file::exists(fresh); }));
    CHECK_STR(w.fb.requestedFile, doc.id);
    CHECK(downloads == 5);
    CHECK(urls.empty());

    // The Save dialog may answer after another workspace was selected.
    REQUIRE(hooks().fileDialogRespond({file::join(dir, "other-workspace.docx")}));
    CHECK(w.sh->openSlackLink(native));
    w.ctx.backend.setTarget(w.fa);
    pump();
    CHECK(downloads == 5);
    CHECK(!file::exists(file::join(dir, "other-workspace.docx")));
    CHECK(urls.empty());
    w.ctx.backend.setTarget(w.fb);
}

#endif

TEST("workspaces: a file link opens its external provider or reports an unusable Slack upload") {
    TwoWorkspaces w;
    auto         &f                 = w.fb.fileForLink;
    f.id                            = "F0EXTERNAL";
    f.name                          = "Report.docx";
    f.permalink                     = "https://second.slack.com/files/U0MIRA/F0EXTERNAL";
    f.external                      = "https://provider.example/document";
    const std::string        native = "slack://file?team=T0SECOND&id=F0EXTERNAL";
    std::vector<std::string> urls;
    std::vector<std::string> errors;
    w.ctx.openUrl         = [&](const std::string &url) { urls.push_back(url); };
    w.ctx.backend.onError = [&](const std::string &msg) { errors.push_back(msg); };
    w.fb.onFileDownload   = [&](const std::string &, std::string, model::Backend::Done) {
        CHECK(false); // No trusted upload URL in these records.
    };
    REQUIRE(w.sh->openSlackLink(native));
    REQUIRE(urls.size() == 1);
    CHECK_STR(urls.front(), f.external);
    CHECK(errors.empty());
    f.external.clear();
    for (const std::string source :
         {"",
          "https://files.slack.com.example/files-pri/T0SECOND-F0EXTERNAL/file",
          "http://files.slack.com/files-pri/T0SECOND-F0EXTERNAL/file",
          "https://files.slack.com:444/files-pri/T0SECOND-F0EXTERNAL/file",
          "https://second.slack.com/files/U0MIRA/F0EXTERNAL",
          "file:///tmp/example"}) {
        f.path = source;
        errors.clear();
        CHECK(w.sh->openSlackLink(native));
        CHECK(errors.size() == 1);
        CHECK(urls.size() == 1);
    }
}

TEST("workspaces: Slack file links open the file and only share on confirmation") {
    TwoWorkspaces w;
    w.fb.fileForLink.id        = "F0TEST";
    w.fb.fileForLink.name      = "Test document";
    w.fb.fileForLink.permalink = "https://second.slack.com/files/U0MIRA/F0TEST";
    std::string opened;
    w.ctx.openUrl = [&](const std::string &url) { opened = url; };

    CHECK(w.sh->openSlackLink("slack://file?team=T0SECOND&id=F0TEST"));
    CHECK(&w.ctx.store() == &w.b);
    CHECK_STR(w.fb.requestedFile, "F0TEST");
    CHECK(opened.empty()); // A permalink alone cannot open the file without redirecting again.

    const ConvRef general = w.b.findConversation("C0GENERAL");
    const size_t  before  = w.b.conversation(general).messages.size();
    CHECK(w.sh->openSlackLink("slack://share-file?team=T0SECOND&id=F0TEST"));
    pump();
    auto *dialog = w.win->topPopup();
    REQUIRE(dialog != nullptr);
    CHECK(w.b.conversation(general).messages.size() == before);
    typeInto(*w.win, "#gen");
    press(*w.win, plat::Key::Enter);
    auto *share = static_cast<ui::Clickable *>(findNamed(dialog, "Share"));
    REQUIRE(share != nullptr && share->enabled());
    share->onClick();
    pump();
    REQUIRE(w.b.conversation(general).messages.size() == before + 1);
    CHECK_STR(w.b.conversation(general).messages.back().text, w.fb.fileForLink.permalink);
}

TEST("Slack deep links reject malformed IDs, hosts and timestamps") {
    using Kind = shell::SlackDeepLink::Kind;
    CHECK(shell::parseSlackDeepLink("slack://unknown?team=T0123").kind == Kind::Workspace);
    CHECK(shell::parseSlackDeepLink("slack://channel?id=%430123").id == "C0123");
    CHECK(shell::parseSlackDeepLink("slack://file?team=T0123&id=F1%2Fbad").kind == Kind::None);
    CHECK(
        shell::parseSlackDeepLink("https://app.slack.com.evil.test/client/T0123/C0123").kind ==
        Kind::None
    );
    CHECK(
        shell::parseSlackDeepLink("https://example.slack.com/archives/C0123/p999999999999123456")
            .kind == Kind::None
    );
    CHECK(
        shell::parseSlackDeepLink("https://second.slack.com.example/files/U1/F1/a").kind ==
        Kind::None
    );
    CHECK(
        shell::parseSlackDeepLink("https://second.slack.com/files/U1/F1%2Fother/a").kind ==
        Kind::None
    );
    const auto teamFile = shell::parseSlackDeepLink("https://app.slack.com/files/T0123/F0123/name");
    CHECK(teamFile.kind == Kind::File);
    CHECK_STR(teamFile.team, "T0123");
    const auto web = shell::parseSlackDeepLink(
        "https://app.slack.com/client/T0123/C0123/p1786008939071009?thread_ts=1786008933.000000"
    );
    CHECK(web.kind == Kind::Conversation);
    CHECK_STR(web.team, "T0123");
    CHECK(web.message == 1786008939071009);
    CHECK(web.thread == 1786008933000000);
}

TEST("workspaces: the presence mode and real input reach every running workspace") {
    TwoWorkspaces w;
    w.settings.presence = 1; // Settings → System → Presence: while using
    w.sh->applySettings();
    CHECK(w.fa.mode == Backend::PresenceMode::WhileUsing);
    CHECK(w.fb.mode == Backend::PresenceMode::WhileUsing); // the background one too
    auto     *hooks = app().platform().testHooks();
    const int a = w.fa.activity, b = w.fb.activity;
    hooks->injectPointerMove(w.win->native(), {600, 400});
    hooks->injectButton(w.win->native(), plat::Button::Left, true);
    hooks->injectButton(w.win->native(), plat::Button::Left, false);
    pump();
    CHECK(w.fa.activity == a + 1);
    CHECK(w.fb.activity == b + 1);
}

// ── Notifications, huddles, reminders ───────────────────────────────────────

TEST("notifications: the titles and gates — level, mutes, replies to unloaded threads") {
    TwoWorkspaces w;
    Store        &a       = w.a;
    const ConvRef general = a.findConversation("C0GENERAL"), dm = a.findConversation("D0MIRA");
    plat::TestHooks::NotificationProbe n;
    uint64_t                           last  = lastNotification(nullptr);
    auto                               fresh = [&] {
        const uint64_t id = lastNotification(&n);
        const bool     is = id > last;
        last              = std::max(last, id);
        return is;
    };
    // A channel: "#name", the sender before the text.
    w.post(a, "C0GENERAL", "the build is green");
    pump();
    REQUIRE(fresh());
    CHECK_STR(n.title, "#general");
    CHECK_STR(n.body, "Mira Okafor: the build is green");
    // A DM: the sender is the title.
    w.post(a, "D0MIRA", "lunch?");
    pump();
    REQUIRE(fresh());
    CHECK_STR(n.title, "Mira Okafor");
    CHECK_STR(n.body, "lunch?");
    // Long text: 97 characters and "…".
    w.post(a, "D0MIRA", std::string(150, 'x').c_str());
    pump();
    REQUIRE(fresh());
    CHECK_STR(n.body, std::string(97, 'x') + "\xE2\x80\xA6");
    // "Direct messages and mentions only": a plain channel post is quiet, a
    // mention and a DM are not.
    w.settings.notifyLevel = 1;
    w.post(a, "C0GENERAL", "plain news");
    pump();
    CHECK(!fresh());
    const Ts mentionTs = a.conversation(general).latest + 1000;
    w.post(a, "C0GENERAL", ("ping <@" + a.user(a.me).id + ">").c_str());
    pump();
    CHECK(fresh());
#ifdef MSGA_HAVE_MESSAGES
    // Its click doesn't just open the conversation -- it scrolls to and
    // flashes that exact message (not only a reply's thread, see below).
    w.sh->open(dm); // somewhere else, so the click has to navigate back
    pump();
    plat::Event mentionClick;
    mentionClick.type = plat::EventType::NotificationActivated;
    mentionClick.id   = last;
    w.sh->handleAppEvent(mentionClick);
    pump();
    CHECK(w.sh->current() == general);
    CHECK(static_cast<screens::MessageList *>(w.sh->messagesView())->flashing(mentionTs));
    // Away again, somewhere neither general nor dm: both must stay
    // off-screen for the rest of this test's notification checks.
    w.sh->open(a.findConversation("C0DESIGN"));
    pump();
#endif
    w.post(a, "D0MIRA", "still here");
    pump();
    CHECK(fresh());
    // A muted conversation says nothing, a mention in it neither.
    a.updateConversation(general, [](Conversation &c) { c.muted = true; });
    w.post(a, "C0GENERAL", ("ping <@" + a.user(a.me).id + ">").c_str());
    pump();
    CHECK(!fresh());
    a.updateConversation(general, [](Conversation &c) { c.muted = false; });
    // A reply to a thread that isn't loaded (Store::announceReply): only
    // when it matters on this level — a thread I follow.
    Message reply;
    reply.ts       = a.conversation(general).latest + 5000;
    reply.threadTs = a.conversation(general).latest;
    reply.user     = a.findUser("U0MIRA");
    reply.text     = "thread news";
    a.announceReply(general, reply);
    pump();
    CHECK(!fresh());
    w.fa.followedRoot = reply.threadTs;
    a.announceReply(general, reply);
    pump();
    REQUIRE(fresh());
    CHECK_STR(n.body, "Mira Okafor: thread news");
    // Its click opens the conversation with that thread.
    plat::Event e;
    e.type = plat::EventType::NotificationActivated;
    e.id   = last;
    w.sh->handleAppEvent(e);
    pump();
    CHECK(w.sh->current() == general);
    CHECK(w.sh->threadOpen());
    (void)dm;
}

// Issue #151: reading a conversation (here or on another client: a Meta
// with the cursor moved) or a thread takes its notifications back from the
// OS; other conversations' and threads' stay, and so do the unread ones.
TEST("notifications: a new DM, mention or followed reply asks for attention, unfocused") {
    plat::TestHooks *hooks = app().platform().testHooks();
    using W                = TwoWorkspaces;
    // Whether `change`, in a window that is (not) focused, asks. A window
    // each: headless flags one only until it is first activated.
    auto asks              = [&](bool on, bool focused, const prim::Fn<void(W &)> &change) {
        W w;
        w.settings.requestAttention = on;
        plat::Event e;
        e.type   = focused ? plat::EventType::FocusIn : plat::EventType::FocusOut;
        e.window = &w.win->native();
        w.win->handle(e);
        change(w);
        for (int i = 0; i < 20; ++i) // past Shell::attentionSoon's 50 ms
            app().pump(5);
        bool asked = false;
        hooks->wantsAttention(w.win->native(), &asked);
        return asked;
    };
    auto dm    = [](W &w) { w.post(w.b, "D0MIRA", "hi"); };
    auto ping  = [](W &w) { w.post(w.b, "C0ENG", "<!here> look"); };
    // A reply in a thread that has an unread one already.
    auto reply = [](W &w) {
        const ConvRef c = w.b.findConversation("C0ENG");
        w.b.setUnreadThreads(1);
        Message m;
        m.threadTs = w.b.conversation(c).latest;
        m.ts       = m.threadTs + 1000;
        m.user     = w.b.findUser("U0MIRA");
        m.text     = "one more";
        w.b.announceReply(c, m);
    };
    auto followed = [&](W &w) {
        w.fb.followedRoot = w.b.conversation(w.b.findConversation("C0ENG")).latest;
        reply(w);
    };
    CHECK(asks(true, false, dm));
    CHECK(asks(true, false, ping));
    CHECK(asks(true, false, followed));
    CHECK(asks(true, false, [&](W &w) { // another DM is read elsewhere at once
        const ConvRef c = w.a.findConversation("D0MIRA");
        w.a.updateConversation(c, [](Conversation &x) { x.unread = 0; });
        dm(w);
    }));
    CHECK(asks(true, false, [&](W &w) { // not a notification: its own switch
        w.settings.notifications = false;
        dm(w);
    }));

    CHECK_FALSE(asks(false, false, dm)); // the setting is off by default
    CHECK_FALSE(asks(true, true, dm));   // focused
    CHECK_FALSE(asks(true, false, [](W &w) { w.post(w.b, "C0ENG", "plain news"); }));
    CHECK_FALSE(asks(true, false, reply)); // a thread I don't follow
    CHECK_FALSE(asks(true, false, [&](W &w) {
        w.b.workspaceMuted = true;
        dm(w);
    }));
    // Unread, but nothing new: marked so on another client, or a workspace
    // that connects with what waited there.
    CHECK_FALSE(asks(true, false, [](W &w) {
        const ConvRef c = w.b.findConversation("D0MIRA");
        w.b.updateConversation(c, [](Conversation &x) { ++x.unread; });
    }));
    CHECK_FALSE(asks(true, false, [](W &w) {
        w.sh->detachWorkspace(kKeyB);
        w.sh->attachWorkspace(kKeyB, w.b, w.fb);
        w.sh->setWorkspaceLive(kKeyB, true);
    }));
}

TEST("notifications: read conversations and threads take theirs back, others stay") {
    TwoWorkspaces                      w;
    Store                             &b       = w.b;
    const ConvRef                      general = b.findConversation("C0GENERAL");
    const ConvRef                      dm      = b.findConversation("D0MIRA");
    plat::TestHooks::NotificationProbe n;
    auto                               shown = [&](uint64_t id) {
        return app().platform().testHooks()->notificationProbe(id, &n);
    };
    auto next = [&](uint64_t after) {
        uint64_t id = 0;
        until([&] { return (id = lastNotification(nullptr)) > after; });
        return id > after ? id : 0;
    };
    const uint64_t before = lastNotification(nullptr);
    w.post(b, "C0GENERAL", "first");
    const uint64_t first = next(before);
    REQUIRE(first);
    const Ts firstTs = b.conversation(general).latest;
    w.post(b, "C0GENERAL", "second");
    const uint64_t second = next(first);
    REQUIRE(second);
    const Ts secondTs = b.conversation(general).latest;
    w.post(b, "D0MIRA", "a dm");
    const uint64_t direct = next(second);
    REQUIRE(direct);
    // A reply in a followed thread of general.
    Message reply;
    reply.ts          = secondTs + 5000;
    reply.threadTs    = firstTs;
    reply.user        = b.findUser("U0MIRA");
    reply.text        = "thread news";
    w.fb.followedRoot = reply.threadTs;
    b.announceReply(general, reply);
    const uint64_t threaded = next(direct);
    REQUIRE(threaded);
    // Read up to the first one only: the second is still unread.
    b.markRead(general, firstTs);
    pump();
    CHECK(!shown(first));
    CHECK(shown(second));
    CHECK(shown(direct));
    CHECK(shown(threaded)); // a thread is read on its own
    // Read on another client (channel_marked): the rest of general goes.
    b.updateConversation(general, [&](Conversation &c) { c.lastRead = secondTs; });
    pump();
    CHECK(!shown(second));
    CHECK(shown(direct));
    CHECK(shown(threaded));
    // Another thread's read leaves it; its own takes it back.
    b.threadRead(general, secondTs, reply.ts);
    b.threadRead(dm, firstTs, reply.ts);
    pump();
    CHECK(shown(threaded));
    b.threadRead(general, firstTs, reply.ts - 1);
    pump();
    CHECK(shown(threaded)); // read, but not up to it
    b.threadRead(general, firstTs, reply.ts);
    pump();
    CHECK(!shown(threaded));
    CHECK(shown(direct));
    // The same conversation in the other workspace is not this one.
    w.a.markRead(w.a.findConversation("D0MIRA"), b.conversation(dm).latest);
    pump();
    CHECK(shown(direct));
    // Read in the open chat: opening the DM reads it.
    w.show(kKeyB);
    w.sh->open(dm);
    pump();
    REQUIRE(until([&] { return b.conversation(dm).lastRead >= b.conversation(dm).latest; }));
    pump();
    CHECK(!shown(direct));
}

TEST("notifications: a sender's picture not decoded yet is waited for, not skipped") {
    TwoWorkspaces w;
    Store        &a = w.a;
    REQUIRE(!a.user(a.findUser("U0MIRA")).avatar.empty()); // the fixture's mira.png
    const uint64_t before = lastNotification(nullptr);
    w.post(a, "D0MIRA", "lunch?");
    plat::TestHooks::NotificationProbe n;
    REQUIRE(until([&] { return lastNotification(&n) > before; }));
    CHECK_STR(n.title, "Mira Okafor");
    CHECK(n.imageSize.w == 64 && n.imageSize.h == 64);
}

TEST("huddles: the start notifies once with Join; the pill and the banner follow the room") {
    TwoWorkspaces w;
    std::string   opened;
    w.ctx.openUrl          = [&](const std::string &u) { opened = u; };
    w.fa.huddles           = true;
    Store         &a       = w.a;
    const ConvRef  general = a.findConversation("C0GENERAL");
    const UserRef  mira    = a.findUser("U0MIRA");
    const uint64_t before  = lastNotification(nullptr);
    a.updateConversation(general, [&](Conversation &c) {
        c.huddleActive       = true;
        c.huddleLink         = "https://app.slack.com/huddle/T0LUMEN/C0GENERAL";
        c.huddleParticipants = {mira};
    });
    pump();
    plat::TestHooks::NotificationProbe n;
    const uint64_t                     id = lastNotification(&n);
    REQUIRE(id > before);
    CHECK_STR(n.title, "#general");
    CHECK_STR(n.body, "Mira Okafor started a huddle");
    REQUIRE(n.actionLabels.size() == 1);
    CHECK_STR(n.actionLabels[0], "Join");
    // The same huddle again (any Meta change) says nothing more.
    a.updateConversation(general, [&](Conversation &c) { c.topic = "x"; });
    pump();
    CHECK(lastNotification(nullptr) == id);
    // "Join" opens the room's link.
    plat::Event e;
    e.type   = plat::EventType::NotificationActivated;
    e.id     = id;
    e.action = "join";
    w.sh->handleAppEvent(e);
    CHECK_STR(opened, "https://app.slack.com/huddle/T0LUMEN/C0GENERAL");
    // The sidebar's pill: one participant; its click joins too.
    CHECK(w.sh->sidebar().rowState(general).huddle == 1);
    opened.clear();
    CHECK(w.sh->sidebar().joinHuddle(general));
    CHECK_STR(opened, "https://app.slack.com/huddle/T0LUMEN/C0GENERAL");
    // The banner while it is open, until the huddle ends.
    CHECK(!w.sh->huddleBanner()->visible());
    w.sh->open(general);
    pump();
    CHECK(w.sh->huddleBanner()->visible());
    a.updateConversation(general, [](Conversation &c) { c.huddleActive = false; });
    pump();
    CHECK(!w.sh->huddleBanner()->visible());
    CHECK(w.sh->sidebar().rowState(general).huddle == 0);
    // One I'm in never notifies; "Notify me when a huddle starts" off neither.
    const uint64_t quiet = lastNotification(nullptr);
    a.updateConversation(a.findConversation("D0MIRA"), [&](Conversation &c) {
        c.huddleActive       = true;
        c.huddleParticipants = {mira, a.me};
    });
    w.settings.notifyHuddles = false;
    a.updateConversation(a.findConversation("C0DESIGN"), [&](Conversation &c) {
        c.huddleActive       = true;
        c.huddleParticipants = {mira};
    });
    pump();
    CHECK(lastNotification(nullptr) == quiet);
}

TEST("reminders: the due notification names the place; its click opens the message") {
    TwoWorkspaces w;
    Store        &a       = w.a;
    const ConvRef general = a.findConversation("C0GENERAL");
    w.sh->open(a.findConversation("C0DESIGN"));
    pump();
    const Message &m = a.conversation(general).messages.front();
#ifdef MSGA_HAVE_MESSAGES
    const Ts target = m.ts;
#endif
    a.setSavedItem(general, m.ts, true, 1);
    a.setSavedPreview(general, m.ts, &m);
    const uint64_t before = lastNotification(nullptr);
    w.sh->notifyReminderDue(kKeyA, a, general, m.ts);
    // Posted once the author's picture is decoded (the worker's job).
    plat::TestHooks::NotificationProbe n;
    REQUIRE(until([&] { return lastNotification(nullptr) > before; }));
    const uint64_t id = lastNotification(&n);
    CHECK(n.imageSize.w == 64); // the author's picture
    CHECK_STR(n.title, "Reminder \xE2\x80\x94 #general");
    CHECK(n.body.rfind(std::string(a.user(m.user).label()) + ": ", 0) == 0);
    plat::Event e;
    e.type = plat::EventType::NotificationActivated;
    e.id   = id;
    w.sh->handleAppEvent(e);
    pump();
    CHECK(w.sh->current() == general);
#ifdef MSGA_HAVE_MESSAGES
    auto &list = *static_cast<screens::MessageList *>(w.sh->messagesView());
    CHECK(until([&] { return showsJump(list, target); }));
#endif
    // Without a preview: the stand-in sentence.
    a.setSavedItem(general, m.ts, false);
    a.setSavedItem(general, m.ts + 1, true, 1);
    w.sh->notifyReminderDue(kKeyA, a, general, m.ts + 1);
    REQUIRE(until([&] { return lastNotification(nullptr) > id; }));
    lastNotification(&n);
    CHECK_STR(n.body, "You asked to be reminded about a message.");
}

TEST("notifications: a click survives a restart (persisted, resolved by stable conv id)") {
    const std::string dir = base::test::makeTempDir("msga_notify_");
    REQUIRE(!dir.empty());
    const std::string path = file::join(dir, "notifications.json");
    TwoWorkspaces     w(path);
    Store            &a         = w.a;
    const ConvRef     general   = a.findConversation("C0GENERAL");
    const Ts          mentionTs = a.conversation(general).latest + 1000;
    const uint64_t    before    = lastNotification(nullptr);
    w.post(a, "C0GENERAL", ("ping <@" + a.user(a.me).id + ">").c_str());
    pump();
    plat::TestHooks::NotificationProbe n;
    REQUIRE(lastNotification(&n) > before);
    const uint64_t id = lastNotification(nullptr);
    // The debounced save actually lands on disk before "restarting".
    REQUIRE(until([&] {
        std::string text;
        return file::readAll(path, &text) && !text.empty();
    }));

    w.restart(path); // a fresh Shell (and window), same Stores -- loads path

    plat::Event e;
    e.type = plat::EventType::NotificationActivated;
    e.id   = id;
    w.sh->handleAppEvent(e);
    pump();
    CHECK(w.sh->current() == general);
#ifdef MSGA_HAVE_MESSAGES
    CHECK(static_cast<screens::MessageList *>(w.sh->messagesView())->flashing(mentionTs));
#endif
}

TEST("notifications: the persisted clicks keep the newest 500 of the last month") {
    const std::string dir = base::test::makeTempDir("msga_notify_");
    REQUIRE(!dir.empty());
    const std::string path = file::join(dir, "notifications.json");
    // 600 recent entries (ids 1..600) and one from 40 days ago (id 700).
    const int64_t     now  = base::nowSecs();
    std::string       text = R"({"nextId":701,"entries":[)";
    for (int id = 1; id <= 600; ++id)
        text += str::concat(
            {R"({"id":)",
             str::number(id),
             R"(,"key":"", "convId":"C0GENERAL","postedAt":)",
             str::number(now),
             "},"}
        );
    text += str::concat(
        {R"({"id":700,"key":"","convId":"C0GENERAL","postedAt":)",
         str::number(now - 40 * 86400),
         "}]}"}
    );
    REQUIRE(file::writeAtomic(path, text, 0600));
    TwoWorkspaces w(path);
    w.sh->saveState(); // written at once, pruned
    std::string    saved;
    json::Document d;
    REQUIRE(file::readAll(path, &saved) && d.parse(std::move(saved), nullptr));
    std::set<int64_t> ids;
    for (const json::Value &e : d.root()["entries"])
        ids.insert(e["id"].integer());
    CHECK(ids.size() == 500);
    CHECK(!ids.count(1) && !ids.count(100) && ids.count(101) && ids.count(600));
    CHECK(!ids.count(700)); // too old
    CHECK(d.root()["nextId"].integer() == 701);
}

TEST("sidebar: the Threads entry is bright while followed threads have unread replies") {
    TwoWorkspaces w;
    CHECK(!w.sh->sidebar().threadsUnread());
    w.a.setUnreadThreads(2);
    pump();
    CHECK(w.sh->sidebar().threadsUnread());
    w.a.setUnreadThreads(0);
    pump();
    CHECK(!w.sh->sidebar().threadsUnread());
}

TEST("workspace icon: a picture that can't be saved keeps the dialog open and says so") {
    Harness           h;
    Files             f;
    const std::string pic = f.at("icon.png");
    std::string       bytes;
    REQUIRE(file::readAll(MSGA_TEST_ASSETS "/images/blog-hero.png", &bytes));
    REQUIRE(file::writeAtomic(pic, bytes));
    bool       saved = false;
    ui::Popup *d =
        shell::showWorkspaceIconDialog(h.ctx, *h.win, h.sh->avatars(), [&](const std::string &) {
            saved = true;
        });
    pump();
    const ui::PointF mid{h.win->size().w / 2, h.win->size().h / 2};
    h.win->handle(dropEvent(*h.win, plat::EventType::DropEnter, mid, {}));
    h.win->handle(dropEvent(*h.win, plat::EventType::Drop, mid, {base::test::fileUri(pic)}));
    // The picture is checked by decoding it on the worker.
    REQUIRE(until([&] { return h.ctx.images.pending() == 0; }));
    pump();
    prim::Fn<ui::View *(ui::View *)> saveBtn = [&](ui::View *v) -> ui::View * {
        if (v->accessibleName() == "Save")
            return v;
        for (size_t i = 0; i < v->childCount(); ++i)
            if (ui::View *b = saveBtn(v->child(i)))
                return b;
        return nullptr;
    };
    auto *save = static_cast<ui::Clickable *>(saveBtn(d));
    REQUIRE(save != nullptr);
    file::remove(pic); // gone before Save: nothing to copy
    save->activate();
    model::waitBackground(); // the copy runs on a worker
    pump();
    CHECK(h.win->topPopup() == d);
    CHECK(showsText(d, "The icon could not be saved."));
    CHECK_FALSE(saved);
    d->close();
    pump();
}

TEST("quit: an app-level quit request (Cmd+Q, the Dock's Quit) quits like the tray's Quit") {
    Harness h;
    int     quits = 0;
    h.sh->onQuit  = [&] { ++quits; };
    plat::Event e;
    e.type = plat::EventType::QuitRequested;
    h.sh->handleAppEvent(e);
    CHECK(quits == 1);
}

TEST("title bar: controls take their presses, empty space drags the window") {
    if (!app().platform().hasWindows())
        return; // a single surface has no title strip ("title strip" case)
    Harness h;
    using H                   = plat::HitArea;
    shell::ConvHeader &hd     = h.sh->header();
    const ui::PointF   search = centre(hd.search());
    const auto         at = [&](ui::PointF p) { return h.sh->hitTest({double(p.x), double(p.y)}); };
#ifdef __APPLE__
    // The unified header: the conversation header is the title bar's
    // content, its title centred in the window.
    CHECK(search.y < 40);
    CHECK(at(search) == H::Client);
    CHECK(at(centre(hd.title())) == H::Caption);
    const ui::RectF t = hd.title()->windowRect();
    CHECK(std::abs(t.x + t.w / 2 - 600) < 1);
    CHECK(at({400, 20}) == H::Caption); // empty header space
    CHECK(at({600, 2}) == H::Caption);  // its edges too: AppKit resizes from its own zone
    CHECK(at({2, 20}) == H::Caption);
    CHECK(at({2, 300}) == H::Client); // AppKit's edge zone takes resize presses first
    // Settings blocks the header's actions; its backdrop still drags.
    h.sh->openSettings();
    pump();
    CHECK_FALSE(hd.search()->enabled());
    CHECK(at(search) == H::Caption);
    h.sh->settingsDialog()->close();
    pump();
    CHECK(hd.search()->enabled());
#else
    // The 22 px strip above the header: caption, but for its own buttons.
    CHECK(search.y > 22);
    CHECK(at(search) == H::Client);
    CHECK(at({400, 11}) == H::Caption);
#endif
}

// ── the app language (shell_language.cpp) ───────────────────────────────────

namespace {

void labelTexts(ui::View *v, std::string *out) {
    if (std::string name = v->accessibleName(); !name.empty())
        *out += name + "|";
    for (size_t i = 0; i < v->childCount(); ++i)
        labelTexts(v->child(i), out);
}

// The top dialog's text ("" = none), pumped until one shows.
std::string dialogText(ui::Window &w) {
    for (int i = 0; i < 200 && !w.topPopup(); ++i)
        app().pump(5);
    std::string out;
    if (ui::Popup *p = w.topPopup())
        labelTexts(p, &out);
    return out;
}

} // namespace

TEST("language: the system's is offered once, a picked one offers the restart") {
    // Both tables there already, this version's: nothing goes to the network.
    const std::string dir = base::test::makeTempDir("msga_lang_");
    for (const char *c : {"ja", "pl"}) {
        std::string bytes;
        REQUIRE(file::readAll(std::string(MSGA_SOURCE_DIR "/src/app/i18n/") + c + ".bin", &bytes));
        REQUIRE(file::writeAtomic(dir + "/" + c + ".bin", bytes));
        REQUIRE(file::writeAtomic(dir + "/" + c + ".version", "7"));
    }
    base::test::unsetEnv("LC_ALL");
    base::test::unsetEnv("LC_MESSAGES");
    base::test::unsetEnv("LANGUAGE");
    base::test::setEnv("LANG", "pl_PL.UTF-8"); // the system speaks Polish
    {
        Harness              h; // "System default", shown in English
        net::Client          client(app().platform());
        app_i18n::Downloader d(app().platform(), client, dir, 7);
        d.setBaseUrl("http://127.0.0.1:9/"); // never asked

        h.sh->setTranslations(&d);
        std::string text = dialogText(*h.win);
        CHECK(text.find("Polski is available") != std::string::npos);
        CHECK(text.find("Download and restart") != std::string::npos);
        static_cast<ui::Dialog *>(h.win->topPopup())->reject();
        pump();
        CHECK_STR(h.settings.declinedLanguage, "pl");
        // Turned down: the next start asks no more.
        h.sh->setTranslations(&d);
        pump(50);
        CHECK(h.win->topPopup() == nullptr);

        // Settings → Language → 日本語: its table is there, so the restart is
        // offered at once.
        h.settings.language = "ja";
        h.sh->applySettings();
        text = dialogText(*h.win);
        CHECK(text.find("Restart MSGA?") != std::string::npos);
        CHECK(
            text.find("MSGA switches to \xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E") != std::string::npos
        );
        static_cast<ui::Dialog *>(h.win->topPopup())->reject();
        pump();
        // …and back to English, the language shown: no restart needed.
        h.settings.language = "en";
        h.sh->applySettings();
        pump(50);
        CHECK(h.win->topPopup() == nullptr);
        h.sh->setTranslations(nullptr);
    }
    base::test::unsetEnv("LANG");
    base::test::removeTree(dir);
}
