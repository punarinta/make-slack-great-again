// The shell parts: the sidebar's sections, filters and footer, the conversation header and tabs,
// the thread panel, and the composer's plain-text formatting, pickers,
// pills, undo send and outgoing conversion.
#include "app/fake/fake_backend.h"
#include "app/i18n/languages.h"
#include "base/i18n.h"
#include "app/model/jobs.h"
#include "app/mrkdwn/emoji.h"
#include "app/spell/spell.h"
#include "base/file.h"
#include "base/str.h"
#include "support/test.h"
#include "base/time.h"
#include "gfx/icons_generated.h"
#include "plat/testing.h"
#include "screens/common/mention_rank.h"
#include "screens/common/user_search.h"
#include "screens/shell/canvas_page.h"
#include "screens/shell/files_page.h"
#include "screens/shell/composer.h"
#include "screens/shell/composer_popups.h"
#include "screens/shell/gif_search.h"
#include "screens/shell/header.h"
#include "screens/shell/nav_chrome.h"
#include "app/mrkdwn/markdown.h"
#include "screens/shell/scheduled_page.h"
#include "screens/shell/shell.h"
#include "screens/shell/sidebar_footer.h"
#include "screens/shell/status_dialog.h"
#include "screens/shell/typing_indicator.h"

#ifdef MSGA_HAVE_MESSAGES
#include "app/screens/messages/emoji_picker.h"
#include "app/screens/messages/image_cache.h"
#include "app/screens/messages/thread_panel.h"
#include "ui/datetime.h"
#endif

#include <cmath>
#include "prim/fn.h"
#include <memory>

using namespace model;
using shell::shortcuts::Id;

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

template <class F>
bool until(F done, int ms = 3000) {
    const int64_t end = base::monotonicMs() + ms; // pump() can return early
    while (!done() && base::monotonicMs() < end)
        app().pump(5);
    return done();
}

// The fake backend, with the capabilities a Slack workspace adds switchable.
struct Fake : fake::FakeBackend {
    using fake::FakeBackend::FakeBackend;
    Capabilities capabilities() const override {
        Capabilities c   = fake::FakeBackend::capabilities();
        c.replyBroadcast = broadcast;
        c.huddles        = huddles;
        c.scheduledSend  = schedule;
        return c;
    }
    void sendBroadcast(ConvRef conv, std::string text, Ts thread, Done done) override {
        ++broadcasts;
        send(conv, std::move(text), thread, std::move(done));
    }
    void sendFilesBroadcast(
        ConvRef conv, std::string text, Ts thread, std::vector<std::string> files, Done done
    ) override {
        ++fileBroadcasts;
        sendWithFiles(conv, std::move(text), thread, std::move(files), std::move(done));
    }
    void setPresence(bool away, Done done) override {
        if (presenceError.empty())
            return fake::FakeBackend::setPresence(away, std::move(done));
        done(false, presenceError);
    }
    void setStatus(std::string emoji, std::string text, int64_t expiry, Done done) override {
        if (statusError.empty())
            return fake::FakeBackend::setStatus(
                std::move(emoji), std::move(text), expiry, std::move(done)
            );
        done(false, statusError);
    }
    void loadMembers(ConvRef conv, MembersDone done) override {
        if (holdMembers) { // the test lets the list come with heldMembers()
            heldMembers = [this, conv, done = std::move(done)]() mutable {
                if (!membersOnly.empty())
                    return done(membersOnly, {});
                fake::FakeBackend::loadMembers(conv, std::move(done));
            };
            return;
        }
        if (membersError.empty())
            return fake::FakeBackend::loadMembers(conv, std::move(done));
        done({}, membersError);
    }
    void sendBlocks(
        ConvRef conv, std::string text, std::string blocks, Ts thread, bool bc, Done done
    ) override {
        lastBlocks = blocks;
        fake::FakeBackend::sendBlocks(
            conv, std::move(text), std::move(blocks), thread, bc, std::move(done)
        );
    }
    void
    scheduleMessage(ConvRef conv, std::string text, Ts thread, int64_t at, Done done) override {
        scheduled     = {conv, thread, at};
        scheduledText = std::move(text);
        if (done)
            done(scheduleError.empty(), scheduleError);
    }
    struct Scheduled {
        ConvRef conv   = kNoConv;
        Ts      thread = 0;
        int64_t at     = 0;
    } scheduled;
    std::string scheduledText;
    bool        gifSearchAvailable() const override { return gifs; }
    std::string promptSuggestion(ConvRef c) const override {
        return c == suggestFor ? std::string("run the  tests\nagain") : std::string();
    }
    bool                 broadcast = false, huddles = false, schedule = false, gifs = true;
    int                  broadcasts = 0, fileBroadcasts = 0;
    ConvRef              suggestFor = kNoConv;
    std::string          membersError, lastBlocks;
    bool                 holdMembers = false;
    prim::Fn<void()>     heldMembers;
    std::vector<UserRef> membersOnly;   // non-empty: the list loadMembers answers
    std::string          scheduleError; // scheduleMessage fails with it
    void                 refreshScheduled() override { ++scheduledRefreshes; }
    void                 cancelScheduled(const std::string &id, Done done) override {
        cancelled.push_back(id);
        if (cancelError.empty())
            store().removeScheduled(id);
        if (done)
            done(cancelError.empty(), cancelError);
    }
    int                      scheduledRefreshes = 0;
    std::vector<std::string> cancelled;
    std::string              cancelError;

    std::string presenceError; // setPresence fails with it
    std::string statusError;   // setStatus too

    void
    editCanvas(const std::string &fileId, std::vector<CanvasChange> changes, Done done) override {
        ++canvasEdits;
        if (canvasEditError.empty())
            return fake::FakeBackend::editCanvas(fileId, std::move(changes), std::move(done));
        if (done)
            done(false, canvasEditError);
    }
    std::string canvasEditError; // editCanvas fails with it
    int         canvasEdits = 0;

    // The presence link, as a Slack session workspace reports it.
    PresenceLink presenceLink() const override { return link; }
    void         setPresenceMode(PresenceMode m) override { mode = m; }
    void         noteUserActivity() override { ++activity; }
    PresenceLink link     = PresenceLink::Off;
    PresenceMode mode     = PresenceMode::Native;
    int          activity = 0;
};

struct Harness {
    Store store;
    Fake  backend{store, app().platform()};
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

    explicit Harness(bool open = true) {
        backend.setFixture(MSGA_TEST_ASSETS, base::fromLocal(2026, 9, 21, 16, 0));
        bool done = false;
        backend.connect([&](bool ok, const std::string &) { done = ok; });
        // By the clock: pump() returns early on every post from a worker
        // thread, so a count of pumps can run out before the connect.
        const int64_t end = base::monotonicMs() + 10000;
        while (!done && base::monotonicMs() < end)
            app().pump(5);
        plat::WindowDesc d;
        d.size        = {1200, 800};
        d.decorations = plat::Decorations::Custom;
        win           = std::make_unique<ui::Window>(d);
        sh            = std::make_unique<shell::Shell>(ctx, *win, settings, std::string());
        if (open)
            sh->open(store.findConversation("C0DESIGN"));
        pump();
    }
    ConvRef          conv(const char *id) const { return store.findConversation(id); }
    shell::Sidebar  &sidebar() { return sh->sidebar(); }
    shell::Composer &composer() { return sh->composer(); }
};

std::string joined(const std::vector<std::string> &v) {
    std::string out;
    for (const auto &s : v)
        out += (out.empty() ? "" : "|") + s;
    return out;
}

} // namespace

// ── Sidebar ─────────────────────────────────────────────────────────────────

TEST("sidebar: the entries and sections, and Saved messages while something is saved") {
    Harness h;
    CHECK_STR(
        joined(h.sidebar().sectionTitles()), "Activity|Threads|Starred|Channels|Direct messages"
    );
    const ConvRef design = h.conv("C0DESIGN");
    const Ts      ts     = h.store.conversation(design).messages.back().ts;
    h.backend.setSaved(design, ts, true);
    pump();
    CHECK_STR(
        joined(h.sidebar().sectionTitles()),
        "Activity|Threads|Saved messages|Starred|Channels|Direct messages"
    );
    h.backend.setSaved(design, ts, false);
    pump();
    CHECK_STR(
        joined(h.sidebar().sectionTitles()), "Activity|Threads|Starred|Channels|Direct messages"
    );
}

TEST("sidebar: a collapsed section lists nothing; opening one of its chats expands it") {
    Harness       h;
    const ConvRef eng = h.conv("C0ENG");
    REQUIRE(h.sidebar().toggleSection("Channels"));
    pump();
    CHECK_FALSE(h.sidebar().rowState(eng).visible); // unread, still hidden
    h.sh->open(eng);
    pump();
    CHECK(h.sidebar().rowState(eng).visible);
    CHECK(h.sidebar().rowState(eng).selected);
}

TEST("sidebar: channels outside the relevant days go under \"N more channels\"") {
    Harness h;
    CHECK(h.sidebar().hiddenChannels() == 0);
    shell::Sidebar::Filters f;
    f.relevantDays = 1;
    h.sidebar().setFilters(f);
    // random (last active yesterday morning) falls out; the open, the unread,
    // the recent and the starred ones stay.
    CHECK(h.sidebar().hiddenChannels() == 1);
    CHECK_FALSE(h.sidebar().rowState(h.conv("C0RANDOM")).exists);
    CHECK(h.sidebar().rowState(h.conv("G0LAUNCH")).exists);
    CHECK(h.sidebar().rowState(h.conv("C0GENERAL")).exists);
    CHECK(h.sidebar().rowState(h.conv("C0ENG")).exists);
    CHECK(h.sidebar().rowState(h.conv("C0DESIGN")).exists);
    const int hidden = h.sidebar().hiddenChannels();
    h.sidebar().showAllChannels();
    pump();
    CHECK(h.sidebar().hiddenChannels() == 0);
    CHECK(hidden > 0);
    // Live from Settings: the shell passes the value through applySettings.
    h.settings.relevantDays = 14;
    h.sh->applySettings();
    CHECK(h.sidebar().hiddenChannels() == 0);
    // Shown for this workspace only: a switch (its collapsed set coming in)
    // folds them back.
    h.settings.relevantDays = 1;
    h.sh->applySettings();
    pump();
    CHECK(h.sidebar().hiddenChannels() == 0);
    h.sidebar().setCollapsed({});
    pump();
    CHECK(h.sidebar().hiddenChannels() == hidden);
}

TEST("sidebar: \"Show only unread conversations\" keeps the unread, the open and the starred") {
    Harness h;
    h.settings.unreadsOnly = true;
    h.sh->applySettings();
    pump();
    CHECK(h.sidebar().rowState(h.conv("C0ENG")).exists);     // unread
    CHECK(h.sidebar().rowState(h.conv("D0MIRA")).exists);    // unread DM
    CHECK(h.sidebar().rowState(h.conv("C0DESIGN")).exists);  // open (and starred)
    CHECK(h.sidebar().rowState(h.conv("C0GENERAL")).exists); // starred
    CHECK_FALSE(h.sidebar().rowState(h.conv("C0RANDOM")).exists);
    CHECK_FALSE(h.sidebar().rowState(h.conv("D0JONAS")).exists);
    h.settings.unreadsOnly = false;
    h.sh->applySettings();
    CHECK(h.sidebar().rowState(h.conv("C0RANDOM")).exists);
}

TEST("sidebar: the unreads-only scope flags decide what read starred and custom rows survive") {
    Harness       h;
    const ConvRef general = h.conv("C0GENERAL"); // starred, read
    const ConvRef random  = h.conv("C0RANDOM");  // read, own section
    h.backend.createSection("Projects", "", random);
    h.settings.unreadsOnly = true;
    h.sh->applySettings();
    pump();
    // Default (both flags off): as before, read rows stay.
    CHECK(h.sidebar().rowState(general).exists);
    CHECK(h.sidebar().rowState(random).exists);
    h.settings.unreadsOnlyAppliesToStarred        = true;
    h.settings.unreadsOnlyAppliesToCustomSections = true;
    h.sh->applySettings();
    pump();
    CHECK_FALSE(h.sidebar().rowState(general).exists);
    CHECK_FALSE(h.sidebar().rowState(random).exists);
}

TEST("sidebar: with its scopes on, unread-only lists read starred and own rows as they flip") {
    Harness       h;
    const ConvRef general = h.conv("C0GENERAL"); // starred, read
    const ConvRef random  = h.conv("C0RANDOM");  // read, own section
    h.backend.createSection("Projects", "", random);
    h.settings.unreadsOnly                        = true;
    h.settings.unreadsOnlyAppliesToStarred        = true;
    h.settings.unreadsOnlyAppliesToCustomSections = true;
    h.sh->applySettings();
    pump();
    REQUIRE(!h.sidebar().rowState(general).exists);
    REQUIRE(!h.sidebar().rowState(random).exists);
    // Something new comes in: listed at once, in its own section; read
    // elsewhere, gone again. Each on its own: its change alone must do it.
    for (const ConvRef c : {general, random}) {
        h.backend.markUnread(c, h.store.conversation(c).latest);
        pump();
        CHECK_STR(h.sidebar().rowState(c).section, c == general ? "Starred" : "Projects");
        h.backend.markRead(c, h.store.conversation(c).latest);
        pump();
        CHECK_FALSE(h.sidebar().rowState(c).exists);
    }
    // Open, a read one stays listed until left; a draft keeps one in Drafts.
    h.sh->open(random);
    pump();
    CHECK(h.sidebar().rowState(random).exists);
    h.store.setDraft(general, 0, "<p>later</p>", {});
    pump();
    CHECK_STR(h.sidebar().rowState(general).section, "Drafts");
    // The scopes alone hide nothing: unread-only off, all are listed.
    h.settings.unreadsOnly = false;
    h.sh->applySettings();
    pump();
    CHECK(h.sidebar().rowState(random).exists);
    CHECK(h.sidebar().rowState(general).exists);
}

TEST("sidebar: a starred conversation in one of your sections follows that section's scope") {
    Harness       h;
    const ConvRef random = h.conv("C0RANDOM"); // read
    h.backend.createSection("Projects", "", random);
    // Starred as well (as the Store may have it from the server): the
    // section lists it, so the section's scope decides.
    h.store.updateConversation(random, [](Conversation &c) { c.starred = true; });
    h.settings.unreadsOnly                        = true;
    h.settings.unreadsOnlyAppliesToCustomSections = true;
    h.sh->applySettings();
    pump();
    REQUIRE(!h.sidebar().rowState(random).exists);
    h.backend.markUnread(random, h.store.conversation(random).latest);
    pump();
    REQUIRE(h.sidebar().rowState(random).section == "Projects");
    h.backend.markRead(random, h.store.conversation(random).latest);
    pump();
    CHECK_FALSE(h.sidebar().rowState(random).exists); // read elsewhere: gone at once
}

TEST("sidebar: an unsent draft lists its conversation under Drafts") {
    Harness       h;
    const ConvRef eng = h.conv("C0ENG");
    CHECK(joined(h.sidebar().sectionTitles()).find("Drafts") == std::string::npos);
    h.store.setDraft(eng, 0, "<p>half a thought</p>", {});
    pump();
    CHECK(joined(h.sidebar().sectionTitles()).find("Drafts") != std::string::npos);
    CHECK(h.sidebar().rowState(eng).exists);
    // Sent or cleared: the section goes, the conversation is back where it was.
    h.store.setDraft(eng, 0, "", {});
    pump();
    CHECK(joined(h.sidebar().sectionTitles()).find("Drafts") == std::string::npos);
    CHECK(h.sidebar().rowState(eng).exists);
}

TEST("sidebar: a drafted row says Draft, made only then, and not while its chat is open") {
    Harness       h;
    const ConvRef eng  = h.conv("C0ENG");
    const ConvRef open = h.sh->current();
    REQUIRE(open != kNoConv);
    REQUIRE(open != eng);
    CHECK_FALSE(h.sidebar().rowState(eng).draft);
    const size_t bare = h.sidebar().rowView(eng)->childCount();
    h.store.setDraft(eng, 0, "<p>half a thought</p>", {});
    pump();
    CHECK(h.sidebar().rowState(eng).draft);
    CHECK(h.sidebar().rowView(eng)->childCount() == bare + 1); // the label, made now
    // Open, the composer holds the draft (live): the row says nothing.
    h.sh->open(eng);
    pump();
    CHECK(h.sidebar().rowState(eng).selected);
    CHECK_FALSE(h.sidebar().rowState(eng).draft);
    h.sh->open(open); // left with the draft still in the composer: stashed again
    pump();
    CHECK(h.sidebar().rowState(eng).draft);
}

