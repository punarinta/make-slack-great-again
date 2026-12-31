// The keyboard (app/screens/shell/shortcuts.h), driven
// through plat's TestHooks key injection on the headless backend: the table
// itself, every window-scope shortcut, the composer's formatting and send
// keys, and bindings that must not exist.
#include "app/fake/fake_backend.h"
#include "base/file.h"
#include "support/test.h"
#include "base/time.h"
#include "plat/testing.h"
#include "base/utf8.h"
#include "screens/common/message_text.h"
#include "screens/settings/settings_dialog.h"
#include "screens/shell/activity_page.h"
#include "screens/shell/composer.h"
#include "screens/shell/context_menus.h"
#include "screens/shell/header.h"
#include "screens/shell/message_search.h"
#include "screens/shell/quick_switcher.h"
#include "screens/shell/shell.h"
#include "screens/shell/shortcuts.h"

#ifdef MSGA_HAVE_MESSAGES
#include "app/screens/messages/emoji_picker.h"
#include "app/screens/messages/image_cache.h"
#include "app/screens/messages/message_list.h"
#endif

#include <cstring>
#include <map>
#include <memory>
#include <set>

using namespace model;
using shell::shortcuts::Id;
using K = plat::Key;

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

plat::TestHooks &hooks() {
    return *app().platform().testHooks();
}

void pump(int n = 10) {
    for (int i = 0; i < n; ++i)
        app().pump(2);
}

// A fake backend where one DM is a Claude Code session.
struct AgentFake : fake::FakeBackend {
    using fake::FakeBackend::FakeBackend;
    bool    isAgentSession(ConvRef c) const override { return c == agent; }
    ConvRef agent = kNoConv;
};

struct Harness {
    Store     store;
    AgentFake backend{store, app().platform()};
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
    int                           closeRequests = 0;

    explicit Harness(int fontSize = 1) {
        settings.fontSize = fontSize;
        backend.setFixture(MSGA_TEST_ASSETS, base::fromLocal(2026, 9, 21, 16, 0));
        bool done = false;
        backend.connect([&](bool ok, const std::string &) { done = ok; });
        // By the clock: pump() returns early on every post from a worker
        // thread, so a count of pumps can run out before the connect.
        const int64_t end = base::monotonicMs() + 10000;
        while (!done && base::monotonicMs() < end)
            app().pump(5);
        plat::WindowDesc d;
        d.size                = {1200, 800};
        d.decorations         = plat::Decorations::Custom;
        win                   = std::make_unique<ui::Window>(d);
        win->onCloseRequested = [this] { ++closeRequests; };
        sh                    = std::make_unique<shell::Shell>(ctx, *win, settings, std::string());
        sh->open(store.findConversation("C0DESIGN"));
        pump();
    }
    ~Harness() {
        shell::shortcuts::setCtrlEnterSends(false);
        app().setUserTextScale(1); // the App outlives every case
    }
    ConvRef conv(const char *id) const { return store.findConversation(id); }

    // A key with portable modifiers (shortcuts::Ctrl = the primary key).
    void chord(uint8_t mods, K k) { chordIn(*win, mods, k); }
    void chordIn(ui::Window &w, uint8_t mods, K k) {
        const K       ctrl   = plat::primaryMod() == plat::ModSuper ? K::SuperLeft : K::ControlLeft;
        const K       held[] = {ctrl, K::AltLeft, K::ShiftLeft};
        const uint8_t bit[]  = {
            shell::shortcuts::Ctrl, shell::shortcuts::Alt, shell::shortcuts::Shift
        };
        for (int i = 0; i < 3; ++i)
            if (mods & bit[i])
                hooks().injectKey(w.native(), held[i], true);
        hooks().injectKey(w.native(), k, true);
        hooks().injectKey(w.native(), k, false);
        for (int i = 3; i-- > 0;)
            if (mods & bit[i])
                hooks().injectKey(w.native(), held[i], false);
        pump(10);
    }
    void             key(K k) { chord(0, k); }
    shell::Composer &composer() { return sh->composer(); }
    ui::TextEdit    &edit() { return sh->composer().edit(); }
};

constexpr uint8_t kCtrl = shell::shortcuts::Ctrl, kShift = shell::shortcuts::Shift,
                  kAlt = shell::shortcuts::Alt;

} // namespace

// ── The table ───────────────────────────────────────────────────────────────

TEST("shortcuts: one row per action, the help panel's rows in order") {
    using namespace shell::shortcuts;
    REQUIRE(tableSize() == size_t(Id::Count));
    for (size_t i = 0; i < size_t(Id::Count); ++i)
        CHECK(def(Id(i)).id == Id(i));
    const char *help[] = {
        "Open settings",
        "Jump to a conversation",
        "Previous channel or DM",
        "Next channel or DM",
        "Previous unread channel or DM",
        "Next unread channel or DM",
        "Threads",
        "Close right panel",
        "Save for later",
        "Ask agent",
        "Search messages",
        "Send message",
        "New line in message",
        "Edit last message",
        "Bold",
        "Italic",
        "Strikethrough",
        "Inline code",
        "Insert link",
        "Attach file",
        "Emoji picker",
        "Cancel / exit edit",
        "Undo send",
    };
    size_t n = 0;
    for (size_t i = 0; i < tableSize(); ++i)
        if (table()[i].inHelp) {
            REQUIRE(n < std::size(help));
            CHECK_STR(table()[i].label, help[n]);
            ++n;
        }
    CHECK(n == std::size(help));
}

TEST("shortcuts: no two window-scope bindings share a key") {
    using namespace shell::shortcuts;
    std::vector<Keys> seen;
    for (size_t i = 0; i < tableSize(); ++i) {
        if (table()[i].scope != Scope::Window)
            continue;
        Keys         b[2];
        const size_t n = bindings(table()[i].id, b);
        CHECK(n >= 1);
        for (size_t j = 0; j < n; ++j) {
            for (const Keys &s : seen)
                CHECK_FALSE(s.key == b[j].key && s.mods == b[j].mods);
            seen.push_back(b[j]);
        }
    }
}

TEST("shortcuts: tooltips and chips spell the keys per platform") {
    using namespace shell::shortcuts;
#ifdef __APPLE__
    CHECK_STR(
        tip("Bold", Id::Bold),
        "Bold (\xE2\x8C\x98"
        "B)"
    );
#else
    CHECK_STR(tip("Bold", Id::Bold), "Bold (Ctrl+B)");
    CHECK_STR(nativeKeys(Id::CodeBlock), "Ctrl+Alt+Shift+C");
    CHECK_STR(nativeKeys(Id::EmojiPicker), "Ctrl+Shift+\\");
    CHECK_STR(nativeKeys(Id::OpenSettings), "Ctrl+,");
    CHECK_STR(nativeKeys(Id::SearchMessages), "Ctrl+F");
    CHECK_STR(nativeKeys(Id::RemoveIdleSession), "Shift+Del");
    CHECK_STR(nativeKeys(Id::VoiceInput), "Ctrl+Shift+Space");
#endif
    CHECK_STR(nativeKeys(Id::EditLastMessage), "\xE2\x86\x91");
    CHECK_STR(nativeKeys(Id::CancelOrExitEdit), "Esc");
    CHECK_STR(nativeKeys(Id::SendMessage), "Enter");
    // The Ctrl+Enter option swaps send and newline.
    setCtrlEnterSends(true);
    const auto chips = keyChips(Id::SendMessage);
    REQUIRE(chips.size() == 2);
    CHECK_STR(chips[1], "Enter");
    CHECK_STR(keyChips(Id::NewLine)[0], "Enter");
    setCtrlEnterSends(false);
    CHECK(keyChips(Id::NewLine).size() == 2); // Shift + Enter
    // Close is the platform's own close key set, which differs per platform.
    Keys         b[2];
    const size_t n = bindings(Id::CloseFrontmost, b);
#if defined(_WIN32)
    CHECK(n == 2 && b[0].key == K::F4 && b[1].key == K::W);
#elif defined(__APPLE__)
    CHECK(n == 2 && b[0].key == K::W && b[1].key == K::F4);
#else
    CHECK(n == 1 && b[0].key == K::W && b[0].mods == Ctrl);
#endif
}

// ── Window scope ────────────────────────────────────────────────────────────

TEST("shortcuts: Ctrl+K opens the switcher once, Enter opens the pick, Ctrl+W closes it") {
    Harness h;
    REQUIRE(h.edit().focused()); // the composer holds focus
    h.chord(kCtrl, K::K);
    auto *sw = h.sh->quickSwitcher();
    REQUIRE(sw != nullptr);
    CHECK(h.win->topPopup() == sw);
    h.chord(kCtrl, K::K); // not over itself
    CHECK(h.sh->quickSwitcher() == sw);
    // Ctrl+B in its field is no formatting key.
    h.chord(kCtrl, K::B);
    CHECK_FALSE(sw->field().formatActive(ui::TextEdit::Bold));
    h.chord(0, K::E); // headless types US text for letters
    h.chord(0, K::N);
    h.chord(0, K::G);
    REQUIRE(!sw->results().empty());
    const ConvRef want = sw->results()[0];
    h.chord(kShift, K::Enter); // any modifiers
    pump();
    CHECK(h.sh->current() == want);
    CHECK(h.sh->quickSwitcher() == nullptr);

    h.chord(kCtrl, K::K);
    REQUIRE(h.sh->quickSwitcher() != nullptr);
    h.chord(kCtrl, K::W);
    pump();
    CHECK(h.sh->quickSwitcher() == nullptr);
    CHECK(h.closeRequests == 0); // the dialog went, not the window
}

