// Agent thread links in the shell: the robot in the hover toolbar of a
// Slack workspace's message (none in the Claude Code workspace, none without
// one), the session picker it opens, the link it makes — the branch asked
// with the message — and the robot active on the linked thread after it.
#include "app/claude/links.h"
#include "app/fake/fake_backend.h"
#include "app/model/jobs.h"
#include "app/model/null_backend.h"
#include "base/file.h"
#include "base/process.h"
#include "base/time.h"
#include "plat/testing.h"
#include "screens/shell/shell.h"
#include "support/test.h"
#include "ui/controls.h"

#ifdef MSGA_HAVE_MESSAGES
#include "app/screens/common/icon_button.h"
#include "gfx/icons_generated.h"
#include "app/screens/messages/image_cache.h"
#include "app/screens/messages/message_list.h"
#include "app/screens/messages/rows.h"
#include "app/screens/messages/thread_panel.h"
#include "screens/settings/settings_dialog.h"
#include "screens/shell/session_dialogs.h"
#include "screens/shell/shortcuts.h"
#include "screens/shell/threads_page.h"

#include <memory>
#include "prim/fn.h"

using namespace model;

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

bool until(const prim::Fn<bool()> &done, int ms = 3000) {
    const int64_t end = base::monotonicMs() + ms;
    while (!done()) {
        if (base::monotonicMs() > end)
            return false;
        app().pump(5);
    }
    return true;
}

// The Slack workspace: the fixture, its threads read from the Store, the
// agent's posts taken.
struct OwFake : fake::FakeBackend {
    OwFake(Store &st, plat::App &a) : fake::FakeBackend(st, a), _app(a) {}
    int  posts = 0;
    void postAgentReply(ConvRef, Ts, std::string, std::string, PostDone done) override {
        ++posts;
        const Ts ts = base::nowMicros();
        _app.post([done, ts] { done(ts, {}); });
    }
    void loadThreadReplies(ConvRef c, Ts root, Ts, RepliesDone done) override {
        std::vector<ThreadReply> out;
        if (const Message *m = _store.findMessage(c, root)) {
            out.emplace_back();
            out.back().message = m->clone();
        }
        auto shared = std::make_shared<std::vector<ThreadReply>>(std::move(out));
        _app.post([done, shared] { done(std::move(*shared), {}); });
    }
    Capabilities capabilities() const override {
        Capabilities c     = fake::FakeBackend::capabilities();
        c.messageReminders = saves;
        return c;
    }
    Service    service() const override { return svc; }
    bool       saves = true;
    Service    svc   = Service::Slack;
    plat::App &_app;
};

// The Claude Code workspace: one session to pick, the branch asked.
struct AgentsFake : NullBackend {
    using NullBackend::NullBackend;
    std::string      asked, prompt;
    bool             hold = false; // the sessions wait for release()
    prim::Fn<void()> release;
    void             findAgentSessions(prim::Fn<void(std::vector<FoundSession>)> done) override {
        FoundSession s;
        s.id           = "sid-1";
        s.title        = "Importer rewrite";
        s.folder       = "/tmp/importer";
        s.lastActiveMs = 1;
        release        = [done, s] { done({s}); };
        if (!hold)
            release();
    }
    ConvRef addFoundSession(const std::string &id) override {
        return id == "sid-1" ? _store.findConversation("s1") : kNoConv;
    }
    void startAgentBranch(
        const std::string &session,
        std::string        p,
        std::vector<std::string>,
        std::vector<std::string>,
        AgentBranchDone,
        AgentTurnFn
    ) override {
        asked  = session;
        prompt = std::move(p);
    }
};

struct Harness {
    Store                          store, ccStore;
    OwFake                         backend{store, app().platform()};
    AgentsFake                     agents{ccStore};
    screens::ImageCache            images{app().platform()};
    screens::Context               ctx{app(), store, backend, images, {}, {}, {}, {}, {}};
    shell::Settings                settings;
    std::unique_ptr<ui::Window>    win;
    std::unique_ptr<shell::Shell>  sh;
    std::string                    dir = base::test::makeTempDir("links_ui_");
    std::unique_ptr<claude::Links> links;
    ConvRef                        design = kNoConv;