TEST("sidebar: under unreads-only a drafted row's unread change rebuilds nothing") {
    Harness       h;
    const ConvRef random = h.conv("C0RANDOM"); // read
    h.store.setDraft(random, 0, "<p>later</p>", {});
    h.settings.unreadsOnly = true;
    h.sh->applySettings();
    pump();
    REQUIRE(h.sidebar().rowState(random).section == "Drafts");
    const int rebuilds = h.sidebar().rebuildCount();
    h.backend.markUnread(random, h.store.conversation(random).latest);
    pump();
    CHECK(h.sidebar().rowState(random).bold);
    CHECK(h.sidebar().rebuildCount() == rebuilds); // listed either way: restyled in place
    CHECK_STR(h.sidebar().rowState(random).section, "Drafts");
}

TEST("sidebar: hidden, a peer's new status waits for the show; then one rebuild") {
    Harness       h;
    const ConvRef mira = h.conv("D0MIRA");
    REQUIRE(h.sidebar().rowState(mira).exists);
    const model::UserRef peer = h.store.conversation(mira).dmUser;
    h.sidebar().setWindowShown(false); // hidden to the tray
    const int rebuilds             = h.sidebar().rebuildCount();
    h.store.user(peer).statusEmoji = "palm_tree"; // part of the row's shape
    h.store.usersChanged(peer);
    pump();
    CHECK(h.sidebar().rebuildCount() == rebuilds);
    h.store.user(peer).statusEmoji = "coffee";
    h.store.usersChanged(peer);
    pump();
    CHECK(h.sidebar().rebuildCount() == rebuilds);
    h.sidebar().setWindowShown(true);
    CHECK(h.sidebar().rebuildCount() == rebuilds + 1);
    pump();
    CHECK(h.sidebar().rebuildCount() == rebuilds + 1);
    CHECK(h.sidebar().rowState(mira).exists);
    // Shown, the same change rebuilds as before.
    h.store.user(peer).statusEmoji = "palm_tree";
    h.store.usersChanged(peer);
    pump();
    CHECK(h.sidebar().rebuildCount() == rebuilds + 2);
}

TEST("sidebar: selecting a row below the fold keeps the scroll position") {
    Harness h;
    for (int i = 0; i < 40; ++i) {
        Conversation c;
        c.id     = "C0PAD" + std::to_string(i);
        c.name   = "pad" + std::to_string(i);
        c.member = true;
        h.store.addConversation(std::move(c));
    }
    h.sidebar().rebuild();
    pump();
    auto *sv = static_cast<ui::ScrollView *>(h.sidebar().child(0));
    REQUIRE(sv != nullptr);
    sv->scrollBy(10000);
    pump();
    const float scrolled = sv->scrollOffset();
    REQUIRE(scrolled > 100);
    // The last row fully inside the viewport: clicking it opens it.
    const ui::RectF view   = sv->windowRect();
    ui::View       *target = nullptr;
    for (ConvRef c : h.sidebar().order()) {
        ui::View *r = const_cast<ui::View *>(h.sidebar().rowView(c));
        if (!r)
            continue;
        const ui::RectF rr = r->windowRect();
        if (rr.y >= view.y + 8 && rr.y + rr.h <= view.y + view.h - 8)
            target = r;
    }
    REQUIRE(target != nullptr);
    const ui::RectF tr = target->windowRect();
    auto           *hk = app().platform().testHooks();
    REQUIRE(hk != nullptr);
    hk->injectPointerMove(h.win->native(), {tr.x + tr.w / 2, tr.y + tr.h / 2});
    hk->injectButton(h.win->native(), plat::Button::Left, true);
    hk->injectButton(h.win->native(), plat::Button::Left, false);
    pump();
    CHECK(sv->scrollOffset() > 0);
    CHECK(sv->scrollOffset() >= scrolled - 60); // a small ensureVisible nudge is fine
    // A channel outside the relevance window has no row: selecting it rebuilds
    // the list just before revealing it, which must not jump to the top.
    shell::Sidebar::Filters f;
    f.relevantDays = 1;
    h.sidebar().setFilters(f);
    pump();
    sv->scrollBy(10000);
    pump();
    REQUIRE(sv->scrollOffset() > 0);
    h.sh->open(h.conv("C0RANDOM"));
    pump();
    CHECK(sv->scrollOffset() > 0);
    // ...and the reveal still happens, once the new row has a frame.
    const ui::View *opened = h.sidebar().rowView(h.conv("C0RANDOM"));
    REQUIRE(opened != nullptr);
    const ui::RectF orr = opened->windowRect(), vr = sv->windowRect();
    CHECK(orr.h > 0);
    CHECK(orr.y >= vr.y);
    CHECK(orr.y + orr.h <= vr.y + vr.h);
}

TEST("sidebar: keyboard focus on a row survives a rebuild") {
    Harness h;
    h.sh->open(h.conv("C0GENERAL"));
    pump();
    auto row = [&] { return const_cast<ui::View *>(h.sidebar().rowView(h.conv("C0GENERAL"))); };
    ui::View *before = row();
    REQUIRE(before != nullptr);
    h.win->setFocus(before, true); // as if reached with Tab: the ring shows
    // Synchronous: a filter change rebuilds the rows at once. (The count, not
    // the row's address: a new row can be allocated where the old one was.)
    int                     rebuilt = h.sidebar().rebuildCount();
    shell::Sidebar::Filters f;
    f.relevantDays = 1;
    h.sidebar().setFilters(f);
    CHECK(h.sidebar().rebuildCount() > rebuilt); // the rows were recreated
    pump();
    REQUIRE(row() != nullptr);
    CHECK(h.win->focusView() == row());
    CHECK(h.win->focusVisible());
    // Deferred: rebuildSoon() after the click that asked for it.
    rebuilt = h.sidebar().rebuildCount();
    h.sidebar().showAllChannels();
    REQUIRE(until([&] { return h.sidebar().rebuildCount() > rebuilt; }));
    pump();
    REQUIRE(row() != nullptr);
    CHECK(h.win->focusView() == row());
    CHECK(h.win->focusVisible());
}

TEST("sidebar: bot DMs live under Agents & apps, which Settings can hide") {
    Harness       h;
    const UserRef bot = h.store.findUser("U0DEPLOY"); // the fixture's Deploybot
    REQUIRE(bot != kNoUser);
    CHECK(h.store.user(bot).bot);
    Conversation c;
    c.id     = "D0BOT";
    c.kind   = ConvKind::Dm;
    c.dmUser = bot;
    h.store.addConversation(std::move(c));
    h.sidebar().rebuild();
    CHECK_STR(
        joined(h.sidebar().sectionTitles()),
        "Activity|Threads|Starred|Channels|Direct messages|Agents & apps"
    );
    h.settings.showAgentsApps = false;
    h.sh->applySettings();
    CHECK_STR(
        joined(h.sidebar().sectionTitles()), "Activity|Threads|Starred|Channels|Direct messages"
    );
}

TEST("sidebar: a DM whose peer was deactivated is not listed") {
    Harness    h;
    // A reinstalled app leaves its old, deactivated bot users behind, each
    // with a DM the service keeps returning.
    const auto dm = [&](const char *id, const char *user, bool deleted, bool placeholder) {
        User u;
        u.id            = user;
        u.name          = "roomote";
        u.displayName   = "Roomote";
        u.bot           = true;
        u.deleted       = deleted;
        u.placeholder   = placeholder;
        const UserRef r = h.store.addUser(std::move(u));
        Conversation  c;
        c.id     = id;
        c.kind   = ConvKind::Dm;
        c.dmUser = r;
        c.unread = 1; // unread keeps a DM listed, unless its peer is gone
        return h.store.addConversation(std::move(c));
    };
    const ConvRef live = dm("D0LIVE", "U0ROOMOTE", false, false);
    const ConvRef dead = dm("D0DEAD", "U0ROOMOTEX", true, false);
    h.sidebar().rebuild();
    CHECK(h.sidebar().rowState(live).exists);
    CHECK_FALSE(h.sidebar().rowState(dead).exists);
    // A peer known only by id is let through until its record arrives.
    const ConvRef pending = h.store.addConversation([&] {
        Conversation c;
        c.id     = "D0PENDING";
        c.kind   = ConvKind::Dm;
        c.dmUser = h.store.internUser("U0NOTLOADED");
        c.unread = 1;
        return c;
    }());
    h.sidebar().rebuild();
    CHECK(h.sidebar().rowState(pending).exists);
}

TEST("sidebar footer: the presence toggle flips at once and settles on the service's answer") {
    Harness               h;
    shell::SidebarFooter &f = h.sidebar().footer();
    CHECK_FALSE(f.showsHidden());
    CHECK(f.toggle()->tooltip().find("no official Slack app is connected") != std::string::npos);
    f.togglePresence();
    CHECK(f.showsHidden()); // optimistic
    REQUIRE(until([&] { return h.backend.selfPresence().manualAway; }));
    CHECK(f.showsHidden());
    CHECK(f.toggle()->tooltip().find("Hidden") == 0);
    f.togglePresence(); // and visible again
    CHECK_FALSE(f.showsHidden());
    REQUIRE(until([&] { return !h.backend.selfPresence().manualAway; }));
    CHECK_FALSE(f.showsHidden());
    CHECK(f.toggle()->tooltip().find("no official Slack app is connected") != std::string::npos);
    CHECK_STR(f.avatarButton()->tooltip(), "Profile & status");
}

TEST("sidebar footer: a presence change the service refuses says why and settles back") {
    Harness h;
    h.backend.presenceError = "missing_scope";
    shell::SidebarFooter &f = h.sidebar().footer();
    f.togglePresence();
    CHECK_FALSE(f.showsHidden());
    CHECK(h.sh->errorBanner()->visible());
    CHECK_STR(
        h.sh->errorBanner()->text(),
        "Could not change presence: missing_scope \xE2\x80\x94 sign in to this workspace again "
        "to grant the new permission"
    );
}

TEST("sidebar footer: the presence tooltip says what the presence link is doing") {
    using PresenceLink = Backend::PresenceLink;
    Harness               h;
    shell::SidebarFooter &f   = h.sidebar().footer();
    // The fake workspace's self presence is "away for want of a connected client".
    const auto            tip = [&](PresenceLink l) {
        h.backend.link = l;
        f.refresh();
        return f.toggle()->tooltip();
    };
    CHECK_STR(
        tip(PresenceLink::Off),
        "Visible \xE2\x80\x94 but you appear away while no official Slack app is connected. "
        "MSGA can keep you active: Settings \xE2\x86\x92 System \xE2\x86\x92 Presence."
    );
    CHECK_STR(
        tip(PresenceLink::Idle),
        "Away \xE2\x80\x94 you haven't used MSGA for a while. Any click or keystroke makes you "
        "active again (Settings \xE2\x86\x92 System \xE2\x86\x92 Presence)."
    );
    const std::string connecting = "Visible \xE2\x80\x94 connecting so you appear active "
                                   "without the official Slack app\xE2\x80\xA6";
    CHECK_STR(tip(PresenceLink::Connecting), connecting);
    CHECK_STR(tip(PresenceLink::Active), connecting); // Slack registers it a beat later
    CHECK_STR(
        tip(PresenceLink::Unavailable),
        "Visible \xE2\x80\x94 but you appear away while no official Slack app is connected. "
        "MSGA can't hold your presence on this workspace."
    );
}

TEST("presence: Settings picks the link's mode, and input reaches it (throttled)") {
    Harness h;
    // Settings → System → Presence: 0 = while running (the default).
    CHECK(h.backend.mode == Backend::PresenceMode::WhileRunning);
    h.settings.presence = 1;
    h.sh->applySettings();
    CHECK(h.backend.mode == Backend::PresenceMode::WhileUsing);
    h.settings.presence = 2;
    h.sh->applySettings();
    CHECK(h.backend.mode == Backend::PresenceMode::Native);
    // Real input (a click, a key) is noted once per 20 s.
    auto     *hooks  = app().platform().testHooks();
    const int before = h.backend.activity;
    hooks->injectPointerMove(h.win->native(), {600, 400});
    hooks->injectButton(h.win->native(), plat::Button::Left, true);
    hooks->injectButton(h.win->native(), plat::Button::Left, false);
    pump();
    CHECK(h.backend.activity == before + 1);
    hooks->injectKey(h.win->native(), plat::Key::F, true);
    hooks->injectKey(h.win->native(), plat::Key::F, false);
    pump();
    CHECK(h.backend.activity == before + 1);
}

TEST("parallel-usage banner: shown on contention, stays until closed") {
    Harness   h;
    ui::View *b = h.sh->parallelUsageBanner();
    REQUIRE(b != nullptr);
    CHECK_FALSE(b->visible());
    h.sh->showParallelUsage();
    pump();
    CHECK(b->visible());
    REQUIRE(b->childCount() == 2);
    CHECK_STR(
        static_cast<ui::Label *>(b->child(0))->text(),
        "The same app keys are running on another device and keep interrupting your Slack "
        "connection. How to solve this?"
    );
    // No timeout, unlike the error banner.
    pump(200);
    CHECK(b->visible());
    auto *close = static_cast<ui::Clickable *>(b->child(1));
    REQUIRE(close->onClick);
    close->onClick();
    CHECK_FALSE(b->visible());
}

TEST("sidebar footer: the background-task cog turns while jobs run and lists them on hover") {
    Harness               h;
    shell::SidebarFooter &f   = h.sidebar().footer();
    ui::View             *cog = f.tasksIndicator();
    pump();
    CHECK_FALSE(cog->visible());
    CHECK_FALSE(f.tasksTurning());
    const int a = model::jobs().begin("Downloading report.pdf");
    pump();
    REQUIRE(cog->visible());
    CHECK(f.tasksTurning());
    // Left of the presence toggle, 8 px apart, the same 40 px square.
    const ui::RectF c = cog->windowRect(), t = f.toggle()->windowRect();
    CHECK(std::abs(c.x + c.w + 8 - t.x) < 0.5f);
    CHECK(c.w == 40 && c.h == 40 && c.y == t.y);
    // Hovering it: the count, then the jobs; it follows the list.
    auto *hooks = app().platform().testHooks();
    hooks->injectPointerMove(h.win->native(), {c.x + 20, c.y + 20});
    pump();
    REQUIRE(f.tasksPopup() != nullptr);
    CHECK_STR(
        f.tasksPopup()->accessibleName(), "1 background task running\nDownloading report.pdf"
    );
    CHECK(f.tasksPopup()->windowRect().y + f.tasksPopup()->height() <= c.y); // above it
    const int b = model::jobs().begin("Copying photo.png");
    pump();
    CHECK_STR(
        f.tasksPopup()->accessibleName(),
        "2 background tasks running\nDownloading report.pdf\nCopying photo.png"
    );
    model::jobs().end(a);
    pump();
    CHECK_STR(f.tasksPopup()->accessibleName(), "1 background task running\nCopying photo.png");
    // Leaving it hides the list.
    hooks->injectPointerMove(h.win->native(), {600, 300});
    pump();
    CHECK(f.tasksPopup() == nullptr);
    hooks->injectPointerMove(h.win->native(), {c.x + 20, c.y + 20});
    pump();
    REQUIRE(f.tasksPopup() != nullptr);
    // The last job ends: the cog, its list and the animation go.
    model::jobs().end(b);
    pump();
    CHECK_FALSE(cog->visible());
    CHECK(f.tasksPopup() == nullptr);
    CHECK_FALSE(f.tasksTurning());
    hooks->injectPointerMove(h.win->native(), {600, 300});
    pump();
}