TEST("switcher: after the wheel scrolls its results, Down still moves the pick") {
    Harness h;
    h.chord(kCtrl, K::K);
    auto *sw = h.sh->quickSwitcher();
    REQUIRE(sw != nullptr);
    pump();
    REQUIRE(sw->results().size() > 2);
    const ui::RectF  r  = sw->windowRect();
    const ui::PointF at = {r.x + r.w / 2, r.y + r.h / 2};
    ui::View        *v  = h.win->viewAt(at);
    while (v && v->role() != ui::Role::List)
        v = v->parent();
    REQUIRE(v != nullptr);
    auto &list = *static_cast<ui::ScrollArea *>(v);
    REQUIRE(list.canScroll());
    hooks().injectPointerMove(h.win->native(), {at.x, at.y});
    hooks().injectScroll(h.win->native(), 0, 1);
    for (int i = 0; i < 100 && list.scrollOffset() < 4; ++i)
        app().pump(8);
    list.stopScrolling();
    REQUIRE(list.scrollOffset() >= 4);
    REQUIRE(sw->field().focused());
    h.key(K::Down);
    const ConvRef want = sw->results()[1];
    h.key(K::Enter);
    pump();
    CHECK(h.sh->current() == want);
}

TEST("shortcuts: Settings in a window of its own leaves the main one in use") {
    Harness h;
    h.sh->settingsInWindow = true;
    h.chord(kCtrl, K::Comma);
    settings::SettingsDialog *d = h.sh->settingsDialog();
    REQUIRE(d != nullptr);
    ui::Window *sw = h.sh->settingsWindow();
    REQUIRE(sw != nullptr);
    CHECK(sw != h.win.get());
    CHECK(sw->topPopup() == d);
    CHECK(h.win->topPopup() == nullptr); // nothing over the main window
    // The panel is the whole window: no backdrop, no margin.
    const ui::SizeF size = settings::SettingsDialog::panelSize();
    CHECK(sw->size().w == size.w);
    CHECK(sw->size().h == size.h);
    CHECK(d->panel()->frame().x == 0);
    CHECK(d->panel()->frame().y == 0);
    CHECK(d->panel()->frame().w == size.w);
    CHECK(d->panel()->frame().h == size.h);
    h.chord(kCtrl, K::Comma); // already open: the same one
    CHECK(h.sh->settingsDialog() == d);
    CHECK(h.sh->settingsWindow() == sw);

    // The main window's Ctrl+W closes the main window, not Settings.
    h.chord(kCtrl, K::W);
    CHECK(h.closeRequests == 1);
    CHECK(h.sh->settingsDialog() == d);
    // Settings' own Ctrl+W closes it, and its window goes too.
    h.chordIn(*sw, kCtrl, K::W);
    pump();
    CHECK(h.sh->settingsDialog() == nullptr);
    CHECK(h.sh->settingsWindow() == nullptr);

    // Its close button and Escape do the same.
    h.chord(kCtrl, K::Comma);
    REQUIRE(h.sh->settingsWindow() != nullptr);
    h.sh->settingsWindow()->onCloseRequested();
    pump();
    CHECK(h.sh->settingsDialog() == nullptr);
    CHECK(h.sh->settingsWindow() == nullptr);
    h.chord(kCtrl, K::Comma);
    REQUIRE(h.sh->settingsWindow() != nullptr);
    h.chordIn(*h.sh->settingsWindow(), 0, K::Escape);
    pump();
    CHECK(h.sh->settingsDialog() == nullptr);
    CHECK(h.sh->settingsWindow() == nullptr);

    // Closing the shell with Settings open takes its window along.
    h.chord(kCtrl, K::Comma);
    REQUIRE(h.sh->settingsWindow() != nullptr);
    h.sh.reset();
    pump();
}

TEST("shortcuts: Ctrl+, opens Settings, Ctrl+W closes it, then the window") {
    Harness h;
    h.chord(kCtrl, K::Comma);
    REQUIRE(h.sh->settingsDialog() != nullptr);
    h.chord(kCtrl, K::Comma); // already open: nothing new
    h.chord(kCtrl, K::W);
    pump();
    CHECK(h.sh->settingsDialog() == nullptr);
    CHECK(h.closeRequests == 0);
    h.chord(kCtrl, K::W);
    CHECK(h.closeRequests == 1); // nothing open: the window's close (hide to tray)
}

TEST("shortcuts: Ctrl+F toggles the message search over the chat, the composer left alone") {
    Harness h;
    h.edit().insertText("draft");
    h.chord(kCtrl, K::F);
    shell::MessageSearch *s = h.sh->messageSearch();
    REQUIRE(s != nullptr);
    CHECK(s->shown());
    CHECK(h.win->topPopup() == nullptr); // an overlay in the window, not a popup
    CHECK(s->field().focused());
    CHECK_STR(h.edit().text(), "draft");
    CHECK(h.closeRequests == 0);
    CHECK_FALSE(s->list()->visible()); // no results before a search
    h.chord(kCtrl, K::F);              // Ctrl+F again hides it at once
    CHECK_FALSE(s->visible());
    CHECK(h.edit().focused());
    // The header's search button is the same toggle.
    h.sh->header().search()->onClick();
    pump();
    CHECK(s->shown());
    h.sh->header().search()->onClick();
    CHECK_FALSE(s->visible());
}

TEST("search: Enter searches, the arrows pick a result, Enter opens it and closes; Esc fades out") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN"), mira = h.conv("D0MIRA");
    h.sh->open(mira);
    pump();
    h.chord(kCtrl, K::F);
    shell::MessageSearch *s = h.sh->messageSearch();
    REQUIRE(s->shown());
    // The search opens scoped to the DM; this test's hit lives in the channel.
    s->setOnlyHere(false);
    s->field().setText("  proposal b ");
    h.key(K::Enter);
    CHECK(s->list()->visible());
    // The key's pump may already have brought the results ("Searching…" is
    // checked below, straight after a direct runSearch).
    for (int i = 0; i < 1000 && s->statusText() == "Searching\xE2\x80\xA6"; ++i)
        pump(5);
    REQUIRE(!s->results().empty());
    CHECK(s->results()[0].conv == design);
    CHECK(s->selected() == -1);
    h.key(K::Up); // from nothing selected, Up takes the last one
    CHECK(s->selected() == int(s->results().size()) - 1);
    h.key(K::Down); // clamped, not wrapping
    CHECK(s->selected() == int(s->results().size()) - 1);
    for (size_t i = 0; i < s->results().size(); ++i)
        h.key(K::Up);
    CHECK(s->selected() == 0);
    h.key(K::Enter);
    CHECK(h.sh->current() == design);
    CHECK_FALSE(s->visible()); // opening another conversation hides it
    // Nothing matches: the status line.
    h.chord(kCtrl, K::F);
    REQUIRE(s->shown());
    CHECK_STR(s->field().text(), "  proposal b ");    // kept, and selected
    CHECK(s->scopeConv() == design && s->onlyHere()); // another chat: scoped to it afresh
    CHECK(s->selected() == -1); // the pick belonged to the other scope's results
    s->runSearch("no such words anywhere");
    CHECK_STR(s->statusText(), "Searching\xE2\x80\xA6"); // until the backend answers
    for (int i = 0; i < 1000 && s->statusText() == "Searching\xE2\x80\xA6"; ++i)
        pump(5);
    CHECK_STR(s->statusText(), "No results found.");
    CHECK(s->results().empty());
    h.key(K::Escape);
    CHECK_FALSE(s->shown()); // fading out
    for (int i = 0; i < 1000 && s->visible(); ++i)
        pump(5);
    CHECK_FALSE(s->visible());
    CHECK(h.edit().focused());
}