    Harness() {
        backend.setFixture(MSGA_TEST_ASSETS, base::fromLocal(2026, 9, 21, 16, 0));
        bool done = false;
        backend.connect([&](bool ok, const std::string &) { done = ok; });
        until([&] { return done; });
        Conversation s;
        s.id   = "s1";
        s.kind = ConvKind::Dm;
        ccStore.addConversation(std::move(s));
        plat::WindowDesc d;
        d.size        = {1200, 800};
        d.decorations = plat::Decorations::Custom;
        win           = std::make_unique<ui::Window>(d);
        sh            = std::make_unique<shell::Shell>(ctx, *win, settings, std::string());
        design        = store.findConversation("C0DESIGN");
        sh->open(design);
        until([&] { return !store.conversation(design).messages.empty(); });
        for (int i = 0; i < 10; ++i)
            app().pump(2);
    }
    ~Harness() {
        sh->setAgentLinks(nullptr);
        links.reset();
        sh.reset();
        win.reset();
        model::waitBackground();
        base::test::removeTree(dir);
    }
    // withAgents false: no Claude Code workspace (the links are there all
    // the same, as in the app).
    void startLinks(bool withAgents = true) {
        links = std::make_unique<claude::Links>(app().platform(), dir + "/links.json", dir);
        links->attach(store, backend);
        links->ready(store);
        if (withAgents) {
            links->setAgents(&ccStore, &agents);
            links->agentsReady();
        }
        sh->setAgentLinks(links.get());
    }
    void pressEnter() {
        auto *t = app().platform().testHooks();
        t->injectKey(win->native(), plat::Key::Enter, true);
        t->injectKey(win->native(), plat::Key::Enter, false);
        for (int i = 0; i < 4; ++i)
            app().pump(2);
    }
    void ctrlShift(plat::Key k, bool repeat = false) {
        plat::Event key;
        key.type   = plat::EventType::KeyDown;
        key.key    = k;
        key.mods   = plat::primaryMod() | plat::ModShift;
        key.repeat = repeat;
        win->handle(key);
        for (int i = 0; i < 6; ++i)
            app().pump(2);
    }
    // Ctrl+Shift+B; true: the session picker came.
    bool askKey() {
        ctrlShift(plat::Key::B);
        ui::Popup *top = win->topPopup();
        return top && find(top, "Importer rewrite", true);
    }
    void hover(ui::View *v) {
        const ui::RectF r = v->windowRect();
        app().platform().testHooks()->injectPointerMove(win->native(), {r.x + 300, r.y + r.h / 2});
        for (int i = 0; i < 4; ++i)
            app().pump(2);
    }
    // Hovers the newest message: its toolbar's robot, or null.
    screens::IconButton *hoverNewest(Ts *ts) {
        ui::View   *robot = nullptr;
        const auto &msgs  = store.conversation(design).messages;
        *ts               = msgs.back().ts;
        // The newest row sits at the bottom of the message area.
        auto *h           = app().platform().testHooks();
        for (float y = 650; y > 200 && !robot; y -= 10) {
            h->injectPointerMove(win->native(), {700, y});
            for (int i = 0; i < 4; ++i)
                app().pump(2);
            robot = find(&win->root(), "Ask agent");
            if (!robot)
                robot = find(&win->root(), "Open agent thread");
            if (robot && !robot->visible())
                robot = nullptr;
        }
        return static_cast<screens::IconButton *>(robot);
    }
    static ui::View *find(ui::View *v, std::string_view tip, bool byName = false) {
        if ((byName ? v->accessibleName() : v->tooltip()) == tip)
            return v;
        for (size_t i = 0; i < v->childCount(); ++i)
            if (ui::View *f = find(v->child(i), tip, byName))
                return f;
        return nullptr;
    }
};

} // namespace