TEST("status dialog: a suggestion fills it; Save sets the status, Clear status clears it") {
    Harness h;
    auto   *d = shell::StatusDialog::show(*h.win, h.ctx);
    pump();
    d->applyPreset(3); // Vacationing, don't clear
    CHECK_STR(d->emoji(), "palm_tree");
    CHECK_STR(d->text().text(), "Vacationing");
    CHECK(d->expiry(1000) == 0);
    d->clearAfter().setSelected(2); // 1 hour
    CHECK(d->expiry(1000) == 1000 + 3600);
    d->save();
    REQUIRE(until([&] { return h.store.user(h.store.me).statusEmoji == "palm_tree"; }));
    CHECK_STR(h.store.user(h.store.me).statusText, "Vacationing");
    auto *d2 = shell::StatusDialog::show(*h.win, h.ctx); // prefilled with what is set
    pump();
    CHECK_STR(d2->text().text(), "Vacationing");
    d2->clearStatus();
    REQUIRE(until([&] { return h.store.user(h.store.me).statusEmoji.empty(); }));
    // A refusal says why, with a re-sign-in hint for a missing scope.
    h.backend.statusError = "missing_scope";
    auto       *d3        = shell::StatusDialog::show(*h.win, h.ctx);
    std::string banner;
    d3->onError = [&](const std::string &m) { banner = m; };
    pump();
    d3->applyPreset(3);
    d3->save();
    REQUIRE(until([&] { return !banner.empty(); }));
    CHECK_STR(
        banner,
        "Could not set status: missing_scope \xE2\x80\x94 sign in to this workspace again to "
        "grant the new permission"
    );
}

TEST("profile dialog: shows my profile and saves only a change") {
    Harness h;
    auto   *d = shell::ProfileDialog::show(*h.win, h.ctx, h.sh->avatars());
    REQUIRE(until([&] { return !d->email().text().empty(); }));
    CHECK_STR(d->name().text(), "Alex Kim");
    d->name().setText("Alex K.");
    d->save();
    REQUIRE(until([&] { return h.store.user(h.store.me).displayName == "Alex K."; }));
}

// ── Header and tabs ─────────────────────────────────────────────────────────

TEST("header: channel members and star, a DM's avatar, huddles only where the service has them") {
    Harness            h;
    shell::ConvHeader &hd = h.sh->header();
    CHECK_STR(hd.title()->text(), "#design");
    CHECK(hd.members()->visible());
    CHECK_STR(hd.memberCount()->text(), "9");
    CHECK_STR(hd.members()->tooltip(), "View members");
    CHECK_STR(hd.star()->tooltip(), "Unstar conversation");
    CHECK_STR(hd.search()->tooltip(), "Search messages");
    CHECK_FALSE(hd.huddle()->visible());
    h.backend.huddles = true;
    hd.refresh();
    CHECK(hd.huddle()->visible());
    h.sh->open(h.conv("D0JONAS"));
    pump();
    CHECK_STR(hd.title()->text(), "Jonas Weber");
    CHECK_FALSE(hd.members()->visible());
    CHECK_STR(hd.star()->tooltip(), "Star conversation");
}

TEST("tabs: the canvas's title, or \"Add canvas\"") {
    Harness h;
    CHECK_STR(h.sh->tabs().tabText(0), "Messages");
    CHECK_STR(h.sh->tabs().tabText(1), "Design crit \xE2\x80\x94 week 38");
    h.sh->open(h.conv("C0ENG"));
    pump();
    CHECK_STR(h.sh->tabs().tabText(1), "Add canvas");
    CHECK(h.sh->tabs().tab(1)->visible());
}

TEST("tabs: Files where the service lists them; Bookmarks while there are any") {
    Harness          h;
    shell::ConvTabs &tabs = h.sh->tabs();
    CHECK_STR(tabs.tabText(shell::ConvTabs::kFiles), "Files");
    CHECK(tabs.tab(shell::ConvTabs::kFiles)->visible());
    CHECK_STR(tabs.tabText(shell::ConvTabs::kBookmarks), "Bookmarks");
    REQUIRE(until([&] { return tabs.tab(shell::ConvTabs::kBookmarks)->visible(); }));
    const std::vector<ui::MenuItem> items = h.sh->bookmarkItems();
    REQUIRE(items.size() == 2);
    CHECK_STR(items[0].label, "\xF0\x9F\x8E\xA8 Atlas 2.0 in Figma"); // :art:
    CHECK_STR(items[0].hint, "figma.com");
    CHECK_STR(items[1].label, "https://docs.lumen.studio/atlas?tab=1"); // no title
    CHECK_STR(items[1].hint, "docs.lumen.studio");
    CHECK(items[1].icon == uint16_t(gfx::Icon::Link));
    // The tab opens a menu of them; it doesn't become the active tab.
    tabs.tab(shell::ConvTabs::kBookmarks)->onClick();
    pump();
    CHECK(tabs.active() == shell::ConvTabs::kMessages);
    REQUIRE(h.win->topPopup() != nullptr);
    h.win->topPopup()->close();
    pump();
    std::string opened;
    h.ctx.openUrl = [&](const std::string &u) { opened = u; };
    h.sh->openBookmark(0);
    CHECK_STR(opened, "https://www.figma.com/file/atlas");
    // Too narrow for every tab's text: Files and Bookmarks keep their icons.
    CHECK_FALSE(tabs.compact());
    CHECK_STR(tabs.tab(shell::ConvTabs::kFiles)->tooltip(), "");
    const ui::RectF wide = tabs.frame();
    tabs.setFrame({wide.x, wide.y, 420, wide.h});
    tabs.layout();
    CHECK(tabs.compact());
    CHECK_STR(tabs.tab(shell::ConvTabs::kFiles)->tooltip(), "Files");
    CHECK_STR(tabs.tab(shell::ConvTabs::kBookmarks)->tooltip(), "Bookmarks");
    tabs.setFrame(wide);
    tabs.layout();
    CHECK_FALSE(tabs.compact());
    // A conversation without bookmarks has no such tab.
    h.sh->open(h.conv("C0ENG"));
    pump();
    CHECK_FALSE(tabs.tab(shell::ConvTabs::kBookmarks)->visible());
    CHECK(tabs.tab(shell::ConvTabs::kFiles)->visible());
    // Back: known already, shown at once.
    h.sh->open(h.conv("C0DESIGN"));
    CHECK(tabs.tab(shell::ConvTabs::kBookmarks)->visible());
}

TEST("files: the tab lists the conversation's files newest first; a click opens one") {
    Harness       h;
    const ConvRef general = h.conv("C0GENERAL");
    h.sh->open(general);
    pump();
    std::string opened;
    h.ctx.openUrl = [&](const std::string &u) { opened = u; };
    h.sh->tabs().tab(shell::ConvTabs::kFiles)->onClick();
    shell::FilesPage &fp = h.sh->filesPage();
    CHECK(fp.visible());
    CHECK(h.sh->tabs().active() == shell::ConvTabs::kFiles);
    CHECK_FALSE(h.sh->composer().visible());
    REQUIRE(until([&] { return fp.rowCount() >= 2; }));
    // The CSV came 45 minutes after the dashboard picture.
    size_t csv = fp.rowCount(), png = fp.rowCount();
    for (size_t i = 0; i < fp.rowCount(); ++i) {
        if (fp.file(i).name == "signups-week-37.csv")
            csv = i;
        if (fp.file(i).name == "atlas-dashboard.png")
            png = i;
    }
    REQUIRE(csv < png);
    REQUIRE(png < fp.rowCount());
    CHECK(fp.rowText(csv).rfind("signups-week-37.csv\n", 0) == 0);
    CHECK(fp.rowText(csv).find(" \xC2\xB7 ") != std::string::npos);
    fp.activate(csv); // no preview: the file itself (the demo's local copy)
    CHECK(opened.find("signups-week-37.csv") != std::string::npos);
#ifdef MSGA_HAVE_MESSAGES
    opened.clear();
    fp.activate(png); // a picture: the file viewer
    pump();
    CHECK(h.win->topPopup() != nullptr);
    CHECK(opened.empty());
    h.win->topPopup()->close();
    pump();
    // The hovered row's button goes to the message with the file.
    const auto buttonIn = [](auto &self, ui::View *v) -> ui::View * {
        if (v->accessibleName() == "Go to message")
            return v;
        for (size_t i = 0; i < v->childCount(); ++i)
            if (ui::View *f = self(self, v->child(i)))
                return f;
        return nullptr;
    };
    ui::View *goTo = buttonIn(buttonIn, &fp);
    REQUIRE(goTo != nullptr);
    CHECK_FALSE(goTo->visible());
    const ui::RectF row = goTo->parent()->windowRect();
    app().platform().testHooks()->injectPointerMove(h.win->native(), {row.x + 80, row.y + 10});
    pump();
    CHECK(goTo->visible());
    model::Ts shared = 0;
    for (const auto &m : h.store.conversation(general).messages)
        for (const auto &f : m.files())
            if (f.name == "atlas-dashboard.png")
                shared = m.ts;
    REQUIRE(shared != 0);
    model::Ts  jumped = 0, jumpedThread = 0;
    const auto openMessage = h.ctx.openMessage;
    h.ctx.openMessage      = [&](ConvRef c, model::Ts ts, model::Ts thread) {
        jumped = ts, jumpedThread = thread;
        openMessage(c, ts, thread);
    };
    // A file opened meanwhile: the late answer doesn't take it away.
    fp.goToMessage(png);
    fp.activate(png);
    CHECK_FALSE(until([&] { return jumped != 0; }, 300));
    CHECK(fp.visible());
    REQUIRE(h.win->topPopup() != nullptr);
    h.win->topPopup()->close();
    pump();
    // Two files asked for one after the other: the last one's message.
    fp.goToMessage(csv);
    fp.goToMessage(png);
    REQUIRE(until([&] { return jumped != 0; }));
    CHECK(jumped == shared);
    CHECK(jumpedThread == 0);
    CHECK_FALSE(fp.visible());
    CHECK(h.sh->tabs().active() == shell::ConvTabs::kMessages);
    CHECK(h.sh->composer().visible());
    // Back with the pointer elsewhere: the row it left hovered has no button.
    app().platform().testHooks()->injectPointerMove(h.win->native(), {20, 400});
    pump();
    model::Message reply;
    reply.ts       = h.store.conversation(general).messages.back().ts + 1000000;
    reply.threadTs = shared;
    reply.user     = h.store.me;
    model::File inThread;
    inThread.id   = "FREPLY";
    inThread.name = "in-thread.txt";
    reply.extras().files.push_back(inThread);
    const model::Ts replyTs = reply.ts;
    h.store.addMessage(general, std::move(reply));
    h.sh->showTab(shell::ConvTabs::kFiles);
    goTo = buttonIn(buttonIn, &fp); // the page loaded again: new rows
    REQUIRE(goTo != nullptr);
    CHECK_FALSE(goTo->visible());
    // A file in a reply: the reply, in its thread.
    REQUIRE(until([&] { return !fp.loading() && fp.file(0).id == "FREPLY"; }));
    fp.goToMessage(0);
    REQUIRE(until([&] { return jumped != shared; }));
    CHECK(jumped == replyTs);
    CHECK(jumpedThread == shared);
    CHECK(h.sh->threadOpen());
    h.sh->showTab(shell::ConvTabs::kFiles);
    REQUIRE(until([&] { return fp.rowCount() >= 2; }));
#endif
    // Back to Messages.
    h.sh->showTab(shell::ConvTabs::kMessages);
    CHECK_FALSE(fp.visible());
    CHECK(h.sh->composer().visible());
    // A conversation where nothing was shared says so.
    ConvRef none = model::kNoConv;
    for (ConvRef c = 0; c < h.store.conversationCount() && none == model::kNoConv; ++c) {
        const auto &cv = h.store.conversation(c);
        if (cv.kind != model::ConvKind::Channel)
            continue;
        bool files = false;
        for (const auto &m : cv.messages)
            files = files || !m.files().empty();
        for (const auto &t : cv.threads)
            for (const auto &m : t.replies)
                files = files || !m.files().empty();
        if (!files)
            none = c;
    }
    REQUIRE(none != model::kNoConv);
    h.sh->open(none);
    pump();
    h.sh->showTab(shell::ConvTabs::kFiles);
    REQUIRE(until([&] { return !fp.loading(); }));
    CHECK(fp.rowCount() == 0);
    CHECK_STR(fp.statusText(), "No files have been shared here yet.");
}

// The canvas tab: the fixture's canvas as editable
// markdown text, created on the first save, saved whole, deleted.
TEST("canvas: the channel's canvas loads as a title over its markdown body") {
    Harness h;
    h.sh->showCanvas(true);
    shell::CanvasPage &cp = h.sh->canvasPage();
    REQUIRE(until([&] { return !cp.body().empty(); }));
    CHECK_STR(cp.title().text(), "Design crit \xE2\x80\x94 week 38");
    const std::string &t = cp.body().text();
    CHECK(t.find("## Decisions\n- Proposal B ships.") != std::string::npos);
    CHECK(t.find("1. Mira \xE2\x80\x94 add the skip link") != std::string::npos);
    CHECK(t.find("| Step | Drop-off today | Target |\n| --- | --- | --- |") != std::string::npos);
    CHECK(t.find("> Do we keep the illustration") != std::string::npos);
    CHECK(cp.menuButton()->visible());
    // Formats survive into canvas markdown.
    const std::string md = shell::canvas::markdown(cp.body());
    CHECK(md.find("- **Proposal B ships.** Three onboarding") != std::string::npos);
    CHECK(md.find("[#design](https://lumen.studio/design)") != std::string::npos);
    CHECK(md.find("## Decisions\n\n- **Proposal B") != std::string::npos);
}

TEST("canvas: reads formatted until clicked into, then edits its markdown there") {
    Harness h;
    h.sh->showCanvas(true);
    shell::CanvasPage &cp = h.sh->canvasPage();
    REQUIRE(until([&] { return !cp.body().empty(); }));
    pump();
    CHECK_FALSE(cp.editing());
    CHECK(cp.reader().visible());
    CHECK_FALSE(cp.body().visible());
    // The reading view's text: headings, list items and table cells
    // without their markdown.
    std::vector<ui::View *>    texts;
    prim::Fn<void(ui::View *)> walk = [&](ui::View *v) {
        if (v->role() == ui::Role::Text)
            texts.push_back(v);
        for (size_t i = 0; i < v->childCount(); ++i)
            walk(v->child(i));
    };
    walk(&cp.reader());
    auto find = [&](std::string_view s) -> ui::View * {
        for (ui::View *v : texts)
            if (v->accessibleName() == s)
                return v;
        return nullptr;
    };
    ui::View *heading = find("Decisions");
    REQUIRE(heading != nullptr);
    CHECK(find("Drop-off today") != nullptr);
    CHECK(find("under 15%") != nullptr);
    CHECK(find("\xE2\x80\xA2") != nullptr); // a bullet
    for (ui::View *v : texts) {
        CHECK(v->accessibleName().find("## ") != 0);
        CHECK(v->accessibleName().find('|') == std::string::npos);
        CHECK(v->accessibleName().find("- ") != 0);
    }
    // A click on the heading edits the text there: its line, past "## ".
    plat::TestHooks *hk = app().platform().testHooks();
    const ui::RectF  r  = heading->windowRect();
    hk->injectPointerMove(h.win->native(), {r.x + 2, r.y + r.h / 2});
    hk->injectButton(h.win->native(), plat::Button::Left, true);
    hk->injectButton(h.win->native(), plat::Button::Left, false);
    pump();
    CHECK(cp.editing());
    CHECK(cp.body().visible());
    CHECK_FALSE(cp.reader().visible());
    CHECK(cp.body().focused());
    CHECK(cp.body().caret() == cp.body().text().find("## Decisions") + 3);
    // Escape reads again, the text unchanged.
    hk->injectKey(h.win->native(), plat::Key::Escape, true);
    hk->injectKey(h.win->native(), plat::Key::Escape, false);
    pump();
    CHECK_FALSE(cp.editing());
    CHECK(cp.reader().visible());
    CHECK(cp.body().text().find("## Decisions\n- Proposal B ships.") != std::string::npos);
}