TEST("search: wheel, touchpad and paging keep arrows and Enter on the exact result") {
    Harness              h;
    const ConvRef        conv   = h.conv("C0DESIGN");
    const Ts             latest = h.store.conversation(conv).messages.back().ts;
    const std::string    query  = "scrollable search fixture";
    std::vector<Message> history;
    for (int i = 1; i <= 135; ++i) {
        Message m;
        m.ts   = latest + i * 1000000;
        m.user = h.store.me;
        m.text = i <= 80 ? query + " " + std::to_string(i) : "More recent channel history";
        history.push_back(std::move(m));
    }
    h.store.addPage(conv, std::move(history));
    h.chord(kCtrl, K::F);
    auto &search = *h.sh->messageSearch();
    auto &list   = *static_cast<ui::ScrollView *>(search.list());
    REQUIRE(search.field().focused());
    search.field().setText(query);
    h.key(K::Enter);
    const auto waitFor = [](auto condition) {
        const int64_t end = base::monotonicMs() + 2500;
        while (!condition() && base::monotonicMs() < end)
            app().pump(8);
        return condition();
    };
    REQUIRE(waitFor([&] { return search.results().size() == 80 && list.canScroll(); }));
    h.key(K::Down);
    REQUIRE(search.selected() == 0);
    const ui::RectF area = list.windowRect();
    hooks().injectPointerMove(h.win->native(), {area.x + area.w / 2, area.y + 50});
    hooks().injectScroll(h.win->native(), 0, 1);
    REQUIRE(waitFor([&] { return list.scrollOffset() > 4; }));
    list.stopScrolling();
    h.key(K::Down);
    REQUIRE(search.selected() == 1);
    REQUIRE(search.field().focused());

    list.scrollTo(0);
    using Phase = plat::ScrollPhase;
    hooks().injectPhasedScroll(h.win->native(), 0, 0, Phase::Begin);
    hooks().injectPhasedScroll(h.win->native(), 0, 42, Phase::Update);
    hooks().injectPhasedScroll(h.win->native(), 0, 0, Phase::End);
    REQUIRE(waitFor([&] { return list.scrollOffset() > 4; }));
    list.stopScrolling();
    h.key(K::Down);
    REQUIRE(search.selected() == 2);

    list.scrollTo(0);
    h.key(K::PageDown);
    REQUIRE(waitFor([&] { return list.scrollOffset() > 50; }));
    list.stopScrolling();
    const float paged = list.scrollOffset();
    h.key(K::PageUp);
    REQUIRE(waitFor([&] { return list.scrollOffset() < paged - 30; }));
    list.stopScrolling();
    CHECK(search.selected() == 2);

    search.field().setSelection(2, 2);
    h.key(K::End);
    CHECK(search.field().caret() == query.size());
    h.key(K::Home);
    CHECK(search.field().caret() == 0);
#ifdef MSGA_HAVE_MESSAGES
    const Ts   selected      = search.results()[2].ts;
    auto      &messages      = *static_cast<screens::MessageList *>(h.sh->messagesView());
    const auto messageInView = [&] {
        for (int i = messages.list().firstVisible(); i >= 0 && i <= messages.list().lastVisible();
             ++i)
            if (size_t(i) < messages.items().size() && messages.items()[size_t(i)].ts == selected)
                return true;
        return false;
    };
    CHECK_FALSE(messageInView());
#endif
    h.key(K::Enter);
    REQUIRE(!search.shown());
    CHECK(h.sh->current() == conv);
#ifdef MSGA_HAVE_MESSAGES
    REQUIRE(waitFor([&] { return messages.flashing(selected) && messageInView(); }));
#endif
}

TEST("search: a user resolving later renames the rows in place; the pick stays") {
    Harness h;
    h.chord(kCtrl, K::F);
    shell::MessageSearch *s = h.sh->messageSearch();
    REQUIRE(s->shown());
    s->runSearch("proposal b");
    for (int i = 0; i < 1000 && s->statusText() == "Searching\xE2\x80\xA6"; ++i)
        pump(5);
    REQUIRE(!s->results().empty());
    h.key(K::Up);
    const int sel = s->selected();
    REQUIRE(sel >= 0);
    h.store.usersChanged();
    h.store.usersChanged(); // a burst: one pass over the rows
    pump();
    CHECK(s->selected() == sel);
    CHECK(s->results().size() > 0);
}

TEST("search: editing the query drops the old results and pick; Enter searches the new text") {
    Harness h;
    h.chord(kCtrl, K::F);
    shell::MessageSearch *s = h.sh->messageSearch();
    REQUIRE(s->shown());
    s->runSearch("proposal b");
    for (int i = 0; i < 1000 && s->statusText() == "Searching\xE2\x80\xA6"; ++i)
        pump(5);
    REQUIRE(!s->results().empty());
    CHECK_STR(s->query(), "proposal b");
    h.key(K::Down);
    REQUIRE(s->selected() == 0);
    s->field().setText("no such words anywhere"); // fires onChange, like typing
    CHECK(s->selected() == -1);                   // the pick belonged to the old query
    CHECK(s->results().empty());
    CHECK_STR(s->query(), "");
    CHECK_STR(s->statusText(), "Searching\xE2\x80\xA6");
    CHECK(s->list()->visible());
    h.key(K::Enter); // searches the new text at once; never opens the stale pick
    for (int i = 0; i < 1000 && s->statusText() == "Searching\xE2\x80\xA6"; ++i)
        pump(5);
    CHECK_STR(s->query(), "no such words anywhere");
    CHECK_STR(s->statusText(), "No results found.");
    CHECK(s->shown()); // still open: nothing was activated
}

TEST("search: typing live-searches after a pause; clearing the field hides the results") {
    Harness h;
    h.chord(kCtrl, K::F);
    shell::MessageSearch *s = h.sh->messageSearch();
    REQUIRE(s->shown());
    const auto waitFor = [](auto condition) {
        const int64_t end = base::monotonicMs() + 2500;
        while (!condition() && base::monotonicMs() < end)
            app().pump(8);
        return condition();
    };
    s->field().setText("proposal b"); // no Enter: the debounce must search it
    CHECK_STR(s->statusText(), "Searching\xE2\x80\xA6");
    REQUIRE(waitFor([&] { return !s->results().empty(); }));
    CHECK_STR(s->query(), "proposal b");
    CHECK(s->selected() == -1);
    h.key(K::Down);
    REQUIRE(s->selected() == 0);
    s->field().clear();
    CHECK(s->results().empty());
    CHECK(s->selected() == -1);
    CHECK_STR(s->query(), "");
    CHECK_FALSE(s->list()->visible());
}

TEST("search: closing before the pause ends; reopening searches the typed text") {
    Harness h;
    h.chord(kCtrl, K::F);
    shell::MessageSearch *s = h.sh->messageSearch();
    REQUIRE(s->shown());
    s->field().setText("proposal b");
    s->hideNow(); // the pending live search goes with it
    h.chord(kCtrl, K::F);
    REQUIRE(s->shown());
    for (int i = 0; i < 1000 && s->results().empty(); ++i)
        pump(5);
    CHECK(!s->results().empty()); // not stuck on "Searching…"
    CHECK_STR(s->query(), "proposal b");
}

TEST("search: a result's labels") {
    Harness             h;
    const model::Store &st = h.store;
    CHECK_STR(shell::searchConvLabel(st, h.conv("C0DESIGN")), "#design");
    CHECK_STR(shell::searchConvLabel(st, h.conv("D0MIRA")), st.displayName(h.conv("D0MIRA")));
    CHECK_STR(shell::searchConvLabel(st, model::kNoConv), "Unknown channel");
    const std::string mira(st.user(st.findUser("U0MIRA")).label());
    CHECK_STR(
        shell::searchPreview(st, "ping <@U0MIRA>\nand <@U9NOBODY> *now*"),
        "ping @" + mira + " and @U9NOBODY now"
    );
    CHECK(utf8::countCodePoints(shell::searchPreview(st, std::string(300, 'x'))) == 120);
}

TEST("search: previews and notifications resolve mentions the same way") {
    model::Store st;
    model::User  u;
    u.id = "U0ANNA001", u.name = "anna";
    st.addUser(std::move(u));
    model::Conversation c;
    c.id = "C0GEN0001", c.name = "general", c.kind = model::ConvKind::Channel;
    st.addConversation(std::move(c));
    st.setChannelName("C0OTHER01", "elsewhere");
    st.setUsergroups({{"S0DEV0001", "devs", "Developers", {}}});
    const std::string text = "<@U0ANNA001> in <#C0GEN0001> and <#C0OTHER01>, <!subteam^S0DEV0001> "
                             ":smile: <@U9NOBODY9> <#C9NOWHERE>";
    const std::string want = "@anna in #general and #elsewhere, @devs \xF0\x9F\x98\x84 ";
    const std::string got  = screens::plainText(st, text);
    CHECK(got.rfind(want, 0) == 0);
    // Unknown ones keep the parser's text.
    CHECK(got.find("U9NOBODY9") != std::string::npos);
    CHECK(got.find("C9NOWHERE") != std::string::npos);
    // The search preview is the same text, newlines as spaces.
    CHECK_STR(shell::searchPreview(st, "<#C0GEN0001>\n:smile:"), "#general \xF0\x9F\x98\x84");
}

TEST("search: firstLink finds a URL or a message permalink") {
    CHECK_STR(screens::firstLink("no links here"), "");
    CHECK_STR(
        screens::firstLink("see <https://example.com/a|this> and https://b.example"),
        "https://example.com/a"
    );
    // A permalink to another message is a link too.
    const std::string pl =
        screens::firstLink("look: https://acme.slack.com/archives/C0GEN0001/p1700000000000100");
    CHECK(pl.rfind("https://acme.slack.com/archives/C0GEN0001/p1700000000000100", 0) == 0);
    CHECK_STR(screens::fileUrl("https://x.example/f"), "https://x.example/f");
    CHECK(screens::fileUrl("/tmp/a b.txt").rfind("file://", 0) == 0);
}

TEST("shortcuts: Alt+Left/Right and Back/Forward walk the conversations opened") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN"), eng = h.conv("C0ENG"), gen = h.conv("C0GENERAL");
    h.sh->open(eng);
    h.sh->open(gen);
#ifdef __APPLE__
    // Option+arrows move by word, as in any Mac text field: from outside the
    // composer,
    // which every open focuses again.
    const auto alt = [&](K k) {
        h.win->setFocus(nullptr);
        h.chord(kAlt, k);
    };
#else
    REQUIRE(h.edit().focused()); // from the composer: TextEdit leaves Alt+arrows alone
    const auto alt = [&](K k) { h.chord(kAlt, k); };
#endif
    alt(K::Left);
    CHECK(h.sh->current() == eng);
    alt(K::Left);
    CHECK(h.sh->current() == design);
    alt(K::Left); // nothing further back
    CHECK(h.sh->current() == design);
    alt(K::Right);
    CHECK(h.sh->current() == eng);
    h.key(K::Forward);
    CHECK(h.sh->current() == gen);
    h.key(K::Back);
    CHECK(h.sh->current() == eng);
    // A direct open discards the forward stack (editor undo/redo).
    const ConvRef dm = h.conv("D0MIRA");
    h.sh->open(dm);
    alt(K::Right);
    CHECK(h.sh->current() == dm);
    alt(K::Left);
    CHECK(h.sh->current() == eng);
    // Threads are not entries: opening one in the same conversation adds none.
    const Ts root = h.backend.findTs(design, "Proposal B");
    REQUIRE(root != 0);
    h.sh->openThread(design, root);
    h.sh->closeThread();
    alt(K::Left);
    CHECK(h.sh->current() == eng);
}