TEST("links ui: no Claude Code workspace, no robot") {
    Harness h;
    Ts      ts = 0;
    CHECK(h.hoverNewest(&ts) == nullptr);
    // The toolbar is there all the same.
    CHECK(Harness::find(&h.win->root(), "More actions") != nullptr);
}

TEST("links ui: Ctrl+Shift+A saves the message under the pointer, and unsaves it") {
    Harness h;
    h.startLinks();
    Ts ts = 0;
    REQUIRE(h.hoverNewest(&ts) != nullptr);
    h.sh->composer().edit().focus(); // a text field leaves the key alone
    for (bool saved : {true, false}) {
        h.ctrlShift(plat::Key::A);
        CHECK(h.store.findMessage(h.design, ts)->saved == saved);
        h.ctrlShift(plat::Key::A, true); // held down: still the one press
        CHECK(h.store.findMessage(h.design, ts)->saved == saved);
    }
}

TEST("links ui: where messages can't be saved Ctrl+Shift+A says why") {
    Harness h;
    h.backend.saves = false;
    Ts ts           = 0;
    h.hoverNewest(&ts);
    h.ctrlShift(plat::Key::A);
    CHECK_FALSE(h.store.findMessage(h.design, ts)->saved);
    // Slack on app keys: the settings convert it to a session.
    ui::Popup *notice = h.win->topPopup();
    REQUIRE(notice != nullptr);
    CHECK_FALSE(h.sh->errorBanner()->visible());
    auto *open = static_cast<ui::Button *>(Harness::find(notice, "Open settings", true));
    REQUIRE(open != nullptr);
    open->onClick();
    for (int i = 0; i < 6; ++i)
        app().pump(2);
    REQUIRE(h.sh->settingsDialog() != nullptr);
    CHECK(h.sh->settingsDialog()->page() == settings::SettingsDialog::Page::System);
}

TEST("links ui: a service that can't save messages says so on Ctrl+Shift+A") {
    Harness h;
    h.backend.saves = false;
    h.backend.svc   = Backend::Service::Other;
    h.ctrlShift(plat::Key::A);
    CHECK(h.win->topPopup() == nullptr);
    CHECK(h.sh->errorBanner()->visible());
}

TEST("links ui: the robot opens the session picker; a pick links the thread and asks") {
    Harness h;
    h.startLinks();
    Ts                   ts    = 0;
    screens::IconButton *robot = h.hoverNewest(&ts);
    REQUIRE(robot != nullptr);
    CHECK(robot->icon() == gfx::Icon::Bot);
    CHECK(robot->ink() != ui::C::Accent);
    CHECK(h.askKey()); // as a click on the robot
    // The picker: the session, no "Create a session"; Enter picks the first.
    ui::Popup *picker = h.win->topPopup();
    REQUIRE(picker != nullptr);
    CHECK(Harness::find(picker, "Importer rewrite", true) != nullptr);
    CHECK(Harness::find(picker, "Create a session", true) == nullptr);
    auto *t = app().platform().testHooks();
    t->injectKey(h.win->native(), plat::Key::Enter, true);
    t->injectKey(h.win->native(), plat::Key::Enter, false);
    REQUIRE(until([&] { return !h.agents.asked.empty(); }));
    CHECK(h.win->topPopup() == nullptr);
    CHECK_STR(h.agents.asked, "s1");
    REQUIRE(h.links->all().size() == 1);
    const model::Message *m    = h.store.findMessage(h.design, ts);
    const Ts              root = m && m->isReply() ? m->threadTs : ts;
    CHECK(h.links->find(h.store, h.design, root) != nullptr);
    CHECK(h.backend.posts == 1); // the status line
    CHECK(h.agents.prompt.find("<pasted_content>") != std::string::npos);
    // The robot shows the thread linked now.
    h.sh->setAgentLinks(h.links.get()); // a fresh look at the toolbar
    REQUIRE(until([&] { return robot->ink() == ui::C::Accent; }));
    CHECK_STR(robot->tooltip(), "Open agent thread");
}