TEST("canvas: \"Add canvas\" creates it on the first save, then the tab names it") {
    Harness       h;
    const ConvRef eng = h.conv("C0ENG");
    h.sh->open(eng);
    pump();
    h.sh->showCanvas(true);
    shell::CanvasPage &cp = h.sh->canvasPage();
    CHECK(cp.body().empty());
    CHECK_FALSE(cp.menuButton()->visible());
    cp.title().setText("Launch notes");
    cp.body().insertHtml("<p><b>Ship</b> on Friday</p><p>- check the docs</p>");
    cp.flushPendingSave();
    REQUIRE(until([&] { return h.store.conversation(eng).canvasTitle == "Launch notes"; }));
    CHECK_FALSE(h.store.conversation(eng).canvasId.empty());
    CHECK(cp.menuButton()->visible());
    pump();
    CHECK_STR(h.sh->tabs().tabText(1), "Launch notes");
    // Read back from the backend, as Slack would serve it.
    cp.clear();
    h.sh->showCanvas(true);
    REQUIRE(until([&] { return !cp.body().empty(); }));
    CHECK_STR(cp.title().text(), "Launch notes");
    CHECK_STR(cp.body().text(), "Ship on Friday\n- check the docs");
    CHECK_STR(shell::canvas::markdown(cp.body()), "**Ship** on Friday\n\n- check the docs");
}

TEST("canvas: an edit replaces the document; \"Delete canvas\" goes back to \"Add canvas\"") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    h.sh->showCanvas(true);
    shell::CanvasPage &cp = h.sh->canvasPage();
    REQUIRE(until([&] { return !cp.body().empty(); }));
    cp.body().setText("Just this");
    h.sh->showCanvas(false); // a tab switch saves
    std::string html;
    REQUIRE(until([&] {
        h.backend.loadCanvasContent(
            h.store.conversation(design).canvasId, [&](std::string s, std::string) { html = s; }
        );
        pump(3);
        return html.find(">Just this</p>") != std::string::npos;
    }));
    h.sh->showCanvas(true);
    REQUIRE(until([&] { return cp.body().text() == "Just this"; }));
    cp.confirmDelete();
    auto *dlg = static_cast<ui::Dialog *>(h.win->topPopup());
    REQUIRE(dlg != nullptr);
    dlg->accept();
    REQUIRE(until([&] { return h.store.conversation(design).canvasId.empty(); }));
    pump();
    CHECK_STR(h.sh->tabs().tabText(1), "Add canvas");
    CHECK(cp.body().empty());
    CHECK_FALSE(cp.menuButton()->visible());
}

// Issue #200: a save the sign-in can never make retried every 2.5 s, so
// the 5 s error banner came back for good.
TEST("canvas: an edit this sign-in can't make goes read-only, no retries, one banner") {
    Harness h;
    h.backend.canvasEditError = "not_allowed_token_type";
    h.sh->showCanvas(true);
    shell::CanvasPage &cp = h.sh->canvasPage();
    REQUIRE(until([&] { return !cp.body().empty(); }));
    cp.body().setText("Just this");
    h.sh->showCanvas(false); // a tab switch saves
    REQUIRE(until([&] { return h.sh->errorBanner()->visible(); }));
    CHECK_STR(h.sh->errorBanner()->text(), "Canvas edit failed: not_allowed_token_type");
    CHECK(cp.notice()->visible());
    CHECK_FALSE(cp.body().enabled());
    const int edits = h.backend.canvasEdits;
    CHECK(edits >= 1);
    h.sh->hideError(); // the banner's close button
    CHECK_FALSE(h.sh->errorBanner()->visible());
    // Past an autosave delay: nothing goes out again, the banner stays closed.
    until([] { return false; }, 3000);
    CHECK(h.backend.canvasEdits == edits);
    CHECK_FALSE(h.sh->errorBanner()->visible());
}

TEST("canvas: a failing save retries without raising the banner again") {
    Harness h;
    h.backend.canvasEditError = "internal_error";
    h.sh->showCanvas(true);
    shell::CanvasPage &cp = h.sh->canvasPage();
    REQUIRE(until([&] { return !cp.body().empty(); }));
    cp.body().setText("Just this");
    h.sh->showCanvas(false);
    REQUIRE(until([&] { return h.sh->errorBanner()->visible(); }));
    CHECK_FALSE(cp.notice()->visible()); // still editable: it retries
    const int edits = h.backend.canvasEdits;
    h.sh->hideError();
    REQUIRE(until([&] { return h.backend.canvasEdits > edits; }, 4000));
    pump();
    CHECK_FALSE(h.sh->errorBanner()->visible());
}

TEST("header: the members popup lists the channel's people, sorted, me marked") {
    Harness h;
    h.sh->header().openMembers({900, 40, 40, 28});
    pump();
    ui::Popup *p = h.win->topPopup();
    REQUIRE(p != nullptr);
    prim::Fn<bool(ui::View *, std::string_view)> has = [&](ui::View *v, std::string_view s) {
        if (v->accessibleName() == s)
            return true;
        for (size_t i = 0; i < v->childCount(); ++i)
            if (has(v->child(i), s))
                return true;
        return false;
    };
    REQUIRE(until([&] { return has(p, "Alex Kim (you)"); }));
    CHECK(has(p, "Jonas Weber"));
}

namespace {
bool hasText(ui::View *v, std::string_view s) {
    if (v->accessibleName() == s)
        return true;
    for (size_t i = 0; i < v->childCount(); ++i)
        if (hasText(v->child(i), s))
            return true;
    return false;
}
} // namespace

TEST("header: the clickable parts — members button, group avatars, star, huddle, search") {
    Harness            h;
    shell::ConvHeader &hd = h.sh->header();
    // The members button opens the member list under it.
    REQUIRE(hd.members()->onClick != nullptr);
    hd.members()->onClick();
    pump();
    REQUIRE(h.win->topPopup() != nullptr);
    REQUIRE(until([&] { return hasText(h.win->topPopup(), "9 members"); }));
    h.win->topPopup()->close();
    pump();
    // The star toggles the conversation's star.
    const ConvRef design = h.conv("C0DESIGN");
    CHECK(h.store.conversation(design).starred);
    hd.star()->onClick();
    REQUIRE(until([&] { return !h.store.conversation(design).starred; }));
    CHECK_STR(hd.star()->tooltip(), "Star conversation");
    // The huddle button hands a channel off to its /huddle/ link, a DM to the
    // conversation.
    std::string opened;
    h.ctx.openUrl     = [&](const std::string &u) { opened = u; };
    h.backend.huddles = true;
    hd.refresh();
    hd.huddle()->onClick();
    CHECK_STR(opened, "https://app.slack.com/huddle/T0LUMEN/C0DESIGN");
    // The search button is the hook Shell routes to its message search.
    bool searched = false;
    hd.onSearch   = [&] { searched = true; };
    hd.search()->onClick();
    CHECK(searched);
    // A group DM's stacked avatars are its members button, with a hand cursor.
    h.sh->open(h.conv("G0TRIO"));
    pump();
    CHECK_FALSE(hd.members()->visible());
    REQUIRE(hd.avatar()->visible());
    CHECK(hd.avatar()->cursorAt({1, 1}) == uint8_t(plat::Cursor::Hand));
    hd.avatar()->onClick();
    pump();
    REQUIRE(h.win->topPopup() != nullptr);
    REQUIRE(until([&] { return hasText(h.win->topPopup(), "3 members"); }));
    h.win->topPopup()->close();
    pump();
    hd.huddle()->onClick();
    CHECK_STR(opened, "https://app.slack.com/client/T0LUMEN/G0TRIO");
    // A DM's single avatar is not a button (the pointer stays an arrow).
    h.sh->open(h.conv("D0JONAS"));
    pump();
    CHECK(hd.avatar()->cursorAt({1, 1}) == uint8_t(plat::Cursor::Arrow));
    hd.avatar()->onClick();
    pump();
    CHECK(h.win->topPopup() == nullptr);
}

TEST("header: the members popup says why the list couldn't load") {
    Harness h;
    h.backend.membersError = "ratelimited";
    h.sh->header().openMembers({900, 40, 40, 28});
    pump();
    ui::Popup *p = h.win->topPopup();
    REQUIRE(p != nullptr);
    REQUIRE(until([&] { return hasText(p, "Couldn't load the members (ratelimited)."); }));
}

TEST("header: the members popup grows to its list when the count was unknown") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    h.store.updateConversation(design, [](Conversation &c) { c.memberCount = 0; });
    shell::ConvHeader &hd = h.sh->header();
    hd.refresh();
    CHECK_FALSE(hd.memberCount()->visible());
    const ui::RectF anchor{900, 40, 40, 28};
    h.backend.holdMembers = true; // a loaded run could bring the list within the first pump
    hd.openMembers(anchor);
    pump();
    ui::Popup *p = h.win->topPopup();
    REQUIRE(p != nullptr);
    REQUIRE(h.backend.heldMembers != nullptr);
    const float loading = p->frame().h; // one row while the count is unknown
    h.backend.heldMembers();
    REQUIRE(until([&] { return hasText(p, "9 members"); }));
    // Six whole rows of 60 (the cap), still under the button and in the window.
    CHECK(until([&] { return std::fabs(p->frame().h - loading - 5 * 60) < 0.5f; }));
    CHECK(p->frame().y >= anchor.y + anchor.h);
    CHECK(p->frame().y + p->frame().h <= h.win->size().h);
    CHECK(p->frame().x + p->frame().w <= h.win->size().w);
}

TEST("header: the members popup matches titles; Up / Down stop at the ends, Enter opens") {
    Harness        h;
    model::UserRef opened = model::kNoUser;
    h.ctx.messageUser     = [&](model::UserRef u) { opened = u; };
    auto key              = [&](plat::Key k) {
        app().platform().testHooks()->injectKey(h.win->native(), k, true);
        app().platform().testHooks()->injectKey(h.win->native(), k, false);
        pump(2);
    };
    // "lead": Alex (Product lead) and Mira (Design lead), by name; typing
    // picks the first.
    auto open = [&] {
        h.sh->header().openMembers({900, 40, 40, 28});
        pump();
        REQUIRE(h.win->topPopup() != nullptr);
        REQUIRE(until([&] { return hasText(h.win->topPopup(), "9 members"); }));
        plat::Event te;
        te.type   = plat::EventType::TextInput;
        te.window = &h.win->native();
        te.text   = "lead";
        h.win->handle(te);
        pump(2);
        CHECK(hasText(h.win->topPopup(), "Mira Okafor"));
        CHECK_FALSE(hasText(h.win->topPopup(), "Jonas Weber"));
    };
    open();
    key(plat::Key::Up); // no wrap to the last match
    key(plat::Key::Enter);
    CHECK(opened == h.store.findUser("U0ALEX"));
    CHECK(h.win->topPopup() == nullptr);
    open();
    key(plat::Key::Down);
    key(plat::Key::Down); // stays on the last
    key(plat::Key::Enter);
    CHECK(opened == h.store.findUser("U0MIRA"));
}

TEST("people search key: label and handle, the title on request") {
    model::User u;
    u.id = "U1", u.name = "mira", u.displayName = "Mira Okafor", u.title = "Design Lead";
    CHECK_STR(screens::userSearchKey(u), "mira okafor mira");
    CHECK_STR(screens::userSearchKey(u, true), "mira okafor mira design lead");
    u.displayName.clear();
    CHECK_STR(screens::userSearchKey(u), "mira mira");
    // Both names, whichever shows (Settings → Names).
    u.realName    = "Mira Okafor";
    u.profileName = "Mimi";
    u.resolveName(false);
    CHECK_STR(screens::userSearchKey(u), "mimi mira okafor mira");
    u.resolveName(true);
    CHECK_STR(screens::userSearchKey(u), "mira okafor mimi mira");
}

// ── Thread panel ────────────────────────────────────────────────────────────

#ifdef MSGA_HAVE_MESSAGES
TEST("thread panel: the header buttons; the broadcast tick only where the service has it") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    const Ts      root   = h.backend.findTs(design, "Proposal B");
    h.sh->openThread(design, root);
    pump();
    auto *panel = static_cast<screens::ThreadPanel *>(h.sh->threadPanel());
    REQUIRE(panel);
    CHECK_STR(panel->muteButton()->tooltip(), "Mute thread");
    panel->toggleMuted();
    CHECK(h.store.threadMuted(design, root));
    CHECK_STR(panel->muteButton()->tooltip(), "Unmute thread");
    CHECK_FALSE(panel->broadcastShown()); // the fake backend can't broadcast replies
    shell::Composer *tc = h.sh->threadComposer();
    // Both composers' schedule chevrons follow the service.
    CHECK_FALSE(tc->scheduleVisible());
    CHECK_FALSE(h.composer().scheduleVisible());
    CHECK_STR(tc->edit().accessibleName(), "Reply in thread\xE2\x80\xA6");

    // A Slack workspace: ticked, the reply goes to the channel too, once.
    h.backend.broadcast = true;
    h.sh->closeThread();
    h.sh->openThread(design, root);
    pump();
    REQUIRE(panel->broadcastShown());
    CHECK_STR(panel->broadcast()->accessibleName(), "Also send to channel");
    panel->setBroadcastWanted(true);
    tc->edit().insertText("to all");
    CHECK(tc->send());
    CHECK(h.backend.broadcasts == 1);
    CHECK_FALSE(panel->broadcastWanted()); // one reply's worth
    // With files attached too.
    panel->setBroadcastWanted(true);
    REQUIRE(tc->addAttachments({MSGA_TEST_ASSETS "/images/blog-hero.png"}) == 1);
    CHECK(panel->broadcastWanted());
    CHECK(tc->send());
    CHECK(h.backend.fileBroadcasts == 1);
    CHECK(h.backend.broadcasts == 1);
    CHECK_FALSE(panel->broadcastWanted());
}
#endif

#ifdef MSGA_HAVE_MESSAGES
namespace {
ui::View *findView(ui::View *v, const prim::Fn<bool(ui::View *)> &match) {
    if (match(v))
        return v;
    for (size_t i = 0; i < v->childCount(); ++i)
        if (ui::View *f = findView(v->child(i), match))
            return f;
    return nullptr;
}
} // namespace

TEST("schedule send: the date-time picker, an hour out; a thread reply stays in its thread") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    const Ts      root   = h.backend.findTs(design, "Proposal B");
    h.sh->openThread(design, root);
    pump();
    shell::Composer *tc = h.sh->threadComposer();
    tc->edit().insertText("later");
    tc->openSchedule();
    pump();
    ui::Popup *p = h.win->topPopup();
    REQUIRE(p != nullptr);
    CHECK(hasText(p, "Send at"));
    auto *when = static_cast<ui::DateTimeField *>(findView(p, [](ui::View *v) {
        return v->role() == ui::Role::TextInput;
    }));
    REQUIRE(when != nullptr);
    const int64_t now = base::nowSecs();
    CHECK(when->value() >= now + 3600 - 60 && when->value() <= now + 3600);
    // Never under a minute out: stepping the hour back far stops there.
    // (From 23:00 on, an hour out is past midnight: the hour, at 0, can't
    // step back at all: the picker's sections stop at their bounds. The
    // all-day sweep below pins both cases at fixed times.)
    const int64_t initial = when->value();
    const bool    atZero  = base::localTime(initial).hour == 0;
    when->setSection(3); // the hour ("MMM d, yyyy h:mm AP")
    when->step(-5);
    CHECK(when->value() >= now + 60);
    if (atZero)
        CHECK(when->value() == initial);
    else
        CHECK(when->value() < now + 3600 - 60);
    when->setValue(now + 7200);
    const int64_t at       = when->value();
    auto         *schedule = static_cast<ui::Clickable *>(findView(p, [](ui::View *v) {
        return v->accessibleName() == "Schedule";
    }));
    REQUIRE(schedule != nullptr);
    schedule->activate();
    pump();
    CHECK(h.backend.scheduled.conv == design);
    CHECK(h.backend.scheduled.thread == root);
    CHECK(h.backend.scheduled.at == at);
    CHECK_STR(h.backend.scheduledText, "later");
    // Japanese: "yyyy年M月d日 APh:mm" — year first, the day
    // period before the hour.
    // (The date language: it follows a language change at once.)
    base::setDateLanguage("ja");
    base::setUse24h(false);
    ui::DateTimeField ja(ui::DateTimeField::Kind::DateTime);
    ja.setValue(base::fromLocal(2026, 9, 30, 20, 45));
    ja.setSection(0);
    ja.step(1);
    CHECK(ja.year() == 2027);
    ja.setSection(3);
    ja.step(1);
    CHECK(ja.hour() == 8);
    base::setDateLanguage("en");
}