TEST("shortcuts: Alt+Up/Down walk the sidebar, with Shift its unread rows") {
    Harness h;
    pump();
    const std::vector<ConvRef> order = h.sh->sidebar().order();
    REQUIRE(order.size() >= 3);
    // From the composer: it doesn't keep Alt+Up/Down for itself.
    h.sh->open(order[1]);
    REQUIRE(h.edit().focused());
    h.chord(kAlt, K::Down);
    CHECK(h.sh->current() == order[2]);
    h.chord(kAlt, K::Up);
    h.chord(kAlt, K::Up);
    CHECK(h.sh->current() == order[0]);
    h.chord(kAlt, K::Up); // the top: it stays
    CHECK(h.sh->current() == order[0]);
    h.sh->open(order.back());
    h.chord(kAlt, K::Down); // the bottom: it stays
    CHECK(h.sh->current() == order.back());

    // With Shift: the next row painted unread, round the end; the read ones skipped.
    const auto unreadRow = [&](ConvRef c) {
        const shell::Sidebar::RowState r = h.sh->sidebar().rowState(c);
        return r.bold || r.badge > 0;
    };
    h.sh->open(order[0]);
    pump();
    std::vector<ConvRef> unread;
    for (ConvRef c : h.sh->sidebar().order())
        if (c != order[0] && unreadRow(c))
            unread.push_back(c);
    REQUIRE(unread.size() >= 2);
    h.chord(kAlt | kShift, K::Down);
    CHECK(h.sh->current() == unread[0]);
    h.sh->open(order[0]);
    pump();
    h.chord(kAlt | kShift, K::Up); // round the top to the last unread
    CHECK(h.sh->current() == unread.back());

    // A menu or dialog keeps its arrows.
    h.sh->open(order[1]);
    h.sh->menus().showChat(order[1], {100, 100});
    pump();
    REQUIRE(h.win->topPopup() != nullptr);
    h.chord(kAlt, K::Down);
    CHECK(h.sh->current() == order[1]);
}

TEST("shortcuts: Tab goes from pane to pane, Up/Down through the sidebar's rows") {
    Harness h;
    pump();
    const std::vector<ConvRef> order = h.sh->sidebar().order();
    REQUIRE(order.size() >= 3);
    h.sh->open(order[1]);
    pump();
    REQUIRE(h.edit().focused());
    const auto in = [&](const ui::View *v) { return v->isAncestorOf(h.win->focusView()); };
    h.chord(0, K::Tab); // no thread open: round to the sidebar
    CHECK(h.win->focusView() == h.sh->sidebar().rowView(order[1]));
    h.chord(0, K::Down);
    if (h.win->focusView() != h.sh->sidebar().rowView(order[2]))
        h.chord(0, K::Down); // past its section's header
    CHECK(h.win->focusView() == h.sh->sidebar().rowView(order[2]));
    CHECK(h.sh->current() == order[1]); // moved over, not opened
    h.chord(0, K::Enter);
    CHECK(h.sh->current() == order[2]);
    h.sh->sidebar().focusSelected();
    h.chord(0, K::Tab);
    CHECK(in(h.sh->messagesView()));
    h.chord(0, K::Tab);
    CHECK(h.edit().focused());
    h.chord(kShift, K::Tab);
    CHECK(in(h.sh->messagesView()));
    h.chord(kShift, K::Tab);
    CHECK(in(&h.sh->sidebar()));
    // Esc hides the ring, from a pane or in the composer itself.
    CHECK(h.win->focusVisible());
    h.chord(0, K::Escape);
    CHECK(h.edit().focused());
    CHECK_FALSE(h.win->focusVisible());
    h.chord(kShift, K::Tab);
    h.chord(0, K::Tab);
    CHECK(h.edit().focused() && h.win->focusVisible());
    h.chord(0, K::Escape);
    CHECK(h.edit().focused() && !h.win->focusVisible());
}

// The panes Tab stopped at, one letter each: s(idebar), m(essages), c(omposer),
// t(hread), r(eply: the thread's composer), - (elsewhere).
static std::string tabStops(Harness &h, int n, uint8_t mods = 0) {
    std::string out;
    for (int i = 0; i < n; ++i) {
        h.chord(mods, K::Tab);
        const ui::View *f  = h.win->focusView();
        const auto      in = [&](const ui::View *v) { return f && v->isAncestorOf(f); };
        out += !f                                                 ? '-'
               : in(&h.sh->sidebar())                             ? 's'
               : in(h.sh->messagesView())                         ? 'm'
               : in(&h.composer())                                ? 'c'
               : h.sh->threadOpen() && in(h.sh->threadComposer()) ? 'r'
               : h.sh->threadPanel() && in(h.sh->threadPanel())   ? 't'
                                                                  : '-';
    }
    return out;
}

TEST("shortcuts: Tab passes a composer that takes no typing") {
    Harness       h;
    const ConvRef conv = h.sh->current();
    h.sh->openThread(conv, h.store.conversation(conv).messages.front().ts);
    h.sh->setWorkspaceNeedsSignIn(true); // "Reconnect to send messages"
    pump();
    CHECK_STR(tabStops(h, 4), "smts");
    CHECK_STR(tabStops(h, 3, kShift), "tms");
    h.sh->setWorkspaceNeedsSignIn(false);
    CHECK_STR(tabStops(h, 5), "mctrs");
}

TEST(
    "shortcuts: Tab reaches \"Send a message\" where featured workflows stand in for the composer"
) {
    Harness       h;
    const ConvRef rel = h.conv("C0RELEASES");
    h.store.updateConversation(rel, [](Conversation &c) {
        c.featuredWorkflows = {{"Ft0SHIP", "Ship a release", {}}};
    });
    h.sh->open(rel);
    pump();
    REQUIRE(h.composer().workflowBarShown());
    CHECK_STR(tabStops(h, 4), "smcs");
    h.chord(kShift, K::Tab);
    h.key(K::Enter);
    CHECK_FALSE(h.composer().workflowBarShown());
    CHECK(h.edit().focused());
}

TEST("shortcuts: Tab goes round a thread that covers the messages") {
    if (!app().platform().hasWindows())
        return; // it resizes the window: a single surface keeps the size the OS gives
    Harness       h;
    const ConvRef conv = h.sh->current();
    h.win->native().setSize({640, 600});
    h.sh->openThread(conv, h.store.conversation(conv).messages.front().ts);
    pump();
    h.sh->threadComposer()->edit().focus();
    CHECK_STR(tabStops(h, 4), "strs");
}

TEST("shortcuts: Tab stays in the open search, and Esc never goes behind it") {
    Harness h;
    h.chord(kCtrl, K::F);
    REQUIRE(h.sh->messageSearch()->field().focused());
    h.key(K::Tab);
    CHECK(h.sh->messageSearch()->isAncestorOf(h.win->focusView()));
    h.sh->sidebar().focusSelected();
    h.key(K::Escape);
    CHECK(h.sh->messageSearch()->field().focused());
}

TEST("shortcuts: Tab goes from pane to pane while \"Undo\" is offered") {
    Harness h;
    h.edit().insertText("hello");
    h.key(K::Enter);
    REQUIRE(h.win->topPopup());
    CHECK_STR(tabStops(h, 3), "smc");
}

TEST("shortcuts: Tab to the sidebar shows the open conversation's row, or its folded section") {
    Harness                    h;
    shell::Sidebar            &sb    = h.sh->sidebar();
    const std::vector<ConvRef> order = sb.order();
    app().setUserTextScale(1.6f); // more rows than fit
    h.sh->open(order.back());
    h.win->native().setSize({1200, 600});
    pump();
    const ui::View *row    = sb.rowView(order.back());
    auto           *scroll = static_cast<ui::ScrollView *>(row->parent()->parent());
    scroll->scrollTo(0);
    pump();
    const auto onScreen = [&](const ui::View *v) {
        const ui::RectF r = v->windowRect(), s = scroll->windowRect();
        return r.y >= s.y && r.y + r.h <= s.y + s.h;
    };
    REQUIRE(!onScreen(row));
    h.key(K::Tab);
    CHECK(h.win->focusView() == row);
    CHECK(onScreen(row));
    // Its section folded: the header, where Enter opens it again.
    while (h.win->focusView()->role() == ui::Role::ListItem)
        h.key(K::Up);
    const ui::View *header = h.win->focusView();
    h.key(K::Enter);
    REQUIRE(!row->visible());
    h.edit().focus();
    h.key(K::Tab);
    CHECK(h.win->focusView() == header);
    h.key(K::Enter);
    CHECK(row->visible());
}