TEST("links ui: with no agent set up the key says so and leads to the settings") {
    Harness h;
    h.startLinks(false);
    Ts ts = 0;
    CHECK(h.hoverNewest(&ts) == nullptr);
    CHECK_FALSE(h.askKey());
    ui::Popup *notice = h.win->topPopup();
    REQUIRE(notice != nullptr);
    CHECK(Harness::find(notice, "Ask agent", true) != nullptr);
    CHECK_FALSE(h.askKey()); // once
    CHECK(h.win->topPopup() == notice);
    auto *open = static_cast<ui::Button *>(Harness::find(notice, "Open settings", true));
    REQUIRE(open != nullptr);
    open->onClick();
    for (int i = 0; i < 6; ++i)
        app().pump(2);
    REQUIRE(h.sh->settingsDialog() != nullptr);
    CHECK(h.sh->settingsDialog()->page() == settings::SettingsDialog::Page::Ai);
}

TEST("links ui: with no message chosen the keys say how to choose one") {
    Harness    h;
    const auto told = [&](std::string_view key) {
        const bool out =
            h.win->topPopup() == nullptr && h.sh->errorBanner()->visible() &&
            h.sh->errorBanner()->text().find("choose one with Tab") != std::string::npos &&
            h.sh->errorBanner()->text().find(key) != std::string::npos;
        h.sh->errorBanner()->setVisible(false);
        return out;
    };
    const std::string b = shell::shortcuts::nativeKeys(shell::shortcuts::Id::AskAgent);
    const std::string a = shell::shortcuts::nativeKeys(shell::shortcuts::Id::SaveMessage);
    h.startLinks(false);
    h.settings.externalAgents = "Notes: cat";
    CHECK_FALSE(h.askKey());
    CHECK(told(b));
    h.settings.externalAgents.clear();
    h.links->setAgents(&h.ccStore, &h.agents);
    CHECK_FALSE(h.askKey());
    CHECK(told(b));
    h.ctrlShift(plat::Key::A);
    CHECK(told(a));
}

TEST("links ui: the key asks about no message that is covered or gone from the screen") {
    Harness h;
    h.startLinks();
    Ts                   ts    = 0;
    screens::IconButton *robot = h.hoverNewest(&ts);
    REQUIRE(robot != nullptr);
    // Its menu open: that has the keys.
    static_cast<screens::IconButton *>(Harness::find(robot->parent(), "More actions"))->activate();
    REQUIRE(h.win->topPopup() != nullptr);
    CHECK_FALSE(h.askKey());
    h.win->closePopup(h.win->topPopup());
    // The search over the messages, then a page in their place.
    h.sh->openSearch();
    CHECK_FALSE(h.askKey());
    h.sh->openSearch(); // closed again
    REQUIRE(h.hoverNewest(&ts) != nullptr);
    h.sh->showPage(shell::Shell::Page::Saved);
    CHECK_FALSE(h.askKey());
}

TEST("links ui: the key asks about the message chosen by keyboard, not the one under the pointer") {
    Harness h;
    h.startLinks();
    // A thread open, the pointer on its last message.
    Ts root = 0;
    for (const Message &m : h.store.conversation(h.design).messages)
        if (m.replyCount > 0)
            root = m.ts;
    REQUIRE(root != 0);
    h.sh->openThread(h.design, root);
    auto &thread = static_cast<screens::ThreadPanel *>(h.sh->threadPanel())->list();
    REQUIRE(until([&] { return thread.list().firstVisible() >= 0; }));
    h.hover(thread.list().viewFor(thread.list().lastVisible()));
    REQUIRE(thread.toolbarRow() != nullptr);
    auto &list = *static_cast<screens::MessageList *>(h.sh->messagesView());
    h.win->setFocus(&list.list(), true); // as Tab does
    for (int i = 0; i < 4; ++i)
        app().pump(2);
    REQUIRE(list.toolbarRow() != nullptr);
    const Message *m = h.store.findMessage(h.design, list.toolbarRow()->ts());
    REQUIRE(m != nullptr);
    const Ts chosen = m->isReply() ? m->threadTs : m->ts;
    REQUIRE(chosen != root);
    REQUIRE(h.askKey());
    h.pressEnter();
    REQUIRE(until([&] { return !h.agents.asked.empty(); }));
    CHECK(h.links->find(h.store, h.design, chosen) != nullptr);
    CHECK(h.links->find(h.store, h.design, root) == nullptr);
}