TEST(
    "schedule send: the chevron follows the open workspace; files are refused; a failure "
    "gives the text back"
) {
    // The shell is built before a workspace is behind the proxy: switching
    // to one that schedules shows the chevrons, switching away hides them.
    Harness h;
    h.sh->openThread(h.conv("C0DESIGN"), h.backend.findTs(h.conv("C0DESIGN"), "Proposal B"));
    pump();
    shell::Composer &c  = h.composer();
    shell::Composer *tc = h.sh->threadComposer();
    CHECK_FALSE(c.scheduleVisible());
    h.backend.schedule = true;
    h.sh->workspaceChanged();
    CHECK(c.scheduleVisible());
    CHECK(tc->scheduleVisible());
    h.backend.schedule = false;
    h.sh->workspaceChanged();
    CHECK_FALSE(c.scheduleVisible());
    CHECK_FALSE(tc->scheduleVisible());
    h.backend.schedule = true;
    h.sh->workspaceChanged();

    auto scheduleNow = [&] {
        c.openSchedule();
        pump();
        ui::Popup *p = h.win->topPopup();
        REQUIRE(p != nullptr);
        auto *schedule = static_cast<ui::Clickable *>(findView(p, [](ui::View *v) {
            return v->accessibleName() == "Schedule";
        }));
        REQUIRE(schedule != nullptr);
        schedule->activate();
        pump();
    };

    // Attachments can't go with it: nothing is scheduled, nothing is lost.
    c.edit().insertText("with a file");
    REQUIRE(c.addAttachments({MSGA_TEST_ASSETS "/images/blog-hero.png"}) == 1);
    c.openSchedule();
    pump();
    CHECK(h.backend.scheduled.conv == kNoConv);
    CHECK(h.sh->errorBanner()->visible());
    CHECK_STR(
        h.sh->errorBanner()->text(), "Files can't be scheduled. Send them now or remove them first."
    );
    CHECK(c.attachments().size() == 1);
    CHECK_STR(c.edit().text(), "with a file");
    c.removeAttachment(0);

    // Scheduled: the composer empties.
    scheduleNow();
    CHECK(h.backend.scheduled.conv == h.conv("C0DESIGN"));
    CHECK(h.backend.scheduled.thread == 0);
    CHECK_STR(h.backend.scheduledText, "with a file");
    CHECK(c.edit().empty());

    // Refused by the service: the text comes back to be sent another way.
    h.backend.scheduleError = "time_in_past";
    c.edit().insertText("too late");
    scheduleNow();
    CHECK_STR(h.backend.scheduledText, "too late");
    CHECK_STR(c.edit().text(), "too late");
}

TEST(
    "scheduled messages: the sidebar entry shows only while something is scheduled; its "
    "page sends now or cancels"
) {
    Harness h;
    h.backend.schedule = true;
    h.sh->workspaceChanged();
    h.sidebar().rebuild();
    pump();
    const auto entries = [&] { return joined(h.sidebar().sectionTitles()); };
    CHECK(entries().find("Scheduled messages") == std::string::npos); // nothing scheduled

    const ConvRef               design = h.conv("C0DESIGN");
    const Ts                    root   = h.backend.findTs(design, "Proposal B");
    model::Store::ScheduledItem later, reply, unknown;
    later.id            = "S2";
    later.conv          = design;
    later.at            = base::nowSecs() + 7200;
    later.text          = "later";
    reply               = later;
    reply.id            = "S1";
    reply.at            = base::nowSecs() + 3600; // soonest: first
    reply.text          = "a reply";
    reply.thread        = root;
    unknown             = later;
    unknown.id          = "S3";
    unknown.at          = base::nowSecs() + 9000;
    unknown.threadKnown = false; // a token workspace's: no Send now
    h.store.setScheduled({later, reply, unknown});
    pump();
    CHECK(h.sidebar().scheduledShown());
    CHECK(entries().find("Scheduled messages") != std::string::npos);

    h.sh->showPage(shell::Shell::Page::Scheduled);
    pump();
    REQUIRE(h.sh->pageOpen(shell::Shell::Page::Scheduled));
    CHECK(h.sidebar().selectedNav() == shell::Sidebar::Nav::Scheduled);
    CHECK_FALSE(h.composer().visible());
    CHECK(h.backend.scheduledRefreshes == 1); // opening re-lists
    shell::ScheduledPage *p = h.sh->scheduledPage();
    REQUIRE(p->cardCount() == 3);
    CHECK_STR(p->whenText(0), "Sends " + base::formatDateTime(reply.at));
    CHECK(p->canSendNow(0));
    CHECK_FALSE(p->canSendNow(2));

    // Send now: unscheduled first, then posted to its thread.
    p->sendNow(0);
    pump();
    CHECK(h.backend.cancelled.size() == 1 && h.backend.cancelled[0] == "S1");
    const auto *replies = h.store.replies(design, root);
    REQUIRE(replies != nullptr);
    CHECK_STR(replies->back().text, "a reply");
    REQUIRE(p->cardCount() == 2);

    // A refused cancel keeps the card, clickable again.
    h.backend.cancelError = "not_allowed";
    p->cancel(0);
    pump();
    CHECK(p->cardCount() == 2);
    h.backend.cancelError.clear();
    p->cancel(0);
    pump();
    CHECK(h.backend.cancelled.size() == 3);
    REQUIRE(p->cardCount() == 1);
    p->cancel(0);
    pump();
    CHECK(p->cardCount() == 0);
    CHECK_STR(p->statusText(), "Messages you schedule will appear here until they're sent.");
    // Nothing left: the entry goes, even with its page still open.
    CHECK_FALSE(h.sidebar().scheduledShown());

    // Opening a conversation leaves the page.
    h.sh->open(design);
    pump();
    CHECK_FALSE(h.sh->pageOpen(shell::Shell::Page::Scheduled));
    CHECK(h.composer().visible());

    // A workspace that can't schedule never shows it.
    h.store.setScheduled({later});
    h.backend.schedule = false;
    h.sidebar().rebuild();
    pump();
    CHECK(entries().find("Scheduled messages") == std::string::npos);
}

// The picker's hour step at every time of day (the schedule popup's
// minimum a minute out, its value an hour out): it stops at the minimum, and
// at midnight, never wrapping into the day before.
TEST("schedule send: the picker's hour step, all day long") {
    base::setDateLanguage("en");
    const int64_t day = base::fromLocal(2026, 9, 30, 0, 0);
    for (int64_t now = day; now < day + 86400; now += 7 * 60 + 13) {
        ui::DateTimeField f(ui::DateTimeField::Kind::DateTime);
        f.setMinimumValue(now + 60);
        f.setValue(now + 3600);
        const int64_t initial = f.value();
        f.setSection(3); // the hour
        f.step(-5);
        const base::CivilTime t = base::localTime(initial);
        if (!CHECK(f.value() >= now + 60))
            std::fprintf(stderr, "  at %02d:%02d\n", t.hour, t.minute);
        if (t.hour == 0)
            CHECK(f.value() == initial); // past midnight: the hour is at its bound
        else if (!CHECK(f.value() < initial && f.value() >= initial - 5 * 3600))
            std::fprintf(stderr, "  at %02d:%02d\n", t.hour, t.minute);
    }
}

#endif

// ── Composer ────────────────────────────────────────────────────────────────

TEST("composer: the toolbar types the formatting markers; the send button lights with text") {
    Harness h;
    auto   &c = h.composer();
    auto   &e = c.edit();
    CHECK_STR(e.accessibleName(), "Message #design");
#ifdef __APPLE__
    CHECK_STR(
        c.button(Id::Bold)->tooltip(),
        "Bold (\xE2\x8C\x98"
        "B)"
    );
#else
    CHECK_STR(c.button(Id::Bold)->tooltip(), "Bold (Ctrl+B)");
#endif
    CHECK_STR(c.gifButton()->tooltip(), "Search GIFs"); // the fake backend's stand-in GIPHY
    h.backend.gifs = false;                             // no service, no key
    c.refreshTips();
    CHECK_STR(c.gifButton()->tooltip(), "Search GIFs \xE2\x80\x94 needs a GIPHY API key");
    CHECK_STR(c.mentionButton()->tooltip(), "Mention (@)");
    c.button(Id::Bold)->onClick();
    CHECK_STR(e.text(), "**");
    CHECK(e.caret() == 1);
    e.insertText("hi");
    CHECK_STR(c.mrkdwn(), "*hi*");
    CHECK(c.sendButton()->tint() == ui::C::AccentText);
    e.clear();
    c.button(Id::Quote)->onClick();
    CHECK_STR(e.text(), "> ");
    e.clear();
    CHECK(c.sendButton()->tint() == ui::C::DropArrow);
}

TEST("composer: the window's is disabled until a conversation opens; an embedded one is not") {
    Harness h(false);
    CHECK(!h.composer().enabled());
    h.sh->open(h.conv("C0DESIGN"));
    pump();
    CHECK(h.composer().enabled());
    // The forward dialog's: no target, a fixed placeholder, Send asks the host.
    shell::DraftStash drafts;
    shell::Composer   c(h.ctx, drafts);
    c.setPlaceholder("Add a message, if you'd like.");
    bool asked      = false;
    c.onSendRequest = [&] { return asked = true; };
    c.edit().insertText("note");
    CHECK(c.enabled());
    CHECK_STR(c.edit().accessibleName(), "Add a message, if you'd like.");
    CHECK(c.send());
    CHECK(asked);
    CHECK_STR(c.edit().text(), "note");
}

TEST("composer: a mention pill shows the name as Settings → Names does") {
    Harness      h;
    auto        &c    = h.composer();
    model::User &mira = h.store.user(h.store.findUser("U0MIRA"));
    mira.realName     = "Mira Okafor";
    mira.profileName  = "Mimi";
    for (const bool real : {true, false}) {
        h.store.setRealNames(real);
        const char *want = real ? "@Mira Okafor " : "@Mimi ";
        c.edit().clear();
        c.edit().focus();
        c.edit().insertText("@mi");
        pump();
        REQUIRE(c.pickList() != nullptr);
        c.pickList()->confirm();
        pump();
        CHECK_STR(c.edit().text(), want);
        CHECK_STR(c.mrkdwn(), "<@U0MIRA> ");
        // A draft or an edit coming back into the composer reads the same.
        c.edit().clear();
        shell::loadMrkdwn(c.edit(), h.store, "<@U0MIRA> ");
        CHECK_STR(c.edit().text(), want);
    }
}

