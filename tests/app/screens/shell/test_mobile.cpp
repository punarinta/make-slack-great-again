// The phone interface's shell (screens/shell/shell_mobile.cpp, MSGA_MOBILE
// builds only): one pane at a time, and the way back through them.
#include "app/fake/fake_backend.h"
#include "base/time.h"
#include "plat/testing.h"
#include "screens/settings/settings_dialog.h"
#include "screens/shell/composer.h"
#include "screens/shell/header.h"
#include "screens/shell/shell.h"
#include "support/test.h"
#include "ui/scroll.h"

#include "app/screens/messages/image_cache.h"

#include <memory>

using namespace model;

namespace {

ui::App &app() {
    static std::unique_ptr<ui::App> a = [] {
        std::string err;
        return ui::App::create(&err);
    }();
    return *a;
}

void pump(int n = 10) {
    for (int i = 0; i < n; ++i)
        app().pump(2);
}

bool shown(const ui::View *v) {
    while (v && v->visible())
        v = v->parent();
    return !v;
}

struct Phone {
    Store                         store;
    fake::FakeBackend             backend{store, app().platform()};
    screens::ImageCache           images{app().platform()};
    screens::Context              ctx{app(), store, backend, images, {}, {}, {}, {}, {}};
    shell::Settings               settings;
    std::unique_ptr<ui::Window>   win;
    std::unique_ptr<shell::Shell> sh;

    Phone() {
        backend.setFixture(MSGA_TEST_ASSETS, base::fromLocal(2026, 9, 21, 16, 0));
        bool done = false;
        backend.connect([&](bool ok, const std::string &) { done = ok; });
        const int64_t end = base::monotonicMs() + 10000;
        while (!done && base::monotonicMs() < end)
            app().pump(5);
        plat::WindowDesc d;
        d.size        = {390, 844};
        d.decorations = plat::Decorations::Custom;
        win           = std::make_unique<ui::Window>(d);
        sh            = std::make_unique<shell::Shell>(ctx, *win, settings, std::string());
        pump();
    }
    ConvRef design() const { return store.findConversation("C0DESIGN"); }
    bool    list() { return shown(&sh->sidebar()) && shown(sh->rail()); }
    bool    chat() { return shown(sh->messagesView()); }
    float   right(const ui::View &v) {
        const ui::RectF r = v.windowRect();
        return r.x + r.w;
    }
};

} // namespace

TEST("mobile: starts on the channel list, alone and as wide as the window") {
    Phone p;
    CHECK(p.list());
    CHECK(!p.chat());
    CHECK(p.right(p.sh->sidebar()) == p.win->size().w);
    CHECK(!p.sh->mobileBack()); // nothing further back
    CHECK(p.list());
}

TEST("mobile: a conversation takes the window, Back returns to the list") {
    Phone p;
    p.sh->open(p.design());
    pump();
    CHECK(p.chat());
    CHECK(!p.list());
    CHECK(shown(&p.sh->header()));
    CHECK(p.right(*p.sh->messagesView()) <= p.win->size().w);
    CHECK(p.win->focusView() != &p.sh->composer().edit()); // no keyboard unasked
    CHECK(p.sh->mobileBack());
    pump();
    CHECK(p.list());
    CHECK(!p.chat());
    // The same row again (still the open conversation).
    p.sh->open(p.design());
    pump();
    CHECK(p.chat());
}

TEST("mobile: a thread covers the messages and their header; Back closes it first") {
    Phone p;
    p.sh->open(p.design());
    pump();
    Ts root = 0;
    for (const Message &m : p.store.conversation(p.design()).messages)
        if (m.replyCount > 0)
            root = m.ts;
    REQUIRE(root != 0);
    p.sh->openThread(p.design(), root);
    pump();
    CHECK(p.sh->threadOpen());
    CHECK(!p.chat());
    CHECK(!shown(&p.sh->header()));
    CHECK(p.sh->mobileBack());
    pump();
    CHECK(!p.sh->threadOpen());
    CHECK(p.chat());
    CHECK(shown(&p.sh->header()));
    CHECK(p.sh->mobileBack());
    pump();
    CHECK(p.list());
}

TEST("mobile: a page opens over the list and goes back to it") {
    Phone p;
    p.sh->showPage(shell::Shell::Page::Threads);
    pump();
    CHECK(p.sh->pageOpen(shell::Shell::Page::Threads));
    CHECK(!p.list());
    CHECK(p.sh->mobileBack());
    pump();
    CHECK(p.list());
}

TEST("mobile: Settings covers the window; Back closes it and leaves the list") {
    Phone p;
    p.sh->openSettings();
    pump();
    CHECK(p.sh->settingsDialog() != nullptr);
    CHECK(p.sh->mobileBack());
    pump(30);
    CHECK(p.sh->settingsDialog() == nullptr);
    CHECK(p.list());
}

TEST("mobile: a sideways swipe on the theme cards moves them, not the page back") {
    using P = plat::ScrollPhase;
    Phone p;
    p.sh->openSettings();
    pump();
    // The section list comes first; a tap opens the page.
    app().platform().testHooks()->injectPointerMove(p.win->native(), {100, 75});
    for (bool down : {true, false})
        app().platform().testHooks()->injectButton(p.win->native(), plat::Button::Left, down);
    pump();
    ui::View *card = p.sh->settingsDialog()->find("Light Purple");
    REQUIRE(card != nullptr);
    auto *strip = static_cast<ui::HScroll *>(card->parent()->parent());
    REQUIRE(strip->canScroll());
    const ui::RectF r = card->windowRect();
    app().platform().testHooks()->injectPointerMove(p.win->native(), {r.x + 20, r.y + 20});
    app().platform().testHooks()->injectPhasedScroll(p.win->native(), 0, 0, P::Begin);
    for (int i = 0; i < 10; ++i)
        app().platform().testHooks()->injectPhasedScroll(p.win->native(), 20, 0, P::Update);
    pump();
    CHECK(strip->scrollOffset() > 100); // the last card
    for (int i = 0; i < 20; ++i)
        app().platform().testHooks()->injectPhasedScroll(p.win->native(), -20, 0, P::Update);
    pump();
    CHECK(strip->scrollOffset() == 0);
    CHECK(p.sh->settingsDialog() != nullptr); // no Back
}