TEST("shortcuts: a click in the composer takes all of its focus ring away") {
    Harness h;
    h.key(K::Tab);
    h.chord(kShift, K::Tab);
    REQUIRE(h.edit().focused() && h.win->focusVisible());
    const ui::View *box = &h.edit();
    while (box->parent() != &h.composer())
        box = box->parent();
    const auto ring = [&] {
        const ui::RectF r  = box->windowRect();
        uint32_t        px = 0;
        CHECK(hooks().readPixel(h.win->native(), int(r.x + r.w / 2), int(r.y) + 1, &px));
        return px == ui::color(ui::C::FocusRing);
    };
    CHECK(ring());
    const ui::RectF e = h.edit().windowRect();
    hooks().injectPointerMove(h.win->native(), {e.x + 5, e.y + 5});
    hooks().injectButton(h.win->native(), plat::Button::Left, true);
    hooks().injectButton(h.win->native(), plat::Button::Left, false);
    pump();
    REQUIRE(h.edit().focused() && !h.win->focusVisible());
    CHECK(!ring());
}

TEST("shortcuts: Ctrl+Shift+T opens the Threads page where there is one") {
    Harness h;
    pump();
    const bool has = h.backend.capabilities().threadsView;
    // Not under a dialog: it covers the window the page would open in.
    h.chord(kCtrl, K::K);
    REQUIRE(h.sh->quickSwitcher() != nullptr);
    h.chord(kCtrl | kShift, K::T);
    CHECK(!h.sh->pageOpen(shell::Shell::Page::Threads));
    h.chord(0, K::Escape);
    pump();
    REQUIRE(h.sh->quickSwitcher() == nullptr);
    h.chord(kCtrl | kShift, K::T);
    CHECK(h.sh->pageOpen(shell::Shell::Page::Threads) == has);
    if (!has)
        return;
    // From the page, Alt+Down starts at the top of the sidebar.
    const std::vector<ConvRef> order = h.sh->sidebar().order();
    REQUIRE(!order.empty());
    h.chord(kAlt, K::Down);
    CHECK(h.sh->current() == order[0]);
}

#ifdef MSGA_HAVE_MESSAGES
namespace {
// Enough messages in the open conversation for its list to scroll.
void fillHistory(Harness &h, const char *text) {
    const ConvRef        conv  = h.sh->current();
    const Ts             start = h.store.conversation(conv).messages.back().ts;
    std::vector<Message> history;
    for (int i = 1; i <= 80; ++i) {
        Message m;
        m.ts   = start + i * 1000000;
        m.user = h.store.me;
        m.text = text;
        history.push_back(std::move(m));
    }
    h.store.addPage(conv, std::move(history));
    pump();
}
} // namespace

TEST("shortcuts: PageUp/PageDown in the composer scroll the first conversation") {
    Harness              h;
    const ConvRef        conv  = h.sh->current();
    auto                &list  = static_cast<screens::MessageList *>(h.sh->messagesView())->list();
    const Ts             start = h.store.conversation(conv).messages.back().ts;
    std::vector<Message> history;
    for (int i = 1; i <= 80; ++i) {
        Message m;
        m.ts   = start + i * 1000000;
        m.user = h.store.me;
        m.text = "Startup scrolling fixture";
        history.push_back(std::move(m));
    }
    h.store.addPage(conv, std::move(history));
    pump();
    REQUIRE(h.edit().focused());
    REQUIRE(list.canScroll());
    REQUIRE(list.atEnd());
    h.key(K::PageUp);
    CHECK(!list.atEnd());
    CHECK(h.edit().focused());
    for (int i = 0; i < 20 && !list.atEnd(); ++i)
        h.key(K::PageDown);
    CHECK(list.atEnd());
    h.key(K::H);
    CHECK(h.edit().focused());
    CHECK_STR(h.edit().text(), "h");
}

TEST("shortcuts: Home/End in an empty composer move the messages, which take the focus") {
    Harness              h;
    const ConvRef        conv  = h.sh->current();
    auto                &list  = static_cast<screens::MessageList *>(h.sh->messagesView())->list();
    const Ts             start = h.store.conversation(conv).messages.back().ts;
    std::vector<Message> history;
    for (int i = 1; i <= 80; ++i) {
        Message m;
        m.ts   = start + i * 1000000;
        m.user = h.store.me;
        m.text = "Home and End fixture";
        history.push_back(std::move(m));
    }
    h.store.addPage(conv, std::move(history));
    pump();
    REQUIRE(h.edit().focused());
    REQUIRE(list.atEnd());
    h.key(K::Home);
    CHECK(!list.atEnd());
    CHECK(list.scrollOffset() < list.height());
    CHECK(list.focused());
    CHECK(h.win->focusVisible()); // a key moved it there
    CHECK(!h.edit().focused());
    h.key(K::End); // the list's own now
    CHECK(list.atEnd());
    CHECK(list.focused());
    // Typing goes on in the composer, where Home and End are the caret's again.
    h.key(K::H);
    CHECK(h.edit().focused());
    CHECK_STR(h.edit().text(), "h");
    h.key(K::Home);
    CHECK(h.edit().focused());
    CHECK(h.edit().caret() == 0);
    CHECK(list.atEnd());
}

TEST("shortcuts: Home with a file attached or a message being edited leaves the composer focused") {
    Harness h;
    fillHistory(h, "Attached fixture");
    auto &c    = h.composer();
    auto &list = static_cast<screens::MessageList *>(h.sh->messagesView())->list();
    REQUIRE(list.atEnd());
    // Enter has to send the file: it stays the composer's.
    REQUIRE(c.addAttachments({MSGA_TEST_ASSETS "/images/blog-hero.png"}) == 1);
    h.key(K::Home);
    CHECK(!list.atEnd());
    CHECK(h.edit().focused());
    c.removeAttachment(0);
    h.key(K::End);
    CHECK(list.focused());
    // So has Escape to end the edit.
    h.edit().focus();
    c.beginEdit(h.store.conversation(h.sh->current()).messages.back().ts);
    h.edit().setText("");
    REQUIRE(c.editing() != 0);
    h.key(K::Home);
    CHECK(h.edit().focused());
    h.key(K::Escape);
    CHECK(c.editing() == 0);
}

TEST("shortcuts: a paste after Home goes to the composer, like typing") {
    Harness h;
    fillHistory(h, "Paste fixture");
    auto &list = static_cast<screens::MessageList *>(h.sh->messagesView())->list();
    h.key(K::Home);
    REQUIRE(list.focused());
    app().platform().setClipboardText("pasted");
    h.chord(kCtrl, K::V);
    CHECK(h.edit().focused());
    for (int i = 0; i < 100 && h.edit().text().empty(); ++i)
        pump(10);
    CHECK_STR(h.edit().text(), "pasted");
}

TEST("shortcuts: Home in an empty composer moves the pane the wheel was used over, like PageUp") {
    Harness h;
    fillHistory(h, "Wheel fixture");
    const ConvRef conv = h.sh->current();
    auto         &list = static_cast<screens::MessageList *>(h.sh->messagesView())->list();
    h.sh->openThread(conv, h.store.conversation(conv).messages.front().ts);
    pump();
    auto &reply = h.sh->threadComposer()->edit();
    reply.focus();
    list.scrollToBottom();
    pump();
    const ui::RectF r   = list.windowRect();
    const float     end = list.scrollOffset();
    hooks().injectPointerMove(h.win->native(), {r.x + r.w / 2, r.y + 20});
    hooks().injectScroll(h.win->native(), 0, -1);
    for (int i = 0; i < 100 && list.scrollOffset() > end - 4; ++i)
        app().pump(8);
    list.stopScrolling();
    REQUIRE(reply.focused());
    h.key(K::PageUp);
    list.stopScrolling();
    const float paged = list.scrollOffset();
    REQUIRE(paged < end);
    h.key(K::Home);
    CHECK(list.scrollOffset() < std::min(paged, 1.f));
    // Typing there would go to the channel: the reply keeps the focus.
    CHECK(reply.focused());
}
#endif

TEST("shortcuts: Activity scrolls on opening and after wheel focus without a click") {
    Harness              h;
    const ConvRef        conv    = h.sh->current();
    const Ts             start   = h.store.conversation(conv).messages.back().ts;
    const std::string    mention = "<@" + h.store.user(h.store.me).id + "> Activity fixture";
    std::vector<Message> activity;
    for (int i = 1; i <= 60; ++i) {
        Message m;
        m.ts   = start + i * 1000000;
        m.user = h.store.me == 0 ? 1 : 0;
        m.text = mention;
        activity.push_back(std::move(m));
    }
    h.store.addPage(conv, std::move(activity));
    h.sh->showPage(shell::Shell::Page::Activity);
    auto &page = *h.sh->activityPage();
    for (int i = 0; i < 200 && !page.scroll().canScroll(); ++i)
        app().pump(5);
    auto &scroll = page.scroll();
    REQUIRE(scroll.canScroll());
    REQUIRE(scroll.focused());
    h.key(K::PageDown);
    CHECK(scroll.scrollOffset() > 0);
    h.key(K::Home);
    CHECK(scroll.scrollOffset() == 0);

    h.sh->sidebar().focus();
    const ui::RectF rect = scroll.windowRect();
    hooks().injectPointerMove(h.win->native(), {rect.x + rect.w / 2, rect.y + 40});
    hooks().injectScroll(h.win->native(), 0, 1);
    pump();
    REQUIRE(scroll.focused());
    h.key(K::End);
    CHECK(scroll.atEnd());
    h.key(K::Up);
    CHECK(!scroll.atEnd());
}