TEST("composer: an edit reopens links as links, so saving sends them back as tokens") {
    Harness h;
    auto   &c = h.composer();
    // A bare link shows its URL; brackets left in the text would go out as
    // typed and Slack would escape them (issue #111).
    shell::loadMrkdwn(c.edit(), h.store, "<https://www.anthropic.com/research/x> ddd");
    CHECK_STR(c.edit().text(), "https://www.anthropic.com/research/x ddd");
    CHECK_STR(c.mrkdwn(), "<https://www.anthropic.com/research/x> ddd");
    const mrkdwn::Composed composed = mrkdwn::compose(c.mrkdwn());
    CHECK_STR(composed.mrkdwn, "<https://www.anthropic.com/research/x> ddd");
    CHECK(composed.blocks.empty());
    // A label shows alone; URL and label come back decoded (Slack escapes
    // what goes out).
    shell::loadMrkdwn(
        c.edit(), h.store, "see <https://x.test/a?b=1&amp;c=2|the &lt;docs&gt;> &amp; more"
    );
    CHECK_STR(c.edit().text(), "see the <docs> & more");
    CHECK_STR(c.mrkdwn(), "see <https://x.test/a?b=1&c=2|the <docs&gt;> & more");
    shell::loadMrkdwn(c.edit(), h.store, "<mailto:a@b.test|a@b.test>");
    CHECK_STR(c.edit().text(), "a@b.test");
    CHECK_STR(c.mrkdwn(), "<mailto:a@b.test|a@b.test>");
    // Inside a list the link travels as a link element too.
    shell::loadMrkdwn(c.edit(), h.store, "- <https://x.test>");
    CHECK(
        mrkdwn::compose(c.mrkdwn()).blocks.find(R"("type":"link","url":"https://x.test")") !=
        std::string::npos
    );
    // Anything else in brackets is not a link and stays as it was.
    shell::loadMrkdwn(c.edit(), h.store, "a <word> b");
    CHECK_STR(c.edit().text(), "a <word> b");
    CHECK_STR(c.mrkdwn(), "a <word> b");
}

TEST("composer: @ lists people and @channel & co.; a pick is a pill that sends the token") {
    Harness h;
    auto   &c = h.composer();
    c.edit().focus();
    c.edit().insertText("hey @mi");
    pump();
    shell::PickList *p = c.pickList();
    REQUIRE(p != nullptr);
    REQUIRE(p->count() >= 1);
    CHECK_STR(p->item(0).title, "@Mira Okafor");
    p->confirm();
    pump();
    CHECK_STR(c.edit().text(), "hey @Mira Okafor ");
    CHECK_STR(c.mrkdwn(), "hey <@U0MIRA> ");
    // "@" alone in a channel: the aliases first.
    c.edit().clear();
    c.edit().insertText("@");
    pump();
    REQUIRE(c.pickList() != nullptr);
    CHECK_STR(c.pickList()->item(0).title, "@channel");
    CHECK_STR(c.pickList()->item(0).subtitle, "Notify everyone in this channel");
}

TEST("mention rank: a name's start, then a later word, then inside a word") {
    namespace m                  = screens::mention;
    // As FoldedUser keeps them: label, handle, real name, profile name.
    const std::string_view tomas = "tomás ferreira\ntomas.f\n\n";
    CHECK(m::matchTier(tomas, "") == m::Tier::Start);
    CHECK(m::matchTier(tomas, "tom") == m::Tier::Start);
    CHECK(m::matchTier(tomas, "ferr") == m::Tier::Word);
    CHECK(m::matchTier(tomas, "f") == m::Tier::Word); // the handle's "f" after the dot
    CHECK(m::matchTier(tomas, "rreir") == m::Tier::Inside);
    CHECK(m::matchTier(tomas, "zed") == m::Tier::None);
    // Two words: as typed, or each starting a word ("Last First" names).
    CHECK(m::matchTier(tomas, "tomás fer") == m::Tier::Start);
    CHECK(m::matchTier(tomas, "ferreira tom") == m::Tier::Word);
    CHECK(m::matchTier(tomas, "tom zed") == m::Tier::None);
    CHECK(m::matchTier(tomas, "ás fe") == m::Tier::Inside);
    CHECK(m::wholeWord(tomas, "ferreira"));
    CHECK(m::wholeWord(tomas, "tomas"));
    CHECK(!m::wholeWord(tomas, "ferr"));
}

TEST("mention rank: tier first, then score, then name; the cap comes after") {
    namespace m = screens::mention;
    std::vector<std::string> labels;
    for (int i = 0; i < 60; ++i)
        labels.push_back("p" + std::to_string(100 + i));
    std::vector<m::Candidate> c;
    for (int i = 0; i < 60; ++i)
        c.push_back({model::UserRef(i), m::Tier::Inside, i, labels[size_t(i)]});
    c[59].tier  = m::Tier::Start; // the last one in roster order
    c[58].tier  = m::Tier::Word;
    c[58].score = 1000;
    c[3].score  = 59; // ties p159's score: the name decides
    m::rank(c, 50);
    REQUIRE(c.size() == 50);
    CHECK(c[0].user == 59);
    CHECK(c[1].user == 58);
    CHECK(c[2].user == 3);
    CHECK(c[3].user == 57);
    CHECK(c[49].user == 11); // 57 down to 11, p103 having moved up
}

TEST("composer: @ ranks people whose name starts with the query above a later word") {
    Harness h;
    auto   &c = h.composer();
    c.edit().focus();
    // Ravi Desai starts with "r", Sam Rivera's surname does; the rest only
    // hold an "r" (Mira, Priya, Tomás Ferreira) and come after them.
    c.edit().insertText("@r");
    pump();
    const shell::PickList *p = c.pickList();
    REQUIRE(p != nullptr);
    std::vector<std::string> people; // @everyone and @here hold an "r" too
    for (size_t i = 0; i < p->count(); ++i)
        if (p->item(i).kind == shell::PickList::Item::Kind::Mention)
            people.push_back(p->item(i).title);
    REQUIRE(people.size() >= 3);
    CHECK_STR(people[0], "@Ravi Desai");
    CHECK_STR(people[1], "@Sam Rivera");
}

TEST("composer: @first last keeps the list open and narrows it by the surname") {
    Harness h;
    auto   &c = h.composer();
    c.edit().focus();
    c.edit().insertText("hey @mira oka");
    pump();
    shell::PickList *p = c.pickList();
    REQUIRE(p != nullptr);
    CHECK_STR(p->item(0).title, "@Mira Okafor");
    p->confirm();
    pump();
    CHECK_STR(c.edit().text(), "hey @Mira Okafor ");
    CHECK_STR(c.mrkdwn(), "hey <@U0MIRA> ");
    // Nobody holds both words: plain text, no list.
    c.edit().clear();
    c.edit().insertText("cc @mira please");
    pump();
    CHECK(c.pickList() == nullptr);
    // Nor after a word that isn't a mention.
    c.edit().clear();
    c.edit().insertText("mira oka");
    pump();
    CHECK(c.pickList() == nullptr);
}

TEST("composer: people picked from the @ list before rank higher") {
    Harness    h;
    auto      &c     = h.composer();
    const auto where = [&](const char *title) {
        c.edit().clear();
        c.edit().insertText("@");
        pump();
        const shell::PickList *p = c.pickList();
        if (!p)
            return -1;
        for (size_t i = 0; i < p->count(); ++i)
            if (p->item(i).title == title)
                return int(i);
        return -1;
    };
    c.edit().focus();
    const int before = where("@Yuki Tanaka");
    REQUIRE(before > 3);
    // Picked a few times: up the list.
    for (int i = 0; i < 4; ++i) {
        c.edit().clear();
        c.edit().insertText("@yuki");
        pump();
        REQUIRE(c.pickList() != nullptr);
        CHECK_STR(c.pickList()->item(0).title, "@Yuki Tanaka");
        c.pickList()->confirm();
        pump();
    }
    CHECK(h.settings.mentionUsage["U0YUKI"] == 4);
    CHECK(where("@Yuki Tanaka") < before);
}

TEST("composer: the @ list asks for the channel's members once, and ranks them up") {
    Harness h;
    h.backend.holdMembers = true;
    h.backend.membersOnly = {h.store.findUser("U0YUKI")}; // the channel's only member
    auto      &c          = h.composer();
    const auto where      = [&](const char *title) {
        const shell::PickList *p = c.pickList();
        if (!p)
            return -1;
        for (size_t i = 0; i < p->count(); ++i)
            if (p->item(i).title == title)
                return int(i);
        return -1;
    };
    c.edit().focus();
    c.edit().insertText("@");
    pump();
    REQUIRE(c.pickList() != nullptr);
    REQUIRE(h.backend.heldMembers != nullptr);
    const int before      = where("@Yuki Tanaka");
    auto      held        = std::move(h.backend.heldMembers);
    h.backend.heldMembers = nullptr;
    // More keys while they load: no second request.
    c.edit().insertText("y");
    pump();
    c.edit().clear();
    c.edit().insertText("@");
    pump();
    CHECK(h.backend.heldMembers == nullptr);
    REQUIRE(before > 3);
    // They come while the list is open: it re-ranks.
    held();
    REQUIRE(until([&] { return where("@Yuki Tanaka") < before; }));
}

TEST("composer: @ lists user groups, and a pick is a subteam pill") {
    Harness h;
    h.store.setUsergroups({
        {"S0DEV0001", "developers", "Developers", {}},
        {"S0OPS0001", "oncall", "On-call", {}},
    });
    auto &c = h.composer();
    c.edit().focus();
    auto titles = [&c] {
        std::vector<std::string> out;
        for (size_t i = 0; i < c.pickList()->count(); ++i)
            out.push_back(c.pickList()->item(i).title);
        return out;
    };
    // A bare "@": the aliases, then people, then the groups.
    c.edit().insertText("@");
    pump();
    shell::PickList *p = c.pickList();
    REQUIRE(p != nullptr);
    REQUIRE(p->count() >= 6);
    CHECK_STR(p->item(0).title, "@channel");
    CHECK(p->item(3).kind == shell::PickList::Item::Kind::Mention);
    CHECK_STR(p->item(p->count() - 2).title, "@developers");
    CHECK_STR(p->item(p->count() - 2).subtitle, "Developers");
    CHECK(p->item(p->count() - 2).kind == shell::PickList::Item::Kind::Group);
    CHECK_STR(p->item(p->count() - 1).title, "@oncall");
    // The handle's start, in any case, puts the group before people.
    for (const char *typed : {"@dev", "@Developer"}) {
        c.edit().clear();
        c.edit().insertText(typed);
        pump();
        REQUIRE(c.pickList() != nullptr);
        REQUIRE(c.pickList()->count() >= 1);
        CHECK_STR(c.pickList()->item(0).title, "@developers");
    }
    // Elsewhere in the handle, or in the name only: after people.
    for (const char *typed : {"@call", "@On-"}) {
        c.edit().clear();
        c.edit().insertText(typed);
        pump();
        REQUIRE(c.pickList() != nullptr);
        const std::vector<std::string> t = titles();
        REQUIRE(!t.empty());
        CHECK_STR(t.back(), "@oncall");
    }
    // A rename shows at the next keystroke.
    h.store.setUsergroups({
        {"S0DEV0001", "engineers", "Engineers", {}},
        {"S0OPS0001", "oncall", "On-call", {}},
    });
    c.edit().clear();
    c.edit().insertText("@engin");
    pump();
    REQUIRE(c.pickList() != nullptr);
    CHECK_STR(c.pickList()->item(0).title, "@engineers");
    h.store.setUsergroups({
        {"S0DEV0001", "developers", "Developers", {}},
        {"S0OPS0001", "oncall", "On-call", {}},
    });
    c.edit().clear();
    c.edit().insertText("ping @dev");
    pump();
    p = c.pickList();
    REQUIRE(p != nullptr);
    p->confirm();
    pump();
    CHECK_STR(c.edit().text(), "ping @developers ");
    CHECK_STR(c.mrkdwn(), "ping <!subteam^S0DEV0001|@developers> ");
    // An edit reads the token back as the handle pill, and saves it again.
    c.edit().clear();
    shell::loadMrkdwn(c.edit(), h.store, "ping <!subteam^S0DEV0001|@developers> ");
    CHECK_STR(c.edit().text(), "ping @developers ");
    CHECK_STR(c.mrkdwn(), "ping <!subteam^S0DEV0001|@developers> ");
    // A group the Store has never heard of still shows Slack's own label.
    c.edit().clear();
    shell::loadMrkdwn(c.edit(), h.store, "hi <!subteam^S0GONE|@old-team> ");
    CHECK_STR(c.edit().text(), "hi @old-team ");
    CHECK_STR(c.mrkdwn(), "hi <!subteam^S0GONE|@old-team> ");
    // A label without its "@" reads as a mention all the same.
    c.edit().clear();
    shell::loadMrkdwn(c.edit(), h.store, "hi <!subteam^S0GONE|old-team> ");
    CHECK_STR(c.edit().text(), "hi @old-team ");
    CHECK_STR(c.mrkdwn(), "hi <!subteam^S0GONE|old-team> ");
    // No label at all (rich_text's form) and no group known: the id, still a
    // pill, so saving sends the token and not escaped text.
    c.edit().clear();
    shell::loadMrkdwn(c.edit(), h.store, "hi <!subteam^S0GONE> ");
    CHECK_STR(c.edit().text(), "hi @S0GONE ");
    CHECK_STR(c.mrkdwn(), "hi <!subteam^S0GONE> ");
    // A known group shows its live handle, whatever the label says.
    c.edit().clear();
    shell::loadMrkdwn(c.edit(), h.store, "hi <!subteam^S0OPS0001> ");
    CHECK_STR(c.edit().text(), "hi @oncall ");
    CHECK_STR(c.mrkdwn(), "hi <!subteam^S0OPS0001> ");
    // Nothing to name it by stays the text it was.
    c.edit().clear();
    shell::loadMrkdwn(c.edit(), h.store, "hi <!subteam^> ");
    CHECK_STR(c.edit().text(), "hi <!subteam^> ");
}

TEST("composer: a new set of @ rows scrolls back to the first, which it selects") {
    Harness h;
    for (int i = 0; i < 50; ++i) { // 40 "zqprobe…" and 10 "zqx…"
        User u;
        u.id          = "U0ZQ" + std::to_string(i);
        u.name        = (i < 40 ? "zqprobe" : "zqx") + std::to_string(i);
        u.displayName = u.name;
        h.store.addUser(std::move(u));
    }
    auto &c = h.composer();
    c.edit().focus();
    c.edit().insertText("@zq");
    pump();
    shell::PickList *p = c.pickList();
    REQUIRE(p != nullptr);
    REQUIRE(p->count() > 20);
    p->select(20);
    pump();
    REQUIRE(p->scrollOffset() > 0);
    const int builds = p->builds();
    c.edit().insertText("p"); // fewer rows: made anew
    pump();
    REQUIRE(c.pickList() == p);
    REQUIRE(p->builds() > builds);
    CHECK(p->selected() == 0);
    CHECK(p->scrollOffset() == 0);
}

TEST("composer: # lists channels, : completes emoji") {
    Harness h;
    auto   &c = h.composer();
    c.edit().focus();
    c.edit().insertText("see #eng");
    pump();
    REQUIRE(c.pickList() != nullptr);
    CHECK_STR(c.pickList()->item(0).title, "engineering");
    c.pickList()->confirm();
    pump();
    CHECK_STR(c.mrkdwn(), "see <#C0ENG|engineering> ");
    c.edit().clear();
    c.edit().insertText(":tad");
    pump();
    REQUIRE(c.pickList() != nullptr);
    CHECK_STR(c.pickList()->item(0).display, emoji::toUnicode("tada") + "  :tada:");
    // The ranking: the common emoji first, prefix → _-+ boundary →
    // anywhere, custom emoji as :name:, at most 8.
    auto r = shell::emojiCompletions(h.store, "ok");
    REQUIRE(!r.empty());
    CHECK_STR(r[0].name, "ok_hand");
    CHECK(shell::emojiCompletions(h.store, "a").size() == 8);
    h.store.setCustomEmoji("abcdq", "https://emoji.example/abcdq.png");
    h.store.setCustomEmoji("xq_bcdq", "https://emoji.example/xq.png");
    r = shell::emojiCompletions(h.store, "bcdq");
    REQUIRE(r.size() == 2);
    CHECK_STR(r[0].name, "xq_bcdq"); // the boundary match before the substring one
    CHECK(r[0].custom);
    CHECK_STR(r[1].name, "abcdq");
    c.edit().clear();
    c.edit().insertText(":bcdq");
    pump();
    REQUIRE(c.pickList() != nullptr);
    c.pickList()->confirm();
    pump();
    CHECK(c.edit().text().find(":xq_bcdq:") != std::string::npos);
    // A workspace alias of a standard emoji completes to its character, the
    // same as a pick of it from the picker.
    h.store.setCustomEmoji("yes_qzv", "alias:white_check_mark");
    c.edit().clear();
    c.edit().insertText(":yes_qz");
    pump();
    REQUIRE(c.pickList() != nullptr);
    CHECK_STR(c.pickList()->item(0).display, emoji::toUnicode("white_check_mark") + "  :yes_qzv:");
    c.pickList()->confirm();
    pump();
    CHECK_STR(c.edit().text(), emoji::toUnicode("white_check_mark") + " ");
}

#ifdef MSGA_HAVE_MESSAGES
// Typed ":partyc": a custom emoji's row shows its picture beside ":name:",
// animated as in messages; a standard emoji's row is its character, no
// picture.
TEST("composer: the : completion shows a custom emoji's picture, animated") {
    Harness h;
    auto   &c = h.composer();
    h.store.setCustomEmoji("partycat_qzv", "https://emoji.example/partycat.gif");
    c.edit().focus();
    c.edit().insertText(":partycat_q");
    pump();
    REQUIRE(c.pickList() != nullptr);
    REQUIRE(c.pickList()->count() == 1);
    CHECK_STR(c.pickList()->item(0).display, ":partycat_qzv:");
    CHECK_STR(c.pickList()->item(0).emoji, "https://emoji.example/partycat.gif");
    // The row: the picture, then ":name:".
    const auto named = [](std::string_view n) {
        return [n](ui::View *v) { return v->accessibleName() == n && v->childCount() == 0; };
    };
    ui::View *name = findView(c.pickList(), named(":partycat_qzv:"));
    REQUIRE(name != nullptr);
    REQUIRE(name->parent()->childCount() == 2);
    auto *pic = static_cast<screens::CachedImage *>(name->parent()->child(0));
    CHECK_STR(pic->path(), "https://emoji.example/partycat.gif");
    CHECK(pic->animated());
    // A standard emoji: its character, no picture.
    c.edit().clear();
    c.edit().insertText(":tad");
    pump();
    REQUIRE(c.pickList() != nullptr);
    CHECK(c.pickList()->item(0).emoji.empty());
    ui::View *tada = findView(c.pickList(), named(c.pickList()->item(0).display));
    REQUIRE(tada != nullptr);
    CHECK(tada->parent()->childCount() == 1); // the text alone
}
#endif

#ifdef MSGA_HAVE_MESSAGES
TEST("composer: a pick from the emoji picker is the glyph, not the :code:") {
    Harness h;
    auto   &c = h.composer();
    c.edit().focus();
    c.openEmoji();
    pump();
    auto *ep = static_cast<screens::EmojiPicker *>(h.win->topPopup());
    REQUIRE(ep != nullptr);
    ep->pick("tada");
    pump(4);
    // The same thing the ":" completion inserts: the character itself, not a
    // shortcode for Slack to parse (issue #161).
    CHECK_STR(c.edit().text(), emoji::toUnicode("tada"));
    // A custom emoji has no character, so its :code: is the only thing that
    // works for it.
    h.store.setCustomEmoji("partyparrot", "https://emoji.example/parrot.png");
    c.edit().clear();
    c.openEmoji();
    pump();
    ep = static_cast<screens::EmojiPicker *>(h.win->topPopup());
    REQUIRE(ep != nullptr);
    ep->pick("partyparrot");
    pump(4);
    CHECK_STR(c.edit().text(), ":partyparrot:");
    // A skin-tone pick carries its tone into the character.
    c.edit().clear();
    c.openEmoji();
    pump();
    ep = static_cast<screens::EmojiPicker *>(h.win->topPopup());
    REQUIRE(ep != nullptr);
    ep->pick("+1::skin-tone-3");
    pump(4);
    CHECK_STR(c.edit().text(), emoji::toUnicode("+1::skin-tone-3"));
    CHECK(c.edit().text() != emoji::toUnicode("+1"));
    // A workspace alias of a standard emoji is that emoji's character.
    h.store.setCustomEmoji("yes_qzv", "alias:white_check_mark");
    c.edit().clear();
    c.openEmoji();
    pump();
    ep = static_cast<screens::EmojiPicker *>(h.win->topPopup());
    REQUIRE(ep != nullptr);
    ep->pick("yes_qzv");
    pump(4);
    CHECK_STR(c.edit().text(), emoji::toUnicode("white_check_mark"));
}
#endif

TEST("composer: editing shows the banner; Escape and its cross leave it") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    auto         &c      = h.composer();
    bool          sent   = false;
    h.backend.send(design, "mine *bold* & <@U0MIRA>", 0, [&](bool ok, const std::string &) {
        sent = ok;
    });
    for (int i = 0; i < 200 && !sent; ++i)
        app().pump(5);
    pump();
    const Ts ts = h.store.conversation(design).messages.back().ts;
    c.beginEdit(ts);
    CHECK(c.editBannerShown());
    // The mrkdwn stays literal, mentions are pills, entities decoded.
    CHECK_STR(c.edit().text(), "mine *bold* & @Mira Okafor");
    CHECK_STR(c.mrkdwn(), "mine *bold* & <@U0MIRA>");
    c.endEdit();
    CHECK_FALSE(c.editBannerShown());
}

TEST("composer: undo send takes the message back and returns the text") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    auto         &c      = h.composer();
    const size_t  before = h.store.conversation(design).messages.size();
    c.edit().insertText("oops");
    REQUIRE(c.send());
    CHECK(c.undoOffered());
    CHECK(h.store.conversation(design).messages.size() == before + 1);
    REQUIRE(c.undoSend());
    pump(40);
    CHECK_STR(c.edit().text(), "oops");
    CHECK(h.store.conversation(design).messages.size() == before);
    CHECK_FALSE(c.undoOffered());
}