TEST("links ui: the key asks from a card of the Threads page too") {
    Harness h;
    h.startLinks();
    h.sh->showPage(shell::Shell::Page::Threads);
    shell::ThreadsPage &page = *h.sh->threadsPage();
    REQUIRE(until([&] { return page.cardCount() > 0; }));
    for (int i = 0; i < 10; ++i)
        app().pump(2);
    auto *list = static_cast<screens::MessageList *>(page.card(0).rootList());
    h.hover(list);
    REQUIRE(list->toolbarRow() != nullptr);
    // Saved from the menu there: the toolbar's bookmark shows it.
    const Ts ts = list->toolbarRow()->ts();
    CHECK(Harness::find(list, "Remove from saved") == nullptr);
    list->runMenuAction(ts, screens::MessageList::kSave);
    CHECK(Harness::find(list, "Remove from saved") != nullptr);
    CHECK(h.askKey());
}

TEST("links ui: none in the Claude Code workspace's own messages") {
    Harness h;
    h.startLinks();
    // The open Store as the agents' own: nothing offered.
    h.links->setAgents(&h.store, &h.agents);
    h.links->agentsReady();
    Ts ts = 0;
    CHECK(h.hoverNewest(&ts) == nullptr);
    CHECK_FALSE(h.askKey());
    CHECK(h.win->topPopup() == nullptr);
    CHECK_STR(
        h.sh->errorBanner()->text(), "This is the agent's own workspace: just write to it here."
    );
    CHECK(h.sh->errorBanner()->visible());
}

TEST("links ui: external agents: a name and a Bash command a line, lines without both skipped") {
    const auto agents = shell::parseExternalAgents(
        "Notes: cat >> notes.txt\nno colon\n : nameless\nEmpty:  \n Tmux : a:b | c \n"
    );
    REQUIRE(agents.size() == 2);
    CHECK_STR(agents[0].name, "Notes");
    CHECK_STR(agents[0].command, "cat >> notes.txt");
    CHECK_STR(agents[1].name, "Tmux");
    CHECK_STR(agents[1].command, "a:b | c");
}

TEST("links ui: an external agent alone opens the editor at once; it sends the edited quote") {
    Harness           h;
    const bool        bash = !base::findExecutable("bash").empty();
    const std::string out  = h.dir + "/asked.txt";
    // Only the exact edited text succeeds (and is written out); the command
    // reads it from stdin, never as shell code.
    h.settings.externalAgents =
        "Notes: t=$(cat); [[ $t == $'edited $(printf unintended)\\nsecond line' ]] && "
        "printf %s \"$t\" > '" +
        out + "'";
    h.startLinks(false);
    Ts                   ts    = 0;
    screens::IconButton *robot = h.hoverNewest(&ts);
    REQUIRE(robot != nullptr);
    robot->activate();
    for (int i = 0; i < 4; ++i)
        app().pump(2);
    ui::Popup *dialog = h.win->topPopup(); // the only choice: no picker
    REQUIRE(dialog != nullptr);
    CHECK(Harness::find(dialog, "Ask Notes", true) != nullptr);
    REQUIRE(h.win->focusView() != nullptr && dialog->isAncestorOf(h.win->focusView()));
    auto                 *edit = static_cast<ui::TextEdit *>(h.win->focusView());
    const model::Message *m    = h.store.findMessage(h.design, ts);
    REQUIRE(m != nullptr);
    CHECK(edit->text().starts_with("> "));
    CHECK(
        edit->text().find(h.store.permalink(h.design, ts, m->isReply() ? m->threadTs : 0)) !=
        std::string::npos
    );
    static_cast<ui::Button *>(Harness::find(dialog, "Why?", true))->activate();
    CHECK(edit->text().ends_with("what you need from me."));
    if (!bash)
        return;
    // A failing command: the dialog stays with the text and says why.
    auto *send = static_cast<ui::Button *>(Harness::find(dialog, "Send", true));
    REQUIRE(send != nullptr);
    edit->setText("a draft to retry");
    send->activate();
    REQUIRE(until([&] { return send->enabled(); }, 10000));
    CHECK(h.win->topPopup() == dialog);
    CHECK(Harness::find(dialog, "The agent's command failed.", true) != nullptr);
    CHECK_STR(std::string(edit->text()), "a draft to retry");
    CHECK_FALSE(file::exists(out));
    // Ctrl/Cmd+Enter sends; success closes it.
    edit->setText("edited $(printf unintended)\nsecond line");
    ui::Event submit{ui::EventType::KeyDown};
    submit.key  = plat::Key::Enter;
    submit.mods = plat::primaryMod();
    REQUIRE(edit->onEvent(submit));
    REQUIRE(until([&] { return h.win->topPopup() == nullptr; }, 10000));
    std::string written;
    REQUIRE(file::readAll(out, &written));
    CHECK_STR(written, "edited $(printf unintended)\nsecond line");
}