#ifdef MSGA_HAVE_MESSAGES
TEST("composer: after the wheel scrolls the timeline, Down still moves the @ pick") {
    Harness              h;
    const ConvRef        conv  = h.sh->current();
    auto                &list  = static_cast<screens::MessageList *>(h.sh->messagesView())->list();
    const Ts             start = h.store.conversation(conv).messages.back().ts;
    std::vector<Message> history;
    for (int i = 1; i <= 80; ++i) {
        Message m;
        m.ts   = start + i * 1000000;
        m.user = h.store.me;
        m.text = "Wheel and mention fixture";
        history.push_back(std::move(m));
    }
    h.store.addPage(conv, std::move(history));
    pump();
    REQUIRE(list.canScroll());
    h.edit().focus();
    h.edit().insertText("@");
    pump();
    shell::PickList *pick = h.composer().pickList();
    REQUIRE(pick != nullptr);
    REQUIRE(pick->count() > 2);
    const int       before = pick->selected();
    const float     offset = list.scrollOffset();
    const ui::RectF r      = list.windowRect();
    hooks().injectPointerMove(h.win->native(), {r.x + r.w / 2, r.y + 20});
    hooks().injectScroll(h.win->native(), 0, -1);
    for (int i = 0; i < 100 && list.scrollOffset() > offset - 4; ++i)
        app().pump(8);
    list.stopScrolling();
    REQUIRE(list.scrollOffset() <= offset - 4);
    REQUIRE(h.composer().pickList() == pick);
    h.key(K::Down);
    CHECK(pick->selected() == before + 1);
    CHECK(h.edit().focused());
}
#endif

TEST("composer: a new line in a list starts the next item; an empty item ends the list") {
    Harness    h;
    auto      &e     = h.edit();
    const auto enter = [&] { h.chord(kShift, K::Enter); };
    e.insertText("1. Yes");
    enter();
    CHECK_STR(e.text(), "1. Yes\n2. ");
    CHECK(e.caret() == e.text().size());
    e.insertText("both exist");
    enter();
    CHECK_STR(e.text(), "1. Yes\n2. both exist\n3. ");
    enter(); // nothing in it: done
    CHECK_STR(e.text(), "1. Yes\n2. both exist\n");
    enter();
    CHECK_STR(e.text(), "1. Yes\n2. both exist\n\n");
    // In between: the numbers after it move up, the caret stays in the new one.
    e.setText("9. a\n10. b\n11. c\nend\n5. x");
    e.setSelection(4, 4);
    enter();
    CHECK_STR(e.text(), "9. a\n10. \n11. b\n12. c\nend\n5. x");
    CHECK(e.caret() == 9);
    REQUIRE(e.undo()); // all of it one step
    CHECK_STR(e.text(), "9. a\n10. b\n11. c\nend\n5. x");
    CHECK(e.caret() == 4);
    REQUIRE(e.redo());
    CHECK_STR(e.text(), "9. a\n10. \n11. b\n12. c\nend\n5. x");
    CHECK(e.caret() == 9);
    // Past the items nested in one; a bullet beside them ends the list. The
    // text between the numbers keeps its formats.
    e.setText("1. a\n  1. in\n  - in\n2. b\n- c\n3. d");
    e.setSelection(23, 24);
    e.toggleFormat(ui::TextEdit::Bold);
    e.setSelection(4, 4);
    enter();
    CHECK_STR(e.text(), "1. a\n2. \n  1. in\n  - in\n3. b\n- c\n3. d");
    REQUIRE(e.runs().size() == 3);
    CHECK(e.runs()[1].start == 27);
    CHECK(e.runs()[1].end == 28);
    CHECK(e.runs()[1].format == ui::TextEdit::Bold);
    // The new line ends a smiley's word, in a list too.
    for (const char *item : {"1. ok :)", "- ok :)"}) {
        e.setText("");
        for (const char *c = item; *c; ++c)
            e.insertText(std::string(1, *c));
        enter();
        CHECK(e.text().find(":)") == std::string::npos);
        CHECK(e.caret() == e.text().size());
    }
    // Bullets, as typed and indented.
    e.setText("  - one");
    e.setSelection(7, 7);
    enter();
    CHECK_STR(e.text(), "  - one\n  - ");
    e.setText("\xE2\x80\xA2 one");
    e.setSelection(uint32_t(e.text().size()), uint32_t(e.text().size()));
    enter();
    CHECK_STR(e.text(), "\xE2\x80\xA2 one\n\xE2\x80\xA2 ");
    // Every other marker that is sent as a list, its blanks as typed.
    const char *const kNext[][2] = {
        {"+ a", "+ a\n+ "},
        {"* a", "* a\n* "},
        {"1) a", "1) a\n2) "},
        {"\t9.\ta", "\t9.\ta\n\t10.\t"}
    };
    for (const auto &[typed, then] : kNext) {
        e.setText(typed);
        e.setSelection(uint32_t(e.text().size()), uint32_t(e.text().size()));
        enter();
        CHECK_STR(e.text(), then);
    }
    // No list: a year, a decimal, code, before the item's text.
    for (const char *plain : {"2026", "1.5 hours", "```\n1. x", "-dash"}) {
        e.setText(plain);
        e.setSelection(uint32_t(e.text().size()), uint32_t(e.text().size()));
        enter();
        CHECK_STR(e.text(), std::string(plain) + "\n");
    }
    e.setText("1. x");
    e.setSelection(0, 0);
    enter();
    CHECK_STR(e.text(), "\n1. x");
    // Enter itself still sends.
    e.setText("1. sent");
    e.setSelection(7, 7);
    h.key(K::Enter);
    CHECK(e.text().empty());
}

TEST("typing: a click on the message list, then typing, goes on in the composer") {
    Harness h;
    auto   &edit = h.sh->composer().edit();
    edit.focus();
    pump();
    const auto clickTimeline = [&] {
        const ui::RectF timeline = h.sh->messagesView()->windowRect();
        hooks().injectPointerMove(h.win->native(), {timeline.x + 8, timeline.y + 10});
        hooks().injectButton(h.win->native(), plat::Button::Left, true);
        hooks().injectButton(h.win->native(), plat::Button::Left, false);
        pump();
    };
    // The list takes the focus on a click (its keys scroll it)…
    clickTimeline();
    REQUIRE(!h.sh->threadOpen());
    REQUIRE(!edit.focused());
    // …but a key that types hands it back to the composer, the key with it.
    for (plat::Key k : {plat::Key::H, plat::Key::I}) {
        hooks().injectKey(h.win->native(), k, true);
        hooks().injectKey(h.win->native(), k, false);
    }
    pump();
    CHECK(edit.focused());
    CHECK_STR(edit.text(), "hi");
    // Navigation keys stay with the list.
    clickTimeline();
    hooks().injectKey(h.win->native(), plat::Key::PageUp, true);
    hooks().injectKey(h.win->native(), plat::Key::PageUp, false);
    pump();
    CHECK(!edit.focused());
}

TEST("typing: opening a thread leaves its editor unfocused until the first printable key") {
    Harness       h;
    const ConvRef conv = h.sh->current();
    const Ts      root = h.store.conversation(conv).messages.front().ts;
    h.edit().insertText("channel draft");
    h.sh->openThread(conv, root);
    pump();
    auto &reply = h.sh->threadComposer()->edit();
    CHECK(!reply.focused());
    CHECK(!h.edit().focused());
    h.key(K::PageDown);
    CHECK(!reply.focused());
    h.key(K::H);
    CHECK(reply.focused());
    CHECK_STR(reply.text(), "h");
    CHECK_STR(h.edit().text(), "channel draft");
    // Opened again while a reply is being typed: the reply keeps the focus.
    h.sh->openThread(conv, root);
    pump();
    CHECK(reply.focused());

    h.sh->closeThread();
    CHECK(h.edit().focused());
    h.sh->openThread(conv, root);
    CHECK(!reply.focused());
    h.key(K::Escape);
    CHECK(!h.sh->threadOpen());
}

TEST("shortcuts: Ctrl+. closes the thread panel wherever the focus is") {
    Harness       h;
    const ConvRef conv = h.sh->current();
    const Ts      root = h.store.conversation(conv).messages.front().ts;
    // From the channel's composer (where Escape leaves the thread be).
    h.sh->openThread(conv, root);
    pump();
    h.edit().focus();
    REQUIRE(h.sh->threadOpen());
    h.chord(kCtrl, K::Period);
    CHECK(!h.sh->threadOpen());
    CHECK(h.edit().focused());
    // From the thread's own composer, mid-reply.
    h.sh->openThread(conv, root);
    pump();
    h.key(K::H);
    REQUIRE(h.sh->threadComposer()->edit().focused());
    h.chord(kCtrl, K::Period);
    CHECK(!h.sh->threadOpen());
    // Nothing open: nothing happens.
    h.chord(kCtrl, K::Period);
    CHECK(!h.sh->threadOpen());
}

TEST("navigation: the mouse's side buttons walk the history") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN"), eng = h.conv("C0ENG");
    h.sh->open(eng);
    const auto click = [&](plat::Button b) {
        hooks().injectPointerMove(h.win->native(), {600, 400});
        hooks().injectButton(h.win->native(), b, true);
        hooks().injectButton(h.win->native(), b, false);
        pump();
    };
    click(plat::Button::Back);
    CHECK(h.sh->current() == design);
    click(plat::Button::Forward);
    CHECK(h.sh->current() == eng);
    CHECK(!h.sh->swipeBadge().running()); // the badge is the swipes' only
}