TEST("composer: a message that never went out comes back, in front of what's typed") {
    Harness           h;
    const ConvRef     design = h.conv("C0DESIGN");
    const ConvRef     jonas  = h.conv("D0JONAS");
    const std::string png    = MSGA_TEST_ASSETS "/images/blog-hero.png";
    const std::string scope  = h.sh->drafts().scope();
    auto             &c      = h.composer();
    // Shown: the editor gets it, what was typed since on the next line.
    c.edit().insertText("typed since");
    h.sh->giveBackUnsent(scope, h.store, design, 0, "lost *bold* & <@U0MIRA>", {png});
    CHECK_STR(c.mrkdwn(), "lost *bold* & <@U0MIRA>\ntyped since");
    CHECK(c.attachments() == std::vector<std::string>{png});
    c.clearAttachments();
    c.edit().clear();
    // Moved on: it waits in front of that conversation's draft.
    h.sh->open(jonas);
    pump();
    c.edit().insertText("draft");
    h.sh->open(design);
    pump();
    h.sh->giveBackUnsent(scope, h.store, jonas, 0, "lost", {png});
    CHECK(c.edit().empty());
    h.sh->open(jonas);
    pump();
    CHECK_STR(c.mrkdwn(), "lost\ndraft");
    CHECK(c.attachments() == std::vector<std::string>{png});
    // Another workspace's: its own drafts, not the one shown.
    c.clearAttachments();
    c.edit().clear();
    h.sh->giveBackUnsent(scope + "-other", h.store, jonas, 0, "elsewhere", {});
    CHECK(c.edit().empty());
}

TEST("composer: a suggested reply is the placeholder, Tab takes it") {
    Harness h;
    h.backend.suggestFor = h.conv("D0JONAS");
    h.sh->open(h.conv("D0JONAS"));
    pump();
    auto &c = h.composer();
    CHECK_STR(c.suggestion(), "run the tests again");
    CHECK_STR(c.edit().accessibleName(), "run the tests again  \xE2\x86\x92");
    REQUIRE(c.acceptSuggestion());
    CHECK_STR(c.edit().text(), "run the tests again");
}

TEST("composer: CommonMark habits go out as mrkdwn") {
    CHECK_STR(mrkdwn::convertOutgoing("**bold** and ~~gone~~"), "*bold* and ~gone~");
    CHECK_STR(mrkdwn::convertOutgoing("***both***"), "*_both_*");
    CHECK_STR(mrkdwn::convertOutgoing("[site](https://x.test/a)"), "<https://x.test/a|site>");
    CHECK_STR(mrkdwn::convertOutgoing("5 ** 2 stays"), "5 ** 2 stays");
    CHECK_STR(mrkdwn::convertOutgoing("`**code**` <@U1|x>"), "`**code**` <@U1|x>");
    CHECK_STR(
        mrkdwn::convertOutgoing("- a\n- b\n  - c"),
        "\xE2\x80\xA2 a\n\xE2\x80\xA2 b\n    \xE2\x80\xA2 c"
    );
    CHECK_STR(mrkdwn::convertOutgoing("3. x\n4. y"), "3. x\n4. y");
    CHECK_STR(mrkdwn::convertOutgoing("```js\nlet a\n```"), "```\nlet a\n```");
    CHECK_STR(mrkdwn::convertOutgoing("```ls -la\n```"), "```\nls -la\n```");
    CHECK_STR(mrkdwn::convertOutgoing("> **q**"), "> *q*");
}

TEST("composer: a typed smiley becomes its emoji as the word ends, unless that is off") {
    Harness    h;
    auto      &c        = h.composer();
    auto      &e        = c.edit();
    const auto lastText = [&] {
        return h.store.conversation(h.conv("C0DESIGN")).messages.back().text;
    };
    // Key by key, as typing goes.
    const auto type = [&e](std::string_view s) {
        for (char ch : s)
            e.insertText(std::string(1, ch));
    };
    const std::string smile = emoji::toUnicode("slightly_smiling_face");
    REQUIRE(!smile.empty());
    CHECK(h.ctx.smileyToEmoji); // on by default, as in Slack
    // Type by type: the box turns it as soon as the word ends, not before.
    e.setText("");
    type("on it :)");
    CHECK_STR(e.text(), "on it :)"); // nothing has ended it yet
    type(" ");
    CHECK_STR(e.text(), "on it " + smile + " ");
    REQUIRE(c.send());
    pump();
    CHECK_STR(lastText(), "on it " + smile);
    // Punctuation ends it as a space does.
    e.setText("");
    type("ok :),");
    CHECK_STR(e.text(), "ok " + smile + ",");
    // Undo gives the smiley back, and it stays given back; the typing that
    // follows the emoji is a step of its own.
    e.setText("");
    type("yes :) ");
    CHECK_STR(e.text(), "yes " + smile + " ");
    REQUIRE(e.undo());
    CHECK_STR(e.text(), "yes :) ");
    e.setText("");
    type("yes :) and");
    CHECK_STR(e.text(), "yes " + smile + " and"); // the caret stayed after the space
    REQUIRE(e.undo());
    CHECK_STR(e.text(), "yes " + smile + " an");
    // A colon that starts a word is not a smiley: ":Date:" stays as typed.
    e.setText("");
    type(":Date: ");
    CHECK_STR(e.text(), ":Date: ");
    // A word in another script before it: still a word with a colon in it.
    e.setText("");
    type("caf\xC3\xA9:) ");
    CHECK_STR(e.text(), "caf\xC3\xA9:) ");
    // Code is code: in backticks, and formatted as code from the toolbar.
    e.setText("");
    type("use `:) ");
    CHECK_STR(e.text(), "use `:) ");
    e.setText("");
    e.toggleFormat(ui::TextEdit::Code);
    type("f(a :) ");
    CHECK_STR(e.text(), "f(a :) ");
    // A link's label is the link's: a smiley that ends it stays.
    shell::loadMrkdwn(e, h.store, "<https://x.test|see :)>");
    type(" ");
    CHECK_STR(e.text(), "see :) ");
    // A paste is not typing: what was pasted stays as pasted.
    e.setText("");
    e.insertText("pasted :) ");
    CHECK_STR(e.text(), "pasted :) ");
    // Lists and product names are not faces.
    e.setText("");
    type("plan B) or XD ");
    CHECK_STR(e.text(), "plan B) or XD ");
    // The end of the message closes one too, so what is sent is what was shown.
    e.setText("");
    type("thanks :)");
    REQUIRE(c.send());
    pump();
    CHECK_STR(lastText(), "thanks " + smile);
    // "<3" at the end goes as the heart, not as the escaped "&lt;3".
    e.setText("");
    type("love it <3");
    REQUIRE(c.send());
    pump();
    CHECK_STR(lastText(), "love it " + emoji::toUnicode("heart"));
    // A map of their own: only what it lists.
    h.ctx.smileyMap = ":-) :wave:";
    e.setText("");
    type("hi :) ");
    CHECK_STR(e.text(), "hi :) "); // not in their map
    type(":-) ");
    CHECK_STR(e.text(), "hi :) " + emoji::toUnicode("wave") + " ");
    // Off: what was typed stays as typed, the end of the message included.
    h.ctx.smileyToEmoji = false;
    h.ctx.smileyMap.clear();
    e.setText("");
    type("on it :) ");
    CHECK_STR(e.text(), "on it :) ");
    REQUIRE(c.send());
    pump();
    CHECK_STR(lastText(), "on it :)");
}

TEST("composer: the typing indicator names who types") {
    Harness       h;
    const ConvRef design = h.conv("C0DESIGN");
    h.store.setTyping(design, h.store.findUser("U0MIRA"), 0, true);
    CHECK_STR(h.sh->typing().text(), "Mira Okafor is typing\xE2\x80\xA6");
    h.store.setTyping(design, h.store.findUser("U0JONAS"), 0, true);
    CHECK_STR(h.sh->typing().text(), "Mira Okafor, Jonas Weber are typing\xE2\x80\xA6");
    h.store.setTyping(design, h.store.findUser("U0MIRA"), 0, false);
    h.store.setTyping(design, h.store.findUser("U0JONAS"), 0, false);
    CHECK(h.sh->typing().text().empty());
    CHECK_FALSE(h.sh->typing().visible());
}

#ifdef MSGA_HAVE_MESSAGES
TEST("pickers: the emoji categories; the fake backend's GIFs go in as a pill") {
    Harness h;
    auto   *ep = screens::EmojiPicker::show(*h.win, {400, 700, 20, 20}, h.ctx, nullptr);
    pump();
    CHECK_STR(
        joined(ep->sections()),
        "Smileys & people|Animals & nature|Food & drink|Travel & places|Activities|Objects|"
        "Symbols|Flags"
    );
    CHECK(ep->tabCount() == 8);
    ep->filter("tada");
    CHECK_STR(joined(ep->sections()), "Search results");
    CHECK(ep->selected() == 0);
    h.win->closeAllPopups();
    pump();

    auto &c = h.composer();
    c.openGif();
    pump();
    std::vector<Backend::Gif> gifs;
    h.backend.searchGifs({}, [&](std::vector<Backend::Gif> g) { gifs = std::move(g); });
    REQUIRE(until([&] { return !gifs.empty(); }));
    CHECK_STR(gifs[0].title, "Big check");
    CHECK(gifs[0].width > 0);
}
#endif

// ── GIPHY (no network here) ─────────────────────────────────────────────────

TEST("giphy: the request URL carries the key, the trimmed query, limit, rating, bundle") {
    CHECK_STR(
        shell::GifSearch::requestUrl("  happy cat ", 30, "k&y"),
        "https://api.giphy.com/v1/gifs/search?api_key=k%26y&q=happy%20cat&limit=30&rating=pg-13"
        "&bundle=messaging_non_clips"
    );
    CHECK_STR(
        shell::GifSearch::requestUrl(" ", 99, "k"),
        "https://api.giphy.com/v1/gifs/trending?api_key=k&limit=50&rating=pg-13"
        "&bundle=messaging_non_clips"
    );
    // GIPHY refuses a term past 50 characters.
    const std::string url = shell::GifSearch::requestUrl(std::string(80, 'a'), 30, "k");
    CHECK(url.find("&q=" + std::string(50, 'a') + "&") != std::string::npos);
}

TEST("giphy: a search body maps to preview, posted rendition, size and title") {
    const char *body = R"({"data":[
        {"title":"Cat GIF","alt_text":"A cat dancing","images":{
            "fixed_width_downsampled":{"url":"https://m.giphy.com/1/200w_d.gif","width":"200","height":"150"},
            "fixed_width":{"url":"https://m.giphy.com/1/200w.gif","width":"200","height":"150"}}},
        {"title":"Dog GIF","images":{
            "preview_gif":{"url":"https://m.giphy.com/2/p.gif","width":"100","height":"80"},
            "downsized":{"url":"https://m.giphy.com/2/d.gif"}}},
        {"title":"Bare","images":{"original":{"mp4":"https://m.giphy.com/3/o.mp4"}}},
        {"title":"Preview only","images":{"fixed_width_small":{"url":"https://m.giphy.com/4/s.gif"}}}
    ],"pagination":{"count":4}})";
    const auto  gifs = shell::GifSearch::parseResponse(body);
    REQUIRE(gifs.size() == 3); // the one without a usable rendition is skipped
    CHECK_STR(gifs[0].preview, "https://m.giphy.com/1/200w_d.gif");
    CHECK_STR(gifs[0].url, "https://m.giphy.com/1/200w.gif");
    CHECK(gifs[0].width == 200 && gifs[0].height == 150);
    CHECK_STR(gifs[0].title, "A cat dancing"); // alt text before the title
    CHECK_STR(gifs[1].url, "https://m.giphy.com/2/d.gif");
    CHECK_STR(gifs[1].title, "Dog GIF");
    CHECK_STR(gifs[2].url, gifs[2].preview); // nothing to post but the preview
    CHECK(gifs[2].width == 0);
    CHECK(shell::GifSearch::parseResponse("not json").empty());
    CHECK(shell::GifSearch::parseResponse(R"({"meta":{"status":401}})").empty());
}

TEST("giphy: a webp fixed_width rendition is skipped, falling back to one still GIF") {
    // Live, confirmed on a real search: under bundle=messaging_non_clips,
    // `fixed_width`'s url can come back as .webp, not .gif. Release builds
    // have no WebP decoder (MSGA_GFX_WEBP is off), so posting that URL
    // verbatim silently fails to render once sent (nothing even logs it) --
    // a real GIF someone picked never showing up in the channel.
    const char *body = R"({"data":[
        {"title":"Cat GIF","images":{
            "fixed_width_downsampled":{"url":"https://m.giphy.com/1/200w_d.gif","width":"200","height":"150"},
            "fixed_width":{"url":"https://m.giphy.com/1/200w.webp","width":"200","height":"150"},
            "downsized":{"url":"https://m.giphy.com/1/200w.gif"}}}
    ],"pagination":{"count":1}})";
    const auto  gifs = shell::GifSearch::parseResponse(body);
    REQUIRE(gifs.size() == 1);
    CHECK_STR(gifs[0].url, "https://m.giphy.com/1/200w.gif"); // downsized, not the webp fixed_width
}

TEST("giphy: errors name the status, never the URL") {
    CHECK_STR(shell::GifSearch::errorMessage(429), "GIPHY rate limit reached. Try again shortly.");
    CHECK_STR(shell::GifSearch::errorMessage(500), "GIPHY request failed (HTTP 500).");
    CHECK_STR(
        shell::GifSearch::errorMessage(0),
        "Could not reach GIPHY \xE2\x80\x94 check your connection."
    );
}

TEST("giphy: without a key the search answers later, asking for one") {
    shell::GifSearch         s(app().platform());
    shell::GifSearch::Result got;
    bool                     done = false;
    s.search("cats", "  ", [&](shell::GifSearch::Result r) {
        got  = std::move(r);
        done = true;
    });
    CHECK(!done); // never inside the call
    REQUIRE(until([&] { return done; }));
    CHECK(got.keyRejected);
    CHECK_STR(got.error, "No GIPHY API key configured.");
}

// ── Lists, clipboard, remembered picks ──────────────────────────────────────

TEST("composer: a list goes out as mrkdwn fallback plus a rich_text block") {
    Harness h;
    auto   &c = h.composer();
    c.edit().setText("plan:\n- **one**\n- two");
    REQUIRE(c.send());
    pump();
    CHECK(h.backend.lastBlocks.find("\"rich_text_list\"") != std::string::npos);
    const auto &msgs = h.store.conversation(h.conv("C0DESIGN")).messages;
    REQUIRE(!msgs.empty());
    CHECK_STR(msgs.back().text, "plan:\n\xE2\x80\xA2 *one*\n\xE2\x80\xA2 two");
    // No list, no block.
    h.backend.lastBlocks = "unset";
    c.edit().setText("just **text**");
    REQUIRE(c.send());
    CHECK_STR(h.backend.lastBlocks, "unset");
}

TEST("composer: a pasted picture becomes an attachment, pasted text stays text") {
    Harness           h;
    auto             &c   = h.composer();
    plat::App        &pa  = app().platform();
    const std::string png = "\x89PNG\r\n\x1a\n-fake-picture-bytes";
    pa.setClipboard({{"image/png", png}});
    c.edit().paste();
    REQUIRE(until([&] { return c.attachments().size() == 1; }));
    const std::string &path = c.attachments()[0];
    const std::string  name(file::baseName(path));
    CHECK(name.rfind("Pasted image ", 0) == 0);
    CHECK(file::extension(path) == "png");
    std::string bytes;
    CHECK(file::readAll(path, &bytes) && bytes == png);
    CHECK(c.edit().text().empty());
    file::remove(path);

    pa.setClipboardText("hello");
    c.edit().paste();
    REQUIRE(until([&] { return c.edit().text() == "hello"; }));
    CHECK(c.attachments().size() == 1);
}

namespace {

// "a b/c" → "a%20b/c": a file URI's path.
std::string uriPath(const std::string &p) {
    std::string out;
    for (char ch : p)
        out += ch == ' ' ? std::string("%20") : std::string(1, ch);
    return out;
}

} // namespace