TEST("links ui: several external agents without sessions are picked from a list") {
    Harness h;
    h.settings.externalAgents = "Notes: cat > /dev/null\nTmux: cat > /dev/null";
    h.startLinks(false);
    Ts                   ts    = 0;
    screens::IconButton *robot = h.hoverNewest(&ts);
    REQUIRE(robot != nullptr);
    robot->activate();
    for (int i = 0; i < 4; ++i)
        app().pump(2);
    ui::Popup *picker = h.win->topPopup();
    REQUIRE(picker != nullptr);
    CHECK(Harness::find(picker, "Notes", true) != nullptr);
    CHECK(Harness::find(picker, "Tmux", true) != nullptr);
    CHECK(Harness::find(picker, "Importer rewrite", true) == nullptr); // no sessions to list
    h.pressEnter();
    CHECK(Harness::find(h.win->topPopup(), "Ask Notes", true) != nullptr);
}

TEST("links ui: the picker lists the external agents before the sessions") {
    Harness h;
    h.settings.externalAgents = "Notes: cat > /dev/null";
    h.startLinks();
    Ts                   ts    = 0;
    screens::IconButton *robot = h.hoverNewest(&ts);
    REQUIRE(robot != nullptr);
    robot->activate();
    for (int i = 0; i < 6; ++i)
        app().pump(2);
    ui::Popup *picker = h.win->topPopup();
    REQUIRE(picker != nullptr);
    CHECK(Harness::find(picker, "Notes", true) != nullptr);
    CHECK(Harness::find(picker, "Importer rewrite", true) != nullptr);
    h.pressEnter(); // the first: the external agent, nothing linked
    CHECK(h.win->topPopup() != picker);
    CHECK(Harness::find(h.win->topPopup(), "Ask Notes", true) != nullptr);
    CHECK(h.links->all().empty());
    CHECK(h.agents.asked.empty());
}

TEST("links ui: sessions that arrive late leave the picker's selection where it is") {
    Harness h;
    h.settings.externalAgents = "Notes: cat > /dev/null\nTmux: cat > /dev/null";
    h.agents.hold             = true;
    h.startLinks();
    Ts                   ts    = 0;
    screens::IconButton *robot = h.hoverNewest(&ts);
    REQUIRE(robot != nullptr);
    robot->activate();
    for (int i = 0; i < 4; ++i)
        app().pump(2);
    auto *t = app().platform().testHooks();
    t->injectKey(h.win->native(), plat::Key::Down, true);
    t->injectKey(h.win->native(), plat::Key::Down, false);
    app().pump(2);
    REQUIRE(h.agents.release);
    h.agents.release();
    app().pump(2);
    CHECK(Harness::find(h.win->topPopup(), "Importer rewrite", true) != nullptr);
    h.pressEnter();
    CHECK(Harness::find(h.win->topPopup(), "Ask Tmux", true) != nullptr);
}

#endif // MSGA_HAVE_MESSAGES