TEST("navigation: a horizontal trackpad swipe goes back or forward once") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN"), eng = h.conv("C0ENG"), gen = h.conv("C0GENERAL");
    h.sh->open(eng);
    h.sh->open(gen);
    using P          = plat::ScrollPhase;
    const auto swipe = [&](double dx, double dy) {
        hooks().injectPointerMove(h.win->native(), {600, 400});
        hooks().injectPhasedScroll(h.win->native(), 0, 0, P::Begin);
        for (int i = 0; i < 10; ++i) // 300 px in all: one step, not two
            hooks().injectPhasedScroll(h.win->native(), dx / 10, dy / 10, P::Update);
        hooks().injectPhasedScroll(h.win->native(), 0, 0, P::End);
        pump();
    };
    // Fingers to the right drag the content right (plat's dx < 0): back.
    swipe(-300, 0);
    CHECK(h.sh->current() == eng);
    CHECK(h.sh->swipeBadge().running());
    swipe(-300, 0);
    CHECK(h.sh->current() == design);
    swipe(300, 0);
    CHECK(h.sh->current() == eng);
    // The badge hides itself in its last tick, and plays again on the next
    // swipe (it used to crash the frame loop, then never tick again).
    const auto runOut = [&] {
        const int64_t until = base::monotonicMs() + shell::SwipeIndicator::kDurationMs + 300;
        while (h.sh->swipeBadge().running() && base::monotonicMs() < until)
            app().pump(5);
    };
    runOut();
    CHECK(!h.sh->swipeBadge().running());
    CHECK(!h.sh->swipeBadge().visible());
    swipe(-300, 0);
    CHECK(h.sh->current() == design);
    CHECK(h.sh->swipeBadge().visible());
    runOut();
    CHECK(!h.sh->swipeBadge().running());
    swipe(300, 0);
    CHECK(h.sh->current() == eng);
    // A scroll through the messages is not a swipe, nor a short drift.
    swipe(-100, 300);
    CHECK(h.sh->current() == eng);
    swipe(-60, 0);
    CHECK(h.sh->current() == eng);
    // Three-finger swipes (X11/Wayland gestures): finger motion, +x = back.
    hooks().injectGesture(h.win->native(), plat::Gesture::Swipe, 3, 200, 0);
    pump();
    CHECK(h.sh->current() == design);
    hooks().injectGesture(h.win->native(), plat::Gesture::Swipe, 3, -200, 10);
    pump();
    CHECK(h.sh->current() == eng);
}

TEST("navigation: the swipe recognizer, stream by stream") {
    using A           = shell::SwipeNav::Action;
    using T           = plat::EventType;
    using P           = plat::ScrollPhase;
    const auto scroll = [](double dx, double dy, P ph, bool precise = true, uint32_t mods = 0) {
        plat::Event e{.type = T::Scroll};
        e.dx      = dx;
        e.dy      = dy;
        e.phase   = ph;
        e.precise = precise;
        e.mods    = mods;
        return e;
    };
    {
        // Phase-less pixel deltas (Windows, X11): fires once, swallows the
        // rest, and an idle gap starts the next swipe.
        shell::SwipeNav n;
        CHECK(n.feed(scroll(-60, 0, P::None), 0) == A::Pass);
        CHECK(n.feed(scroll(-60, 0, P::None), 10) == A::Back);
        CHECK(n.feed(scroll(-60, 0, P::None), 20) == A::Swallow);
        CHECK(n.feed(scroll(150, 0, P::None), 400) == A::Forward);
    }
    {
        // Tilt-wheel notches.
        shell::SwipeNav n;
        CHECK(n.feed(scroll(1, 0, P::None, false), 0) == A::Pass);
        CHECK(n.feed(scroll(2, 0, P::None, false), 10) == A::Forward);
    }
    {
        // Momentum after the lift is not the swipe; after a jump the end
        // still reaches the list.
        shell::SwipeNav n;
        n.feed(scroll(0, 0, P::Begin), 0);
        CHECK(n.feed(scroll(-50, 0, P::Update), 1) == A::Pass);
        CHECK(n.feed(scroll(0, 0, P::End), 2) == A::Pass);
        CHECK(n.feed(scroll(-200, 0, P::Momentum), 3) == A::Pass);
        n.feed(scroll(0, 0, P::Begin), 10);
        CHECK(n.feed(scroll(-200, 0, P::Update), 11) == A::Back);
        CHECK(n.feed(scroll(-20, 0, P::Update), 12) == A::Swallow);
        CHECK(n.feed(scroll(0, 0, P::End), 13) == A::Pass);
    }
    {
        // A modifier held when the stream starts: not ours.
        shell::SwipeNav n;
        CHECK(n.feed(scroll(-200, 0, P::None, true, plat::ModCtrl), 0) == A::Pass);
    }
    {
        // Gestures with fewer than 3 fingers pass.
        shell::SwipeNav n;
        plat::Event     b{.type = T::GestureBegin};
        b.fingers = 2;
        n.feed(b, 0);
        plat::Event u{.type = T::GestureUpdate};
        u.dx = 300;
        CHECK(n.feed(u, 1) == A::Pass);
    }
    {
        // macOS's one-shot swipe: dx = +1 is back.
        shell::SwipeNav n;
        plat::Event     e{.type = T::SwipeGesture};
        e.dx = 1;
        CHECK(n.feed(e, 0) == A::Back);
        e.dx = -1;
        CHECK(n.feed(e, 0) == A::Forward);
        e.dx = 0;
        e.dy = 1;
        CHECK(n.feed(e, 0) == A::Pass);
    }
}

TEST("shortcuts: bindings that must not exist are gone") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    // Alt+Up/Down switched conversations.
    h.chord(kAlt, K::Down);
    h.chord(kAlt, K::Up);
    CHECK(h.sh->current() == design);
    // Up/Down on a focused sidebar row changed the conversation (the list
    // only scrolls).
    ui::View  *row  = nullptr;
    const auto find = [&](auto &self, ui::View *v) -> void {
        if (!row && v->visible() && v->role() == ui::Role::ListItem)
            row = v;
        for (size_t i = 0; i < v->childCount() && !row; ++i)
            self(self, v->child(i));
    };
    find(find, &h.sh->sidebar());
    REQUIRE(row != nullptr);
    row->focus();
    h.key(K::Down);
    h.key(K::Up);
    CHECK(h.sh->current() == design);
}

// ── Composer scope ──────────────────────────────────────────────────────────

TEST("shortcuts: the composer's formatting keys") {
    Harness    h;
    auto      &c     = h.composer();
    auto      &e     = h.edit();
    const auto fresh = [&](const char *text) {
        e.clear();
        e.insertText(text);
        e.selectAll();
    };
    fresh("word");
    h.chord(kCtrl, K::B);
    CHECK_STR(c.mrkdwn(), "*word*");
    fresh("word");
    h.chord(kCtrl, K::I);
    CHECK_STR(c.mrkdwn(), "_word_");
    fresh("word");
    h.chord(kCtrl | kShift, K::X);
    CHECK_STR(c.mrkdwn(), "~word~");
    fresh("word");
    h.chord(kCtrl | kShift, K::C);
    CHECK_STR(c.mrkdwn(), "`word`");
    fresh("word");
    h.chord(kCtrl, K::U); // underline markers are typed
    CHECK_STR(e.text(), "__word__");
    e.clear();
    h.chord(kCtrl, K::U);
    CHECK_STR(e.text(), "____");
    CHECK(e.caret() == 2);
    fresh(" x ");
    h.chord(kCtrl | kAlt | kShift, K::C);
    CHECK_STR(e.text(), "```\nx\n```");
    e.clear();
    h.chord(kCtrl | kAlt | kShift, K::C);
    CHECK_STR(e.text(), "```\n\n```");
    CHECK(e.caret() == 4);
    fresh("a\nb");
    h.chord(kCtrl | kShift, K::Num7);
    CHECK_STR(e.text(), "1. a\n2. b");
    fresh("a\nb");
    h.chord(kCtrl | kShift, K::Num8);
    CHECK_STR(e.text(), "- a\n- b");
    fresh("a");
    h.chord(kCtrl | kShift, K::Num9);
    CHECK_STR(e.text(), "> a");

    // Link: the "Add a link" popup.
    fresh("site");
    h.chord(kCtrl | kShift, K::U);
    CHECK(h.win->topPopup() != nullptr);
    h.win->closeAllPopups();
    pump();
    // Emoji picker.
    h.edit().focus();
    h.chord(kCtrl | kShift, K::Backslash);
    CHECK(h.win->topPopup() != nullptr);
    h.win->closeAllPopups();
    pump();
    // Attach file: the OS file dialog.
    h.edit().focus();
    REQUIRE(hooks().fileDialogRespond({}));
    h.chord(kCtrl, K::O);
    pump();
    plat::FileDialogDesc d;
    REQUIRE(hooks().lastFileDialog(&d));
    CHECK(d.mode == plat::FileDialogDesc::Mode::OpenMultiple);
}

TEST("shortcuts: stubbed composer keys fall through as with the feature off") {
    Harness h;
    auto   &e = h.edit();
    e.insertText("ab");
    h.chord(kCtrl, K::Z); // no undo-send chip: the editor's undo
    CHECK(e.empty());
    h.chord(kCtrl | kShift, K::Space); // no speech-to-text: nothing
    h.chord(kCtrl, K::R);              // no prompt history: nothing
    CHECK(e.empty());
    CHECK(h.win->topPopup() == nullptr);
}