TEST("composer: files copied in a file manager are attached, other URIs paste as text") {
    Harness           h;
    auto             &c    = h.composer();
    plat::App        &pa   = app().platform();
    const std::string dir  = pa.standardDir(plat::StandardDir::Temp);
    const std::string path = file::join(dir, "msga paste test.txt");
    REQUIRE(file::writeAtomic(path, "notes"));
    pa.setClipboard(
        {{"text/uri-list", "# copied\r\n" + base::test::fileUri(uriPath(path)) + "\r\n"},
         {"text/plain;charset=utf-8", path}}
    );
    c.edit().paste();
    REQUIRE(until([&] { return c.attachments().size() == 1; }));
    CHECK_STR(c.attachments()[0], path);
    CHECK(c.edit().text().empty());
    file::remove(path);

    pa.setClipboard(
        {{"text/uri-list", "https://example.com/a\r\n"},
         {"text/plain;charset=utf-8", "https://example.com/a"}}
    );
    c.edit().paste();
    REQUIRE(until([&] { return !c.edit().text().empty(); }));
    CHECK_STR(c.edit().text(), "https://example.com/a");
    CHECK(c.attachments().size() == 1);
}

#if defined(MSGA_FREEDESKTOP)
TEST("composer: a middle click attaches the primary selection's picture or files") {
    // A middle click inserts the primary selection like a paste.
    Harness           h;
    auto             &c           = h.composer();
    plat::App        &pa          = app().platform();
    auto             *hk          = pa.testHooks();
    const ui::RectF   r           = c.edit().windowRect();
    const std::string png         = "\x89PNG\r\n\x1a\n-primary-picture";
    const auto        middleClick = [&] {
        hk->injectPointerMove(h.win->native(), {r.x + 20.0, r.y + r.h / 2.0});
        hk->injectButton(h.win->native(), plat::Button::Middle, true);
        hk->injectButton(h.win->native(), plat::Button::Middle, false);
    };
    pa.setClipboardText("not this one"); // the Ctrl+V clipboard is not read
    pa.setClipboard({{"image/png", png}}, plat::Selection::Primary);
    middleClick();
    REQUIRE(until([&] { return c.attachments().size() == 1; }));
    std::string bytes;
    CHECK(file::readAll(c.attachments()[0], &bytes) && bytes == png);
    CHECK(c.edit().text().empty());
    file::remove(c.attachments()[0]);

    const std::string path =
        file::join(pa.standardDir(plat::StandardDir::Temp), "msga primary.txt");
    REQUIRE(file::writeAtomic(path, "notes"));
    pa.setClipboard(
        {{"text/uri-list", base::test::fileUri(uriPath(path)) + "\r\n"},
         {"text/plain;charset=utf-8", path}},
        plat::Selection::Primary
    );
    middleClick();
    REQUIRE(until([&] { return c.attachments().size() == 2; }));
    CHECK_STR(c.attachments()[1], path);
    CHECK(c.edit().text().empty());
    file::remove(path);

    // Text stays text, and plain.
    pa.setClipboard(
        {{"text/html", "<b>bold</b>"}, {"text/plain;charset=utf-8", "selected words"}},
        plat::Selection::Primary
    );
    middleClick();
    REQUIRE(until([&] { return !c.edit().text().empty(); }));
    CHECK_STR(c.edit().text(), "selected words");
    CHECK(c.attachments().size() == 2);
}
#endif

#ifdef MSGA_HAVE_MESSAGES
// The heap allocations counter (test_messages.cpp, same binary).
void   countAllocs(bool on);
size_t testAllocs();

// M11: a keystroke in the picker or the composer's ":" list neither copies
// nor sorts the workspace's custom emoji (a Grid workspace has thousands);
// a change of the set still shows up in both.
TEST("pickers: typing costs nothing per custom emoji; a changed set shows up") {
    Harness     h;
    auto       *ep   = screens::EmojiPicker::show(*h.win, {400, 700, 20, 20}, h.ctx, nullptr);
    const char *qs[] = {"qz", "qzx", "qzxv", "qzx", "qz", "zqx"};
    auto        type = [&] {
        countAllocs(true);
        const size_t before = testAllocs();
        for (int round = 0; round < 5; ++round)
            for (const char *q : qs) {
                ep->filter(q);
                CHECK(shell::emojiCompletions(h.store, q).empty());
            }
        countAllocs(false);
        return testAllocs() - before;
    };
    pump();
    ep->filter("x"); // anything built lazily on a first search
    const size_t few = type();
    // Long names and URLs: a copy of one would allocate.
    for (int i = 0; i < 5000; ++i) {
        const std::string n = "workspace_party_emoji_" + std::to_string(i);
        h.store.setCustomEmoji(n, "https://emoji.example/" + n + ".png");
        h.store.setCustomEmoji(n + "_alias", "alias:" + n);
    }
    const uint64_t rev = h.store.customEmojiRevision();
    ep->filter("x"); // the new names folded, once
    CHECK(type() == few);
    CHECK(h.store.customEmojiRevision() == rev);
    // Added, removed, renamed: the next keystroke sees the new set.
    ep->filter("party_emoji_4999");
    REQUIRE(ep->cellCount() == 1);
    CHECK_STR(ep->cellName(0), "workspace_party_emoji_4999");
    h.store.setCustomEmoji("qzxv_new", "https://emoji.example/new.png");
    ep->filter("qzxv");
    REQUIRE(ep->cellCount() == 1);
    CHECK_STR(ep->cellName(0), "qzxv_new");
    auto r = shell::emojiCompletions(h.store, "qzxv");
    REQUIRE(r.size() == 1);
    CHECK_STR(r[0].name, "qzxv_new");
    std::unordered_map<std::string, std::string> all = h.store.customEmoji();
    all.erase("qzxv_new");
    all["qzxv_renamed"] = "https://emoji.example/new.png";
    h.store.replaceCustomEmoji(std::move(all));
    ep->filter("qzxv");
    REQUIRE(ep->cellCount() == 1);
    CHECK_STR(ep->cellName(0), "qzxv_renamed");
    r = shell::emojiCompletions(h.store, "qzxv");
    REQUIRE(r.size() == 1);
    CHECK_STR(r[0].name, "qzxv_renamed");
    // The same set again (a reload) is no change.
    const uint64_t same = h.store.customEmojiRevision();
    h.store.replaceCustomEmoji(h.store.customEmoji());
    h.store.setCustomEmoji("qzxv_renamed", "https://emoji.example/new.png");
    CHECK(h.store.customEmojiRevision() == same);
    h.win->closeAllPopups();
    pump();
}
#endif

#ifdef MSGA_HAVE_MESSAGES
TEST("pickers: the emoji picks and skin tone are kept in Settings") {
    Harness h;
    auto   *ep = screens::EmojiPicker::show(*h.win, {400, 700, 20, 20}, h.ctx, nullptr);
    pump();
    ep->setSkinTone(4);
    CHECK(h.settings.emojiSkinTone == 4);
    ep->pick("wave::skin-tone-4");
    pump();
    REQUIRE(!h.settings.emojiRecent.empty());
    CHECK_STR(h.settings.emojiRecent.front(), "wave");
    CHECK(h.settings.emojiUsage["wave"] == 1);
    // A new shell starts from what was saved.
    h.settings.emojiRecent = {"rocket"};
    h.sh.reset();
    h.sh      = std::make_unique<shell::Shell>(h.ctx, *h.win, h.settings, std::string());
    auto *ep2 = screens::EmojiPicker::show(*h.win, {400, 700, 20, 20}, h.ctx, nullptr);
    pump();
    CHECK(ep2->skinTone() == 4);
    CHECK(ep2->cellCount() > 0 && ep2->cellName(0) == "rocket");
    ep2->pick("wave::skin-tone-5");
    CHECK(h.settings.emojiUsage["wave"] == 2);
    h.win->closeAllPopups();
    pump();
}
#endif

// ── Spelling (highlighting and the composer's menu) ─────────────────────────

namespace {

// Knows every word but "wrold" / "teh"; suggests "world", "would".
struct SpellFake : spell::Backend {
    bool load(const std::vector<std::string> &) override { return true; }
    bool threadSafe() const override { return true; }
    bool check(std::string_view w) override { return w != "wrold" && w != "teh"; }
    std::vector<std::string> suggest(std::string_view w, int) override {
        if (w == "wrold")
            return {"world", "would"};
        return {};
    }
    void addToDictionary(std::string_view) override {}
};

struct SpellOn {
    SpellOn() {
        spell::Checker::instance().setBackendForTesting(
            app().platform(), std::make_unique<SpellFake>()
        );
    }
    ~SpellOn() { spell::Checker::instance().setBackendForTesting(app().platform(), nullptr); }
};

std::string squiggled(ui::TextEdit &e) {
    std::string out;
    for (const auto &r : e.squiggles())
        out += (out.empty() ? "" : "|") + e.text().substr(r.from, r.to - r.from);
    return out;
}

ui::Menu *openSpellMenu(Harness &h, uint32_t offset) {
    auto &e = h.composer().edit();
    if (!CHECK(e.onContextMenu && e.onContextMenu(offset, {300, 600})))
        return nullptr;
    // The only popup: the menu opens once the suggestions are in.
    until([&] { return h.win->topPopup() != nullptr; });
    return static_cast<ui::Menu *>(h.win->topPopup());
}

} // namespace

TEST("spelling: nothing is underlined while checking is off") {
    Harness h;
    auto   &e = h.composer().edit();
    e.setText("hello wrold");
    pump(40);
    CHECK(e.squiggles().empty());
}

TEST("spelling: misspelled words are underlined, pills and code never") {
    SpellOn on;
    Harness h;
    auto   &c = h.composer();
    auto   &e = c.edit();
    e.setText("hello wrold `teh` and teh ");
    // A pill whose label is a misspelling: never checked.
    e.setSelection(uint32_t(e.text().size()), uint32_t(e.text().size()));
    e.insertText("@wrold");
    e.setSelection(uint32_t(e.text().size() - 6), uint32_t(e.text().size()));
    e.setLink("<@U0MIRA>");
    REQUIRE(until([&] { return !e.squiggles().empty(); }));
    pump(20);
    CHECK_STR(squiggled(e), "wrold|teh");
    // Sending still carries the pill's token.
    CHECK(c.mrkdwn().find("<@U0MIRA>") != std::string::npos);
}

TEST("spelling: the word being typed is underlined once the caret leaves it") {
    SpellOn on;
    Harness h;
    auto   &e = h.composer().edit();
    e.focus();
    e.insertText("so wrold");
    REQUIRE(until([&] { return e.squiggles().size() == 1; }));
    CHECK(!e.squiggleShown(e.squiggles()[0])); // the caret is at its end
    e.insertText(" ");
    REQUIRE(until([&] { return e.squiggles().size() == 1; }));
    CHECK(e.squiggleShown(e.squiggles()[0]));
    // Editing the word drops its squiggle until it is checked again.
    e.setSelection(3, 3);
    e.insertText("x");
    CHECK(e.squiggles().empty());
}

TEST("spelling: moving the caret onto a misspelled word keeps its squiggle") {
    SpellOn on;
    Harness h;
    auto   &e = h.composer().edit();
    e.focus();
    e.insertText("so wrold now");
    REQUIRE(until([&] { return e.squiggles().size() == 1; }));
    // Put at its end (a click, an arrow key): not typing it, so it shows.
    e.setSelection(8, 8);
    CHECK(e.squiggleShown(e.squiggles()[0]));
    // Typing there again (retyping its last letter) hides it until the
    // caret leaves.
    e.setSelection(7, 8);
    e.insertText("d");
    REQUIRE(until([&] { return e.squiggles().size() == 1; }));
    CHECK(!e.squiggleShown(e.squiggles()[0]));
    e.setSelection(9, 9);
    CHECK(e.squiggleShown(e.squiggles()[0]));
}

TEST("spelling: the context menu offers suggestions and replaces the word") {
    SpellOn on;
    Harness h;
    auto   &e = h.composer().edit();
    e.setText("hello wrold now");
    REQUIRE(until([&] { return e.squiggles().size() == 1; }));
    ui::Menu *m = openSpellMenu(h, 8);
    REQUIRE(m != nullptr);
    std::string labels;
    for (const auto &it : m->items())
        labels += (labels.empty() ? "" : "|") + (it.separator ? std::string("-") : it.label);
    CHECK_STR(labels, "world|would|-|Add to dictionary|Ignore|-|Cut|Copy|Paste|-|Select all");
    CHECK(m->items()[0].bold);
    m->setCurrent(0);
    ui::Event enter{ui::EventType::KeyDown};
    enter.key = plat::Key::Enter;
    m->onEvent(enter);
    pump();
    CHECK_STR(e.text(), "hello world now");
    CHECK(e.undo()); // one undo step brings the typo back
    CHECK_STR(e.text(), "hello wrold now");
}

TEST("spelling: a word without suggestions says so; Ignore stops underlining it") {
    SpellOn on;
    Harness h;
    auto   &e = h.composer().edit();
    e.setText("teh cat");
    REQUIRE(until([&] { return e.squiggles().size() == 1; }));
    ui::Menu *m = openSpellMenu(h, 1);
    REQUIRE(m != nullptr);
    REQUIRE(!m->items().empty());
    CHECK_STR(m->items()[0].label, "No spelling suggestions");
    CHECK(!m->items()[0].enabled);
    int ignore = -1;
    for (size_t i = 0; i < m->items().size(); ++i)
        if (m->items()[i].label == "Ignore")
            ignore = int(i);
    REQUIRE(ignore >= 0);
    m->setCurrent(ignore);
    ui::Event enter{ui::EventType::KeyDown};
    enter.key = plat::Key::Enter;
    m->onEvent(enter);
    REQUIRE(until([&] { return e.squiggles().empty(); }));
    // A right-click on a correct word is the standard menu.
    CHECK(!e.onContextMenu(5, {300, 600}));
}

TEST("spelling: the squiggle is painted in the danger colour just under the word") {
    SpellOn on;
    Harness h;
    auto   &e = h.composer().edit();
    e.setText("hello wrold now");
    REQUIRE(until([&] { return e.squiggles().size() == 1; }));
    pump(20);
    auto *hooks = app().platform().testHooks();
    REQUIRE(hooks != nullptr);
    const float     s    = h.win->scale();
    const ui::RectF r    = e.windowRect();
    const uint32_t  d    = ui::color(ui::C::Danger);
    const auto      near = [d](uint32_t px) {
        for (int sh : {0, 8, 16})
            if (std::abs(int((px >> sh) & 0xff) - int((d >> sh) & 0xff)) > 40)
                return false;
        return true;
    };
    int       minX = 1 << 30, maxX = -1, minY = 1 << 30, maxY = -1;
    const int x0 = int(r.x * s), x1 = int((r.x + r.w) * s), y0 = int(r.y * s),
              y1 = int((r.y + r.h) * s);
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            uint32_t px = 0;
            hooks->readPixel(h.win->native(), x, y, &px);
            if (near(px)) {
                minX = std::min(minX, x), maxX = std::max(maxX, x);
                minY = std::min(minY, y), maxY = std::max(maxY, y);
            }
        }
    REQUIRE(maxX >= 0);
    // One short wavy band, about a word wide and a few pixels high.
    CHECK(maxY - minY <= int(4 * s));
    CHECK(maxX - minX > int(20 * s) && maxX - minX < int(80 * s));
}

TEST("scheduled: a new name of mine shows on the cards, the list itself unchanged") {
    Harness h;
    h.backend.schedule = true;
    h.sh->workspaceChanged();
    h.sidebar().rebuild();
    pump();
    model::Store::ScheduledItem s;
    s.id   = "S1";
    s.conv = h.conv("C0DESIGN");
    s.at   = base::nowSecs() + 3600;
    s.text = "later";
    h.store.setScheduled({s});
    pump();
    h.sh->showPage(shell::Shell::Page::Scheduled);
    pump();
    shell::ScheduledPage *p = h.sh->scheduledPage();
    REQUIRE(p->cardCount() == 1);
    CHECK_FALSE(hasText(p, "Alex Renamed"));
    h.store.user(h.store.me).displayName = "Alex Renamed";
    h.store.usersChanged();
    pump();
    CHECK(hasText(p, "Alex Renamed"));
}