TEST("shortcuts: Enter sends, Shift+Enter breaks the line; the Ctrl+Enter option swaps them") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    auto         &e      = h.edit();
    const size_t  before = h.store.conversation(design).messages.size();
    e.insertText("one");
    h.chord(kShift, K::Enter);
    CHECK_STR(e.text(), "one\n");
    h.key(K::KpEnter);
    CHECK(e.empty());
    CHECK(h.store.conversation(design).messages.size() == before + 1);
    e.insertText("two");
    h.chord(kCtrl, K::Enter); // sends in both modes
    CHECK(e.empty());
    CHECK(h.store.conversation(design).messages.size() == before + 2);

    shell::shortcuts::setCtrlEnterSends(true);
    e.insertText("three");
    h.key(K::Enter);
    CHECK_STR(e.text(), "three\n");
    h.chord(kShift, K::Enter);
    CHECK_STR(e.text(), "three\n\n");
    h.chord(kCtrl, K::Enter);
    CHECK(e.empty());
    CHECK(h.store.conversation(design).messages.size() == before + 3);
}

TEST("shortcuts: Up in an empty composer edits my last message, Escape leaves the edit") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    auto         &c      = h.composer();
    h.edit().insertText("mine");
    h.key(K::Enter);
    // Until the send has landed (the fake answers after a delay): Up edits
    // that message, not an older one of mine.
    const Message *last     = nullptr;
    const int64_t  deadline = base::monotonicMs() + 3000;
    while (base::monotonicMs() < deadline) {
        pump(2);
        last = nullptr;
        for (const Message &m : h.store.conversation(design).messages)
            if (m.user == h.store.me && !m.pending)
                last = &m;
        if (last && last->text == "mine")
            break;
    }
    REQUIRE(last != nullptr);
    REQUIRE(last->text == "mine");
    const Ts ts = last->ts;
    h.edit().insertText("x");
    h.key(K::Up); // not empty: just the caret
    CHECK(c.editing() == 0);
    h.edit().clear();
    h.key(K::Up);
    CHECK(c.editing() == ts);
    h.key(K::Escape);
    CHECK(c.editing() == 0);
}

// ── Documented keys ─────────────────────────────────────────────────────────

TEST("shortcuts: Shift+Del removes an idle Claude Code session, and only that") {
    Harness       h;
    const ConvRef dm = h.conv("D0JONAS");
    REQUIRE(dm != kNoConv);
    const UserRef peer = h.store.conversation(dm).dmUser;
    h.sh->open(dm);
    pump();
    // Not a session: nothing.
    h.chord(kShift, K::Delete);
    CHECK(h.sh->sidebar().rowState(dm).exists);
    // A working session (green dot) stays too.
    h.backend.agent           = dm;
    h.store.user(peer).active = true;
    h.chord(kShift, K::Delete);
    CHECK(h.sh->sidebar().rowState(dm).exists);
    // With a selection in the composer the key is the editor's.
    h.store.user(peer).active = false;
    h.edit().insertText("keep");
    h.edit().selectAll();
    h.chord(kShift, K::Delete);
    CHECK(h.store.conversation(dm).member);
    // Idle, nothing selected: removed.
    h.edit().clear();
    h.chord(kShift, K::Delete);
    pump();
    CHECK_FALSE(h.store.conversation(dm).member);
}

// ── The shortcuts panel ─────────────────────────────────────────────────────

TEST("shortcuts: the panel shows while no conversation is open") {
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
    // Find it by its title.
    bool       found = false;
    const auto walk  = [&](auto &self, ui::View *v) -> void {
        if (!v->visible())
            return;
        if (v->role() == ui::Role::Text &&
            static_cast<ui::Label *>(v)->text() == "Keyboard shortcuts")
            found = true;
        for (size_t i = 0; i < v->childCount(); ++i)
            self(self, v->child(i));
    };
    walk(walk, &win.root());
    CHECK(found);
}

// ── Text size ───────────────────────────────────────────────────────────────

namespace {
// Every shown text's size, by its text (rows scrolled off have none).
void textSizes(ui::View *v, std::map<std::string, std::set<std::pair<float, float>>> &out) {
    if (!v->visible())
        return;
    const ui::RectF r = v->windowRect();
    if (v->role() == ui::Role::Text && !v->accessibleName().empty() && r.w > 0)
        out[v->accessibleName()].insert({r.w, r.h});
    for (size_t i = 0; i < v->childCount(); ++i)
        textSizes(v->child(i), out);
}
} // namespace

TEST("text size: a change while running lays out like a start at that size") {
    std::map<std::string, std::set<std::pair<float, float>>> live, fresh, before;
    float                                                    rowLive = 0, rowFresh = 0;
    // The sidebar row holding the "design" channel's label.
    const auto                                               rowOf = [](Harness &h) -> ui::View                                               *{
        std::vector<ui::View *> stack{&h.sh->sidebar()};
        while (!stack.empty()) {
            ui::View *v = stack.back();
            stack.pop_back();
            if (v->role() == ui::Role::Text && v->accessibleName() == "design")
                return v->parent();
            for (size_t i = 0; i < v->childCount(); ++i)
                stack.push_back(v->child(i));
        }
        return nullptr;
    };
    {
        Harness h;
        textSizes(&h.win->root(), before);
        // View → Font size → Large (Shell's kAppMenuFontSize + 2).
        h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 12});
        pump(40); // the rebuilds wait for the style walk to end
        textSizes(&h.win->root(), live);
        if (ui::View *r = rowOf(h))
            rowLive = r->frame().h;
    }
    {
        Harness h(2); // started at Large
        pump(40);
        textSizes(&h.win->root(), fresh);
        if (ui::View *r = rowOf(h))
            rowFresh = r->frame().h;
    }
    app().setUserTextScale(1.f);
    pump();
    CHECK(rowFresh > 30);       // 30 at Medium
    CHECK(rowLive == rowFresh); // the sidebar's rows
    int compared = 0, grew = 0;
    for (const auto &[text, sizes] : live) {
        const auto f = fresh.find(text);
        if (f == fresh.end())
            continue;
        ++compared;
        bool same = false;
        for (const auto &s : sizes)
            same = same || f->second.count(s);
        if (!CHECK(same))
            std::fprintf(stderr, "  stale after a live change: \"%s\"\n", text.c_str());
        const auto b = before.find(text);
        grew += b != before.end() && *b->second.begin() != *sizes.begin();
    }
    CHECK(compared > 30); // the header, the sidebar and the messages
    CHECK(grew > 30);
}

TEST("text size: View → Font size in the menu bar applies at once") {
    Harness h;
    // Shell's kAppMenuFontSize + Settings::fontSize: 12 is Large.
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 12});
    pump();
    CHECK(h.settings.fontSize == 2);
    CHECK(app().userTextScale() > 1.1f);
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 10});
    pump();
    CHECK(h.settings.fontSize == 0);
    CHECK(app().userTextScale() < 1.f);
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 11});
    pump();
    CHECK(h.settings.fontSize == 1);
    CHECK(app().userTextScale() == 1.f);
}

// ── Help menu ───────────────────────────────────────────────────────────────

namespace {
// How many shown texts read `text` in `v`'s tree.
int countText(ui::View *v, const std::string &text) {
    if (!v->visible())
        return 0;
    int n = v->role() == ui::Role::Text && static_cast<ui::Label *>(v)->text() == text;
    for (size_t i = 0; i < v->childCount(); ++i)
        n += countText(v->child(i), text);
    return n;
}
} // namespace

TEST("help menu: Keyboard shortcuts opens the table over the conversation") {
    Harness     h;
    // The first row the panel lists, by its action's name.
    std::string first;
    for (size_t i = 0; i < shell::shortcuts::tableSize() && first.empty(); ++i)
        if (shell::shortcuts::table()[i].inHelp)
            first = shell::shortcuts::table()[i].label;
    CHECK(!h.win->topPopup());
    // Shell's kAppMenuShortcuts; a second choice keeps the one dialog.
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 20});
    pump();
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 20});
    pump();
    ui::Popup *p = h.win->topPopup();
    CHECK(p);
    if (p)
        CHECK(countText(p, first) == 1);
    CHECK(h.sh->current() == h.conv("C0DESIGN")); // the conversation stays open
    if (p)
        p->close();
    pump();
    // Closed, it opens again.
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 20});
    pump();
    CHECK(h.win->topPopup());
}

TEST("help menu: the website opens msga.app") {
    Harness h;
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 22}); // kAppMenuWebsite
    std::string url;
    CHECK(hooks().lastOpenedUrl(&url));
    CHECK_STR(url, "https://msga.app");
}

TEST("app menu: About opens Settings on its About page") {
    Harness h;
    h.sh->handleAppEvent({.type = plat::EventType::AboutRequested});
    pump();
    settings::SettingsDialog *d = h.sh->settingsDialog();
    REQUIRE(d != nullptr);
    CHECK(d->page() == settings::SettingsDialog::Page::About);
    // Already open on another page: it turns to About.
    d->showPage(settings::SettingsDialog::Page::Appearance);
    h.sh->handleAppEvent({.type = plat::EventType::AboutRequested});
    pump();
    CHECK(h.sh->settingsDialog() == d);
    CHECK(d->page() == settings::SettingsDialog::Page::About);
}

TEST("app menu: Add workspace's submenu signs in to the chosen service") {
    Harness          h;
    std::vector<int> chosen;
    h.sh->addChoices   = [] { return std::vector<ui::MenuItem>{{1, "Slack"}, {2, "Claude Code"}}; };
    h.sh->onAddService = [&](int id) { chosen.push_back(id); };
    // Shell's kAppMenuAddService + the service's id.
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 102});
    h.sh->handleAppEvent({.type = plat::EventType::AppMenuItem, .id = 101});
    pump();
    CHECK(chosen == std::vector<int>({2, 1}));
    CHECK(!h.win->topPopup()); // no menu at the rail's + on the way
}
