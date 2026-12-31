// Headless tests for the messages screens: image cache, grouping, date
// separators, anchoring on live appends (the fake backend's auto-replies),
// row actions, thread mode, URL images (RemoteImages) and the loading /
// empty states.
#include "app/fake/fake_backend.h"
#include "app/llm/audio_transcriber.h"
#include "app/llm/service.h"
#include "app/media/audio_player.h"
#include "support/fake_llm_server.h"
#include "app/model/jobs.h"
#include "app/screens/common/avatar_initial.h"
#include "app/screens/common/file_dialogs.h"
#include "app/screens/common/icon_button.h"
#include "app/screens/common/message_rules.h"
#include "app/screens/common/message_text.h"
#include "app/screens/common/remote_images.h"
#include "app/screens/messages/audio_card.h"
#include "app/screens/messages/add_emoji.h"
#include "app/screens/messages/emoji_picker.h"
#include "app/screens/messages/image_cache.h"
#include "app/screens/messages/message_dialogs.h"
#include "app/screens/messages/message_list.h"
#include "app/screens/messages/rich.h"
#include "app/screens/messages/summary.h"
#include "app/screens/messages/thread_export.h"
#include "app/screens/messages/thread_panel.h"
#include "app/screens/messages/rows.h"
#include "app/screens/messages/table_view.h"
#include "app/screens/common/canvas_doc.h"
#include "base/str.h"
#include "base/file.h"
#include "base/json.h"
#include "base/process.h"
#include "support/test.h"
#include "gfx/icons_generated.h"
#include "base/time.h"
#include "plat/audio.h"
#include "plat/testing.h"
#include "ui/controls.h"

#include <algorithm>
#include <climits>
#include <atomic>
#include <chrono>
#include <new>
#include <thread>
#include <cmath>
#include <cstring>
#include <ctime>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#endif
#include <cstdlib>
#include <random>
#include "prim/fn.h"
#include <memory>

using namespace screens;
using Kind = MessageList::ItemKind;

// Heap allocations on this thread while counting (ImageCache lookups must
// make none). The replacement operator new serves the whole test binary, and
// the other suites in it count with these too (test_shell_ui.cpp).
namespace {
thread_local bool   tCountAllocs = false;
std::atomic<size_t> gAllocs{0};
} // namespace

void countAllocs(bool on) {
    tCountAllocs = on;
}
size_t testAllocs() {
    return gAllocs.load();
}

void *operator new(size_t n) {
    if (tCountAllocs)
        ++gAllocs;
    if (void *p = std::malloc(n ? n : 1))
        return p;
    std::abort(); // no exceptions in this build
}
void operator delete(void *p) noexcept {
    std::free(p);
}
void operator delete(void *p, size_t) noexcept {
    std::free(p);
}
// The nothrow pair too (std::stable_sort's buffer): left alone, it keeps the
// runtime's allocator (ASan's) while its memory comes back through ours.
void *operator new(size_t n, const std::nothrow_t &) noexcept {
    return operator new(n);
}
void operator delete(void *p, const std::nothrow_t &) noexcept {
    std::free(p);
}

namespace {

ui::App &app() {
    static std::unique_ptr<ui::App> a = [] {
        std::string err;
        auto        p = ui::App::create(&err);
        if (!p) {
            std::fprintf(stderr, "ui::App::create: %s\n", err.c_str());
            std::abort();
        }
        return p;
    }();
    return *a;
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

void pump(int n = 4) {
    for (int i = 0; i < n; ++i)
        app().pump(1);
}

// The newest message with this text: what a test just sent. Not simply the
// last one — the test fixture has messages at today's wall-clock times,
// which sort after a send made earlier in the day.
Ts sentTs(const model::Store &store, ConvRef conv, std::string_view text) {
    const auto &msgs = store.conversation(conv).messages;
    for (auto it = msgs.rbegin(); it != msgs.rend(); ++it)
        if (it->text == text)
            return it->ts;
    return 0;
}

std::string asset(const char *rel) {
    return std::string(MSGA_TEST_ASSETS) + "/" + rel;
}

// The fake backend, with Backend::downloadFile for https://….test/<rel>
// URLs (rel under the test assets), answering later like the real one.
struct DownloadingBackend : fake::FakeBackend {
    using fake::FakeBackend::FakeBackend;
    struct Asked {
        std::string url, to;
    };
    std::vector<Asked>       asked;
    std::vector<std::string> resolved;         // resolveChannel ids
    bool                     reminders = true; // Capabilities::messageReminders
    void         resolveChannel(const std::string &id) override { resolved.push_back(id); }
    Capabilities capabilities() const override {
        Capabilities c     = FakeBackend::capabilities();
        c.messageReminders = reminders;
        return c;
    }
    void downloadFile(const std::string &url, std::string toPath, Done done) override {
        asked.push_back({url, toPath});
        const size_t at = url.find(".test/");
        std::string  body;
        const bool   ok = at != std::string::npos &&
                          file::readAll(asset(url.substr(at + 6).c_str()), &body) &&
                          file::writeAtomic(toPath, body);
        app().platform().post([done, ok] { done(ok, ok ? "" : "http 404"); });
    }
};

struct Env {
    model::Store                        store;
    DownloadingBackend                  backend{store, app().platform()};
    ImageCache                          images{app().platform()};
    Context                             ctx{app(), store, backend, images};
    std::unique_ptr<ui::Window>         win;
    MessageList                        *list = nullptr;
    std::vector<std::pair<ConvRef, Ts>> threads;

    explicit Env(bool fixture) {
        app();
        ctx.openThread = [this](ConvRef c, Ts t) { threads.push_back({c, t}); };
        if (fixture) {
            backend.setFixture(MSGA_TEST_ASSETS, 0);
            bool done = false;
            backend.connect([&](bool ok, const std::string &) { done = ok; });
            until([&] { return done; });
        }
        plat::WindowDesc d;
        d.size = {800, 600};
        win    = std::make_unique<ui::Window>(d);
        list   = win->root().add<MessageList>(ctx);
        pump();
    }
    ~Env() { win.reset(); } // views before the store and cache they observe
    ConvRef   conv(const char *id) const { return store.findConversation(id); }
    // The live row showing message ts, or null.
    ui::View *row(Ts ts) {
        const auto &items = list->items();
        for (size_t i = 0; i < items.size(); ++i)
            if (items[i].ts == ts && items[i].kind == Kind::Message)
                return list->list().viewFor(int(i));
        return nullptr;
    }
};

// A hand-made conversation for layout-free item checks.
ConvRef addConv(model::Store &st, std::vector<model::Message> msgs) {
    model::User me;
    me.id          = "U1";
    me.displayName = "Me";
    st.me          = st.addUser(me);
    model::User mira;
    mira.id          = "U2";
    mira.displayName = "Mira";
    st.addUser(mira);
    model::Conversation c;
    c.id              = "C1";
    c.name            = "design";
    c.hasMoreBefore   = false;
    const ConvRef ref = st.addConversation(std::move(c));
    st.addPage(ref, std::move(msgs));
    return ref;
}

// `ago` seconds before now, moved earlier when a midnight falls between it
// and now, so that the next `ago` seconds stay on one local day. The tests
// that lay messages out from there count on a single day divider, which
// that midnight would split. (TZ is pinned to Stockholm, so this matters
// to anyone running the tests near 23:00 UTC.)
int64_t sameDayStart(int64_t ago) {
    int64_t t = base::nowSecs() - ago;
    while (base::localDay(t) != base::localDay(t + ago))
        t -= 60;
    return t;
}

model::Message msg(model::UserRef u, int64_t secs, const char *text) {
    model::Message m;
    m.user = u;
    m.ts   = secs * 1000000;
    m.text = text;
    return m;
}

ui::View *findByTooltip(ui::View *v, std::string_view needle) {
    if (v->tooltip().find(needle) != std::string::npos)
        return v;
    for (size_t i = 0; i < v->childCount(); ++i)
        if (ui::View *f = findByTooltip(v->child(i), needle))
            return f;
    return nullptr;
}

} // namespace

TEST("image: decodes off the UI thread, scales, masks circles, evicts by bytes") {
    ImageCache                cache(app().platform());
    const ImageCache::Request r{asset("avatars/mira.png"), 64, 64, ImageCache::Shape::Circle};
    CHECK(cache.get(r) == nullptr); // never blocks
    CHECK(cache.pending() == 1);
    REQUIRE(until([&] { return cache.pending() == 0; }));
    ImageCache::Bitmap b = cache.get(r);
    REQUIRE(b != nullptr);
    CHECK(b->width() == 64 && b->height() == 64);
    CHECK((b->pixels()[0] >> 24) == 0);               // the corner is masked out
    CHECK((b->pixels()[32 * 64 + 32] >> 24) == 0xff); // the middle is opaque
    CHECK(cache.bytes() == 64 * 64 * 4);
    const ImageCache::Request bad{asset("fixture.json"), 10, 10};
    cache.get(bad);
    REQUIRE(until([&] { return cache.pending() == 0; }));
    CHECK(cache.failed(bad) && cache.get(bad) == nullptr);
    // Animated GIF: all frames.
    const ImageCache::Request gif{asset("gifs/party-confetti.gif"), 80, 60};
    cache.frames(gif);
    REQUIRE(until([&] { return cache.pending() == 0; }));
    ImageCache::Frames f = cache.frames(gif);
    REQUIRE(f != nullptr);
    CHECK(f->size() > 1 && (*f)[0].frame.width() == 80);
    // Eviction: with a budget of one avatar, the GIF nobody holds goes and
    // the held avatar stays (dropping it would free nothing).
    f.reset();
    cache.setBudget(64 * 64 * 4);
    CHECK(cache.bytes() == 64 * 64 * 4);
    CHECK(cache.get(r) == b);
    int w = 0, h = 0;
    CHECK(cache.naturalSize(asset("avatars/mira.png"), &w, &h) && w == 256 && h == 256);
}

TEST("image: a held picture bigger than the budget stays, and doesn't push others out") {
    ImageCache                cache(app().platform(), 1000);
    ui::View                  view;
    const ImageCache::Request big{asset("avatars/mira.png"), 64, 64}; // 16384 bytes
    cache.get(big, &view);
    REQUIRE(until([&] { return cache.pending() == 0; }));
    ImageCache::Bitmap shown = cache.get(big); // what a view painting it holds
    REQUIRE(shown != nullptr);
    const ImageCache::Request small{asset("avatars/jonas.png"), 8, 8};
    cache.get(small);
    REQUIRE(until([&] { return cache.pending() == 0; }));
    CHECK(cache.get(big) == shown);     // not evicted (and decoded again)
    CHECK(cache.get(small) != nullptr); // nor pushed out by it
    CHECK(cache.bytes() == 16384 + 256);
    CHECK(cache.cachedBytes() == 256); // what clearing would free
    // Once no view holds it, the next delivery evicts it.
    shown.reset();
    const ImageCache::Request other{asset("avatars/lena.png"), 8, 8};
    cache.get(other);
    REQUIRE(until([&] { return cache.pending() == 0; }));
    CHECK(cache.bytes() == 256 + 256);
    CHECK(cache.get(small) != nullptr);
    CHECK(cache.get(other) != nullptr);
}

TEST("image: a picture no view shows goes after a while, a large one soon; a shown one stays") {
    ImageCache                cache(app().platform());
    const ImageCache::Request small{asset("avatars/mira.png"), 64, 64};
    const ImageCache::Request large{asset("avatars/jonas.png"), 800, 800}; // 2.4 MB
    const ImageCache::Request shown{asset("avatars/lena.png"), 800, 800};
    ImageCache::Handle        h; // asked for as a view that keeps it does
    for (const auto &r : {small, large, shown})
        cache.get(r, nullptr, &h);
    REQUIRE(until([&] { return cache.pending() == 0; }));
    ImageCache::Bitmap held = cache.get(shown, nullptr, &h); // what a view painting it holds
    cache.get(small, nullptr, &h);
    cache.get(large, nullptr, &h);
    const int64_t now = base::monotonicMs();
    cache.dropIdle(now + 1000);
    CHECK(cache.entryCount() == 3);
    cache.dropIdle(now + ImageCache::kLargeIdleMs + 1000);
    CHECK(cache.entryCount() == 2);
    CHECK(cache.bytes() == 64 * 64 * 4 + 800 * 800 * 4);
    cache.dropIdle(now + ImageCache::kIdleMs + 1000);
    CHECK(cache.bytes() == 800 * 800 * 4);
    CHECK(cache.get(shown) == held);
    // Asked for again: decoded again.
    CHECK(cache.get(large) == nullptr);
    REQUIRE(until([&] { return cache.pending() == 0; }));
    CHECK(cache.get(large) != nullptr);
}

TEST("image: one painted straight from the cache (an emoji in a text) isn't dropped as unshown") {
    ImageCache                cache(app().platform());
    const ImageCache::Request emoji{asset("avatars/mira.png"), 22, 22};
    cache.get(emoji);
    REQUIRE(until([&] { return cache.pending() == 0; }));
    // Still on screen, not repainted for long: the next paint must find it.
    cache.dropIdle(base::monotonicMs() + ImageCache::kIdleMs * 10);
    CHECK(cache.get(emoji) != nullptr);
}

TEST("image: how long a picture is kept counts from when its view let go") {
    ImageCache                cache(app().platform());
    const ImageCache::Request r{asset("avatars/mira.png"), 64, 64};
    ImageCache::Handle        h;
    cache.get(r, nullptr, &h);
    REQUIRE(until([&] { return cache.pending() == 0; }));
    ImageCache::Bitmap shown = cache.get(r, nullptr, &h);
    const int64_t      asked = base::monotonicMs();
    pump(200);
    cache.released(h);
    shown.reset();
    cache.dropIdle(asked + ImageCache::kIdleMs + 100);
    CHECK(cache.entryCount() == 1);
    cache.dropIdle(base::monotonicMs() + ImageCache::kIdleMs);
    CHECK(cache.entryCount() == 0);
}

TEST("image: closing the view of a large picture frees it within seconds, by itself") {
    Env              e(false);
    ImageCache       cache(app().platform());
    plat::WindowDesc d;
    d.size     = {900, 900};
    auto  win  = std::make_unique<ui::Window>(d);
    auto *view = win->root().add<CachedImage>(cache, asset("avatars/jonas.png"));
    view->style().size(800, 800);
    REQUIRE(until([&] { return cache.pending() == 0 && cache.bytes() > 0; }));
    pump(50); // painted, and past the first look at what is idle
    CHECK_FALSE(until([&] { return cache.bytes() == 0; }, ImageCache::kLargeIdleMs + 1500));
    win->root().remove(view);
    CHECK(until([&] { return cache.bytes() == 0; }, ImageCache::kLargeIdleMs * 3));
}

TEST("image: a picture delivered to a waiting view stays until the view asks again") {
    ImageCache                cache(app().platform(), 1000);
    ui::View                  waiter;
    const ImageCache::Request big{asset("avatars/mira.png"), 64, 64}; // 16384 bytes
    cache.get(big, &waiter);
    REQUIRE(until([&] { return cache.pending() == 0; }));
    // Another delivery before the waiter repaints: its picture stays.
    const ImageCache::Request small{asset("avatars/jonas.png"), 8, 8};
    cache.get(small);
    REQUIRE(until([&] { return cache.pending() == 0; }));
    CHECK(cache.get(big) != nullptr);
    // Asked again but not held: an ordinary entry, evicted on the next one
    // (and the small one, least recently used, with it).
    const ImageCache::Request other{asset("avatars/lena.png"), 8, 8};
    cache.get(other);
    REQUIRE(until([&] { return cache.pending() == 0; }));
    CHECK(cache.bytes() == 256);
    CHECK(cache.get(other) != nullptr);
}

TEST("image: CachedImage shows a placeholder, then the image, without blocking") {
    Env   e(false);
    auto *img = e.win->root().add<CachedImage>(
        e.images, asset("avatars/jonas.png"), ImageCache::Shape::Rounded, 6
    );
    img->style().size(36, 36).alignSelf(ui::Align::Start);
    pump();
    REQUIRE(until([&] { return e.images.pending() == 0; }));
    pump();
    uint32_t px = 0;
    REQUIRE(app().platform().testHooks()->readPixel(e.win->native(), 18, 18, &px));
    CHECK(px != ui::color(ui::C::Border)); // no longer the placeholder
}

TEST("image: a lookup of a cached picture allocates nothing; eviction is least recent first") {
    ImageCache        cache(app().platform());
    // Many entries: a lookup is a hash probe, not a walk over them.
    const std::string mira = asset("avatars/mira.png"), jonas = asset("avatars/jonas.png");
    for (int px = 8; px < 208; ++px)
        cache.get(ImageCache::Ref{mira, px, px});
    REQUIRE(until([&] { return cache.pending() == 0; }, 10000));
    CHECK(cache.entryCount() == 200);
    const ImageCache::Ref r{mira, 64, 64};
    REQUIRE(cache.get(r) != nullptr);
    const size_t before = testAllocs();
    countAllocs(true);
    bool all = true;
    for (int i = 0; i < 1000; ++i)
        all &= cache.get(ImageCache::Ref{mira, 8 + i % 200, 8 + i % 200}) != nullptr;
    countAllocs(false);
    CHECK(all);
    CHECK(testAllocs() == before);
    // Least recently used goes first: touch 64 px, then shrink the budget
    // to two entries' worth.
    const size_t two = size_t(64 * 64 + 207 * 207) * 4;
    cache.get(r);
    cache.get(ImageCache::Ref{mira, 207, 207});
    cache.setBudget(two);
    CHECK(cache.bytes() <= two);
    CHECK(cache.get(r) != nullptr);
    CHECK(cache.get(ImageCache::Ref{mira, 207, 207}) != nullptr);
    CHECK(cache.get(ImageCache::Ref{mira, 100, 100}) == nullptr); // evicted: decoding again
    REQUIRE(until([&] { return cache.pending() == 0; }));
    CHECK(cache.bytes() <= two);
    (void)jonas;
}

TEST("image: CachedImage keeps its ready picture; an eviction doesn't blank or re-decode it") {
    Env   e(false);
    auto *img = e.win->root().add<CachedImage>(
        e.images, asset("avatars/jonas.png"), ImageCache::Shape::Rounded, 6
    );
    img->style().size(36, 36).alignSelf(ui::Align::Start);
    pump();
    REQUIRE(until([&] { return e.images.pending() == 0; }));
    pump();
    uint32_t shown = 0;
    REQUIRE(app().platform().testHooks()->readPixel(e.win->native(), 18, 18, &shown));
    CHECK(shown != ui::color(ui::C::Border));
    const size_t held = e.images.bytes();
    e.images.setBudget(0); // everything but what a view holds evicted
    CHECK(held > 0 && e.images.bytes() == held);
    img->update();
    pump();
    CHECK(e.images.pending() == 0); // no decode asked for again
    uint32_t px = 0;
    REQUIRE(app().platform().testHooks()->readPixel(e.win->native(), 18, 18, &px));
    CHECK(px == shown);
    e.images.setBudget(size_t(48) << 20);
}

TEST("image: a resized CachedImage paints its picture until the new size is there") {
    Env   e(false);
    auto *img = e.win->root().add<CachedImage>(
        e.images, asset("avatars/jonas.png"), ImageCache::Shape::Rounded, 6
    );
    img->style().size(60, 60).alignSelf(ui::Align::Start);
    pump();
    REQUIRE(until([&] { return e.images.pending() == 0; }));
    pump();
    const size_t entries = e.images.entryCount();
    uint32_t     px      = 0;
    // A few pixels (a window dragged wider): no new decode until the size
    // has held still, the old picture painted meanwhile.
    img->style().size(62, 62);
    pump();
    CHECK(e.images.entryCount() == entries);
    REQUIRE(app().platform().testHooks()->readPixel(e.win->native(), 30, 30, &px));
    CHECK(px != ui::color(ui::C::Border));
    REQUIRE(until([&] { return e.images.entryCount() == entries + 1; }, 2000));
    REQUIRE(until([&] { return e.images.pending() == 0; }));
    // More than a tenth: asked for at once, still no placeholder.
    img->style().size(120, 120);
    pump();
    CHECK(e.images.entryCount() == entries + 2);
    REQUIRE(app().platform().testHooks()->readPixel(e.win->native(), 30, 30, &px));
    CHECK(px != ui::color(ui::C::Border));
    REQUIRE(until([&] { return e.images.pending() == 0; }));
}

TEST("image: natural sizes are memoised, from decodes too, with a negative entry for URLs") {
    {
        RemoteImages remote(app().platform(), nullptr, ""); // no disk: URLs are never there
        ImageCache   cache(app().platform());
        cache.setRemote(&remote);
        int w = 0, h = 0;
        // A file: one header read, then the memo.
        CHECK(cache.naturalSize(asset("avatars/sam.png"), &w, &h) && w > 0 && h > 0);
        CHECK(cache.sizeProbes() == 1);
        CHECK(cache.naturalSize(asset("avatars/sam.png"), &w, &h));
        CHECK(cache.sizeProbes() == 1);
        // Not an image: remembered as such.
        CHECK_FALSE(cache.naturalSize(asset("fixture.json"), &w, &h));
        CHECK_FALSE(cache.naturalSize(asset("fixture.json"), &w, &h));
        CHECK(cache.sizeProbes() == 2);
        // A URL not on disk: false, and not looked for again right away.
        CHECK_FALSE(cache.naturalSize("https://img.test/none.png", &w, &h));
        CHECK_FALSE(cache.naturalSize("https://img.test/none.png", &w, &h));
        CHECK(cache.sizeProbes() == 3);
        // A picture the worker decoded: its size came along, no probe.
        cache.get(ImageCache::Ref{asset("avatars/alex.png"), 20, 20});
        REQUIRE(until([&] { return cache.pending() == 0; }));
        CHECK(cache.naturalSize(asset("avatars/alex.png"), &w, &h) && w > 0 && h > 0);
        CHECK(cache.sizeProbes() == 3);
    }
}

TEST("image: failed entries are bounded, oldest dropped first") {
    ImageCache cache(app().platform());
    for (int i = 0; i < 300; ++i)
        cache.get(ImageCache::Ref{"/no/such/image-" + std::to_string(i) + ".png", 8, 8});
    REQUIRE(until([&] { return cache.pending() == 0; }));
    CHECK(cache.entryCount() == 256);
    // The newest are still remembered as failed; the oldest are asked for again.
    CHECK(cache.failed(ImageCache::Ref{"/no/such/image-299.png", 8, 8}));
    CHECK_FALSE(cache.failed(ImageCache::Ref{"/no/such/image-0.png", 8, 8}));
}

TEST("image: avatar tiles take the letter's hue; hsl() is the one colour formula") {
    CHECK(hsl(0, 1, 0.5f) == 0xffff0000u);
    CHECK(hsl(120, 1, 0.5f) == 0xff00ff00u);
    CHECK(hsl(240, 1, 0.25f) == 0xff000080u);
    CHECK(hsl(300, 0, 0.5f) == 0xff808080u);
    // 'A': hue 65 · 37 mod 360 = 245, HSL(245, 130, 100) on 0-255 scales.
    CHECK(initialHue("A") == 0xff3a3197u);
    CHECK(initialHue("a") != initialHue("A"));
}

TEST("image: animations decode at the asked size, frame by frame") {
    ImageCache                cache(app().platform());
    const ImageCache::Request r{asset("gifs/party-confetti.gif"), 80, 60};
    cache.frames(r);
    REQUIRE(until([&] { return cache.pending() == 0; }));
    ImageCache::Frames f = cache.frames(r);
    REQUIRE(f != nullptr);
    // Decoded at the asked size frame by frame: the cache holds frames × 80×60.
    CHECK(f->size() > 1);
    CHECK(cache.bytes() == f->size() * 80 * 60 * 4);
    for (const gfx::AnimFrame &a : *f)
        CHECK(a.frame.width() == 80 && a.frame.height() == 60);
}

TEST("image: a GIF too long to keep plays from its file, a frame at a time") {
    Env e(false);
    // Room for two 80×60 frames at most: the confetti GIF has more.
    e.images.setBudget(size_t(80) * 60 * 4 * 2 * 2);
    e.images.setPlayLarge(true); // off by default
    auto *img = e.win->root().add<CachedImage>(
        e.images, asset("gifs/party-confetti.gif"), ImageCache::Shape::Square
    );
    img->setAnimated(true);
    img->style().size(80, 60).alignSelf(ui::Align::Start);
    pump();
    REQUIRE(until([&] { return e.images.pending() == 0; }));
    pump();
    // The cache kept the first frame only; the view streams the rest.
    REQUIRE(img->stream() != nullptr);
    const size_t one = e.images.bytes();
    // Frames come one after another (the clock's steps, each decoded ahead).
    CHECK(until([&] { return img->stream() && img->stream()->shown() >= 4; }, 5000));
    CHECK(e.images.bytes() == one); // none of them held by the cache
    // Play large GIFs off: the first frame, still, as before.
    e.images.setPlayLarge(false);
    auto *off = e.win->root().add<CachedImage>(
        e.images, asset("gifs/party-confetti.gif"), ImageCache::Shape::Square
    );
    off->setAnimated(true);
    off->style().size(80, 60).alignSelf(ui::Align::Start);
    pump();
    REQUIRE(until([&] { return e.images.pending() == 0; }));
    pump();
    CHECK(off->stream() == nullptr);
    // …and says why; the one playing doesn't.
    CHECK_STR(off->stillNote(), "Large GIF: turn on Play large GIFs to play it");
    CHECK(img->stillNote().empty());
    // A cache with room for it all keeps the frames: no stream.
    Env   roomy(false);
    auto *whole = roomy.win->root().add<CachedImage>(
        roomy.images, asset("gifs/party-confetti.gif"), ImageCache::Shape::Square
    );
    whole->setAnimated(true);
    whole->style().size(80, 60).alignSelf(ui::Align::Start);
    pump();
    REQUIRE(until([&] { return roomy.images.pending() == 0; }));
    pump();
    CHECK(whole->stream() == nullptr);
    CHECK(roomy.images.bytes() > one);
}

TEST("image: animation off paints a still and holds one frame, not all of them") {
    Env e(false);
    e.images.setAnimate(false);
    auto *img = e.win->root().add<CachedImage>(
        e.images, asset("gifs/party-confetti.gif"), ImageCache::Shape::Square
    );
    img->setAnimated(true);
    img->style().size(80, 60).alignSelf(ui::Align::Start);
    pump();
    REQUIRE(until([&] { return e.images.pending() == 0; }));
    pump();
    const float  s   = img->windowScale();
    const size_t one = size_t(std::lround(80 * s)) * size_t(std::lround(60 * s)) * 4;
    CHECK(e.images.bytes() == one);
    uint32_t px = 0;
    REQUIRE(app().platform().testHooks()->readPixel(e.win->native(), 40, 30, &px));
    CHECK(px != ui::color(ui::C::Border)); // painted, not the placeholder
    // On again: the frames are asked for.
    e.images.setAnimate(true);
    img->update();
    pump();
    REQUIRE(until([&] { return e.images.pending() == 0; }));
    pump();
    CHECK(e.images.bytes() > one);
}

TEST("image: an animation no longer painted gives its frames back to the cache") {
    Env   e(false);
    auto *img = e.win->root().add<CachedImage>(
        e.images, asset("gifs/party-confetti.gif"), ImageCache::Shape::Square
    );
    img->setAnimated(true);
    img->style().size(80, 60).alignSelf(ui::Align::Start);
    pump();
    REQUIRE(until([&] { return e.images.pending() == 0; }));
    pump();
    REQUIRE(e.images.bytes() > 0);
    CHECK(e.images.cachedBytes() == 0); // in use: outside the budget
    // Hidden (a pooled row, a window in the tray): after a few frame steps
    // without a paint the frames count against the budget again.
    img->setVisible(false);
    CHECK(until([&] { return e.images.cachedBytes() == e.images.bytes(); }, 3000));
    // Shown again: taken back from the cache, no new decode.
    const size_t entries = e.images.entryCount();
    img->setVisible(true);
    pump();
    CHECK(e.images.pending() == 0 && e.images.entryCount() == entries);
    CHECK(until([&] { return e.images.cachedBytes() == 0; }, 1000));
}

TEST("image: a GIPHY .webp picture paints and animates where WebP is compiled in") {
    // Red for 100 ms, then blue for 150 ms, looping (tests/assets/webp).
    Env               e(false);
    const std::string path = asset("webp/two-frame-anim.webp");
    auto *img = e.win->root().add<CachedImage>(e.images, path, ImageCache::Shape::Square);
    img->setAnimated(isGifPath(path));
    img->style().size(40, 40).alignSelf(ui::Align::Start);
    pump();
    REQUIRE(until([&] { return e.images.pending() == 0; }));
    pump();
    const auto at = [&] {
        uint32_t px = 0;
        app().platform().testHooks()->readPixel(e.win->native(), 20, 20, &px);
        return px;
    };
    const auto red  = [](uint32_t c) { return ((c >> 16) & 0xff) > 200 && (c & 0xff) < 60; };
    const auto blue = [](uint32_t c) { return (c & 0xff) > 200 && ((c >> 16) & 0xff) < 60; };
#ifdef MSGA_GFX_WEBP
    CHECK(red(at()));                               // frame 0 painted
    CHECK(until([&] { return blue(at()); }, 1000)); // then frame 1
    CHECK(until([&] { return red(at()); }, 1000));  // and around again
#else
    // No decoder: it fails like any undecodable picture, nothing painted.
    CHECK(!red(at()) && !blue(at()));
#endif
}

TEST("grouping: same author within 5 minutes; roots and system lines stand alone") {
    Env                         e(false);
    const int64_t               t0 = sameDayStart(3600);
    std::vector<model::Message> ms;
    ms.push_back(msg(0, t0, "one"));
    ms.push_back(msg(0, t0 + 60, "two (grouped)"));
    ms.push_back(msg(0, t0 + 400, "three (gap > 5 min from two)"));
    ms.push_back(msg(1, t0 + 420, "other author"));
    model::Message root = msg(1, t0 + 430, "a thread root");
    root.replyCount     = 2;
    ms.push_back(std::move(root));
    ms.push_back(msg(1, t0 + 440, "after a root"));
    ms.push_back(msg(1, t0 + 450, "grouped again"));
    model::Message join   = msg(1, t0 + 460, "<@U2> has joined the channel");
    join.extras().subtype = "channel_join";
    ms.push_back(std::move(join));
    const ConvRef c = addConv(e.store, std::move(ms));
    e.list->showConversation(c);
    pump();
    const auto &it = e.list->items();
    REQUIRE(it.size() == 9);
    CHECK(it[0].kind == Kind::Day);
    CHECK(!it[1].grouped && it[2].grouped && !it[3].grouped && !it[4].grouped);
    CHECK(!it[5].grouped && !it[6].grouped && it[7].grouped);
    CHECK(it[8].kind == Kind::System);
    // A new message by the same author a minute later joins the group, live.
    e.store.addMessage(c, msg(1, t0 + 520, "live"));
    pump();
    CHECK(e.list->items().size() == 10);
    CHECK(e.list->items()[9].kind == Kind::Message && !e.list->items()[9].grouped);
    e.store.addMessage(c, msg(1, t0 + 530, "live 2"));
    pump();
    CHECK(e.list->items()[10].grouped);
    // An edit keeps the items; replies make "live" a root, which stands
    // alone and ends the group under it.
    e.store.updateMessage(c, (t0 + 520) * 1000000, [](model::Message &m) { m.text = "edited"; });
    pump();
    CHECK(e.list->items().size() == 11 && e.list->items()[10].grouped);
    e.store.updateMessage(c, (t0 + 520) * 1000000, [](model::Message &m) { m.replyCount = 1; });
    pump();
    CHECK(!e.list->items()[9].grouped && !e.list->items()[10].grouped);
    // Inline, a thread's replies group by the same rules.
    model::Message bot1   = msg(1, t0 + 600, "build ok");
    bot1.extras().botName = "CI";
    model::Message bot2   = msg(1, t0 + 610, "deploy ok");
    bot2.extras().botName = "CD";
    CHECK_FALSE(groupable(bot1, bot2));
}

TEST("grouping: the rules — system lines, bots, authors, GIF paths") {
    model::Store st;
    model::User  mira;
    mira.id                = "U2";
    mira.displayName       = "Mira";
    mira.avatar            = "/a/mira.png";
    const model::UserRef u = st.addUser(mira);
    model::User          bot;
    bot.id                       = "B1";
    bot.displayName              = "deploybot";
    bot.bot                      = true;
    const model::UserRef b       = st.addUser(bot);
    auto                 withBot = [](model::Message m, const char *name, const char *avatar) {
        m.extras().botName   = name;
        m.extras().botAvatar = avatar;
        return m;
    };
    // A person posting through an app stays that person; a bot (or a
    // message with no user) is its own name and picture.
    const model::Message viaApp = withBot(msg(u, 100, "hi"), "Zapier", "/z.png");
    CHECK_STR(std::string(authorName(st, viaApp)), "Mira");
    CHECK_STR(authorAvatar(st, viaApp), "/a/mira.png");
    const model::Message byBot = withBot(msg(b, 100, "hi"), "Deploys", "/d.png");
    CHECK_STR(std::string(authorName(st, byBot)), "Deploys");
    CHECK_STR(authorAvatar(st, byBot), "/d.png");
    CHECK(isBot(st, byBot) && !isBot(st, viaApp));
    const model::Message noUser = withBot(msg(model::kNoUser, 100, "hi"), "Webhook", "/w.png");
    CHECK_STR(std::string(authorName(st, noUser)), "Webhook");
    CHECK_STR(authorAvatar(st, noUser), "/w.png");
    CHECK_STR(std::string(authorName(st, msg(u, 100, "plain"))), "Mira");

    model::Message join   = msg(u, 100, "joined");
    join.extras().subtype = "channel_join";
    CHECK(isSystem(join));
    model::Message pin   = msg(u, 100, "pinned");
    pin.extras().subtype = "pinned_item";
    CHECK(isSystem(pin) && !isSystem(byBot) && !isSystem(msg(u, 1, "x")));
    // Grouping: one author (and bot name), within five minutes.
    CHECK(groupable(msg(u, 100, "a"), msg(u, 399, "b")));
    CHECK_FALSE(groupable(msg(u, 100, "a"), msg(u, 400, "b")));
    CHECK_FALSE(groupable(msg(u, 100, "a"), join));
    CHECK_FALSE(
        groupable(withBot(msg(b, 100, "a"), "One", ""), withBot(msg(b, 101, "b"), "Two", ""))
    );
    model::Message root = msg(u, 100, "root");
    root.replyCount     = 1;
    CHECK_FALSE(groupable(root, msg(u, 101, "b")));

    CHECK(isGifPath("/x/party.gif"));
    CHECK(isGifPath("/x/PARTY.GIF"));
    CHECK(isGifPath("https://media.giphy.com/a/giphy.Gif?cid=1&rid=giphy.webp"));
    CHECK_FALSE(isGifPath("https://e/a.png?x=.gif"));
    CHECK_FALSE(isGifPath("/x/gif"));
    // GIPHY's own messaging-bundle rendition for a picked GIF: .webp, not
    // .gif -- still a GIF as far as the thumbnail is concerned.
    CHECK(isGifPath("https://media4.giphy.com/media/x/200w.webp?cid=1&rid=200w.webp&ct=g"));
    CHECK(isGifPath("/x/party.WEBP"));

    // Issue #170: a GIPHY rendition no decoder here reads is fetched as the
    // .gif at the same path; anything else (and a .gif) as is.
    const char *webp = "https://media4.giphy.com/media/v1.Y2lk/abc/giphy.webp?cid=1&rid=giphy.webp";
#ifdef MSGA_GFX_WEBP
    CHECK_STR(decodableImageUrl(webp), webp);
#else
    CHECK_STR(decodableImageUrl(webp), "https://media4.giphy.com/media/v1.Y2lk/abc/giphy.gif");
#endif
    CHECK_STR(
        decodableImageUrl("https://media.giphy.com/media/abc/200w.MP4#t"),
        "https://media.giphy.com/media/abc/200w.gif"
    );
    const char *gif = "https://media2.giphy.com/media/abc/200w.gif?cid=1&rid=200w.gif&ct=g";
    CHECK_STR(decodableImageUrl(gif), gif);
    CHECK_STR(decodableImageUrl("https://e.com/a/pic.webp"), "https://e.com/a/pic.webp");
    CHECK_STR(
        decodableImageUrl("https://notgiphy.com/media/a.webp"), "https://notgiphy.com/media/a.webp"
    );
    CHECK_STR(decodableImageUrl("/home/x/giphy.webp"), "/home/x/giphy.webp");
}

TEST("users: a presence flip re-binds no row; a name re-binds only the rows showing it") {
    Env                         e(false);
    const int64_t               t0 = sameDayStart(3600);
    std::vector<model::Message> ms;
    ms.push_back(msg(0, t0, "one :party: for <!subteam^S1>"));
    ms.push_back(msg(0, t0 + 400, "hi <@U3> in <#C9>"));
    ms.push_back(msg(1, t0 + 800, "two :partying: <!subteam^S2>"));
    ms.back().reactions.push_back({"cake::skin-tone-2", 1, {}});
    const ConvRef c = addConv(e.store, std::move(ms));
    e.store.setUsergroups({{"S1", "design", "Design", {}}, {"S2", "ops", "Ops", {}}});
    model::User lena;
    lena.id                 = "U3";
    lena.displayName        = "Lena";
    const model::UserRef u3 = e.store.addUser(lena);
    e.list->showConversation(c);
    e.store.usersChanged(); // the first Users after showing: everything once
    pump(8);
    REQUIRE(e.list->items().size() == 4);
    const int       binds = e.list->rowBinds();
    const ui::View *two   = e.row(e.list->items()[3].ts);
    REQUIRE(two != nullptr);

    // Presence and DND aren't drawn in message rows: nothing re-binds,
    // however many flips the burst holds.
    for (int i = 0; i < 5; ++i) {
        e.store.user(1).active = !e.store.user(1).active;
        e.store.user(1).dnd    = !e.store.user(1).dnd;
        e.store.usersChanged();
    }
    pump(8);
    CHECK(e.list->rowBinds() == binds);
    CHECK(e.row(e.list->items()[3].ts) == two); // the same row object

    // Mira's name: only her row.
    e.store.user(1).displayName = "Mira O.";
    e.store.usersChanged();
    pump(8);
    CHECK(e.list->rowBinds() == binds + 1);
    // Lena, mentioned in a message: only that one.
    e.store.user(u3).displayName = "Lena W.";
    e.store.usersChanged();
    pump(8);
    CHECK(e.list->rowBinds() == binds + 2);
    // A text change: only the rows that draw what changed. A custom emoji
    // (":party:", not ":partying:"); an alias of it.
    e.store.setCustomEmoji("party", "https://e/p.png");
    e.store.usersChanged();
    pump(8);
    CHECK(e.list->rowBinds() == binds + 3);
    e.store.setCustomEmoji("partying", "alias:party");
    e.store.usersChanged();
    pump(8);
    CHECK(e.list->rowBinds() == binds + 4);
    e.store.setCustomEmoji("party", "https://e/p2.png"); // the alias's row too
    e.store.usersChanged();
    pump(8);
    CHECK(e.list->rowBinds() == binds + 6);
    // A reaction's emoji (any skin tone).
    e.store.setCustomEmoji("cake", "https://e/c.png");
    e.store.usersChanged();
    pump(8);
    CHECK(e.list->rowBinds() == binds + 7);
    // A user group's handle.
    e.store.setUsergroups({{"S1", "design", "Design", {}}, {"S2", "sre", "Ops", {}}});
    pump(8);
    CHECK(e.list->rowBinds() == binds + 8);
    // The name of a channel the roster doesn't list.
    e.store.setChannelName("C9", "launch");
    pump(8);
    CHECK(e.list->rowBinds() == binds + 9);
    // Emoji gone (their rows show ":code:" again): only those rows.
    e.store.replaceCustomEmoji({{"cake", "https://e/c.png"}});
    e.store.usersChanged();
    pump(8);
    CHECK(e.list->rowBinds() == binds + 11);
    // More than can be listed (a first load): everything.
    std::unordered_map<std::string, std::string> many;
    for (int i = 0; i < 200; ++i)
        many["e" + std::to_string(i)] = "https://e/x.png";
    e.store.replaceCustomEmoji(std::move(many));
    e.store.usersChanged();
    pump(8);
    CHECK(e.list->rowBinds() == binds + 11 + 3);
}

TEST("actions: Copy message is the text as read, with full URLs, and asks the backend nothing") {
    Env                         e(false);
    const int64_t               t0 = sameDayStart(3600);
    std::vector<model::Message> ms;
    ms.push_back(
        msg(0,
            t0,
            "*hi* <@U2> in <#C7> :thumbsup::skin-tone-3: "
            "<https://example.com/a/b/c/d|example.com/a/…/d>")
    );
    const ConvRef c = addConv(e.store, std::move(ms));
    e.list->showConversation(c);
    pump(8);
    e.backend.resolved.clear();
    const Ts ts = e.list->items().back().ts;
    e.list->runMenuAction(ts, MessageList::kCopyText);
    std::string got;
    bool        done = false;
    app().platform().requestClipboard(
        "text/plain;charset=utf-8", [&](std::optional<std::string> s) {
            got  = s.value_or("");
            done = true;
        }
    );
    REQUIRE(until([&] { return done; }));
    CHECK_STR(got, "hi @Mira in #C7 \xF0\x9F\x91\x8D\xF0\x9F\x8F\xBC https://example.com/a/b/c/d");
    CHECK(e.backend.resolved.empty());
    // Elsewhere the label stays as Slack wrote it.
    CHECK_STR(
        plainText(e.store, "<https://example.com/a/b/c/d|example.com/a/…/d>"), "example.com/a/…/d"
    );
}

TEST("rows: a \"Sent using\" line is an icon by the name, or beside a grouped message") {
    Env         e(false);
    model::User claude;
    claude.id = "U9", claude.displayName = "Claude", claude.bot = true;
    const int64_t               t0 = sameDayStart(3600);
    std::vector<model::Message> ms;
    ms.push_back(msg(0, t0, "First\n*Sent using* <@U9>"));
    ms.push_back(msg(0, t0 + 1, "Second\n*Sent using* <@U9>"));
    ms.push_back(msg(0, t0 + 2, "Typed by me"));
    const ConvRef c = addConv(e.store, std::move(ms));
    e.list->showConversation(c);
    pump(8);
    CHECK(findByTooltip(e.row(t0 * 1000000), "Sent using") == nullptr);
    e.store.addUser(claude); // known only now: the rows follow
    e.store.usersTouched();
    REQUIRE(until([&] { return findByTooltip(e.row(t0 * 1000000), "Sent using") != nullptr; }));
    const auto shown = [](ui::View *v, auto &&self) -> std::string {
        std::string out = v->tooltip().empty() ? v->accessibleName() + "|" : "";
        for (size_t i = 0; i < v->childCount(); ++i)
            out += self(v->child(i), self);
        return out;
    };
    for (int i = 0; i < 2; ++i) {
        ui::View *row = e.row((t0 + i) * 1000000);
        REQUIRE(row);
        CHECK(shown(row, shown).find("Sent using") == std::string::npos);
        ui::View *icon = findByTooltip(row, "Sent using Claude");
        REQUIRE(icon);
        CHECK(icon->width() > 0 && icon->windowRect().x + icon->width() <= 800);
    }
    CHECK(findByTooltip(e.row((t0 + 2) * 1000000), "Sent using") == nullptr);
    // The message itself is untouched: a copy has the line.
    CHECK_STR(e.store.findMessage(c, t0 * 1000000)->text, "First\n*Sent using* <@U9>");
    e.list->runMenuAction(t0 * 1000000, MessageList::kCopyText);
    std::string got;
    bool        done = false;
    app().platform().requestClipboard(
        "text/plain;charset=utf-8", [&](std::optional<std::string> s) {
            got  = s.value_or("");
            done = true;
        }
    );
    REQUIRE(until([&] { return done; }));
    CHECK_STR(got, "First\nSent using @Claude");
    // A selection is what is highlighted, without it.
    e.list->select({t0 * 1000000, 0}, {t0 * 1000000, 5});
    CHECK_STR(e.list->selectedText(), "First");
}

TEST("rows: a mention shows the display name in either Names mode") {
    model::Store s;
    model::User  meg, tom;
    meg.id = "UMEG", meg.name = "meg", meg.realName = "Meg Ryan", meg.profileName = "Meg";
    tom.id = "UTOM", tom.name = "tom", tom.realName = "Tom Hanks"; // no display name
    s.addUser(meg);
    s.addUser(tom);
    for (bool real : {true, false}) {
        s.setRealNames(real);
        CHECK_STR(plainText(s, "<@UMEG> and <@UTOM>"), "@Meg and @Tom Hanks");
    }
    CHECK_STR(s.user(s.findUser("UMEG")).label(), "Meg"); // the author line follows the mode
}

TEST("rows: scrolling back over seen messages rebuilds nothing; edits and reactions do") {
    Env                         e(false);
    const int64_t               t0 = sameDayStart(7200);
    std::vector<model::Message> ms;
    for (int i = 0; i < 60; ++i)
        ms.push_back(
            msg(model::UserRef(i % 2),
                t0 + i * 61,
                i % 3 ? "*bold* and _italic_ with <https://x.test|a link>" : "plain words")
        );
    const ConvRef c = addConv(e.store, std::move(ms));
    e.list->showConversation(c);
    pump(8);
    ui::VirtualList &l = e.list->list();
    REQUIRE(l.pinned());
    // Up a screen and a half (those rows built once), then back down —
    // twice: rows built in the overscan paint (avatar letters) on the next.
    Ts seen = 0;
    for (int i = 0; i < 2; ++i) {
        l.scrollTo(l.scrollOffset() - 900);
        pump(8);
        seen = e.list->items()[size_t(l.firstVisible() + 2)].ts;
        REQUIRE(e.row(seen) != nullptr);
        l.scrollToBottom();
        pump(8);
        REQUIRE(e.row(seen) == nullptr);
    }

    // Back up and down again: no bind (so no mrkdwn parse), no shaping.
    const int    binds  = e.list->rowBinds();
    const size_t shaped = text::layoutBuilds();
    l.scrollTo(l.scrollOffset() - 900);
    pump(8);
    CHECK(e.row(seen) != nullptr);
    l.scrollToBottom();
    pump(8);
    CHECK(e.list->rowBinds() == binds);
    CHECK(text::layoutBuilds() == shaped);

    // Edited and reacted to while off screen: those two rows, rebuilt.
    e.store.updateMessage(c, seen, [](model::Message &m) {
        m.text   = "edited words";
        m.edited = true;
    });
    const Ts other = seen + 61 * 1000000;
    e.store.setReaction(c, other, "tada", 1, true);
    pump(8);
    CHECK(e.list->rowBinds() == binds);
    l.scrollTo(l.scrollOffset() - 900);
    pump(8);
    CHECK(e.list->rowBinds() == binds + 2);
    auto *edited = static_cast<MessageRow *>(e.row(seen));
    REQUIRE(edited != nullptr && !edited->selectionLabels().empty());
    CHECK(
        static_cast<RichLabel *>(edited->selectionLabels()[0])->text().find("edited words") !=
        std::string::npos
    );
    // A name change re-binds the rows showing it, kept ones too.
    l.scrollToBottom();
    pump(8);
    e.store.user(1).displayName = "Mira O.";
    e.store.usersChanged();
    pump(8);
    const int named = e.list->rowBinds();
    CHECK(named > binds + 2);
    l.scrollTo(l.scrollOffset() - 900);
    pump(8);
    CHECK(e.list->rowBinds() > named);
}

TEST("rows: a reaction keeps the row's body as built; an edit or a name rebuilds it") {
    Env                         e(false);
    const int64_t               t0 = sameDayStart(3600);
    std::vector<model::Message> ms;
    ms.push_back(msg(1, t0, "*bold* words with <https://x.test|a link>"));
    const ConvRef c = addConv(e.store, std::move(ms));
    e.list->showConversation(c);
    pump(8);
    const Ts ts  = e.list->items().back().ts;
    auto    *row = static_cast<MessageRow *>(e.row(ts));
    REQUIRE(row != nullptr && !row->selectionLabels().empty());
    // A mark only the body as built carries.
    const auto marked = [&] {
        auto *r = static_cast<MessageRow *>(e.row(ts));
        return r && !r->selectionLabels().empty() &&
               static_cast<RichLabel *>(r->selectionLabels()[0])->style().maxW == 123456.f;
    };
    static_cast<RichLabel *>(row->selectionLabels()[0])->style().maxW = 123456.f;
    const int binds                                                   = e.list->rowBinds();

    // Reactions, replies, a pin: bound again, the body kept.
    e.store.setReaction(c, ts, "tada", 1, true);
    pump(8);
    CHECK(e.list->rowBinds() == binds + 1);
    CHECK(marked());
    e.store.updateMessage(c, ts, [](model::Message &m) { m.pinned = true; });
    pump(8);
    CHECK(marked());
    e.store.setReaction(c, ts, "tada", 1, false);
    pump(8);
    CHECK(e.list->rowBinds() == binds + 3);
    CHECK(marked());

    // The author's name: everything again.
    e.store.user(1).displayName = "Mira O.";
    e.store.usersChanged();
    pump(8);
    CHECK_FALSE(marked());
    static_cast<RichLabel *>(static_cast<MessageRow *>(e.row(ts))->selectionLabels()[0])
        ->style()
        .maxW = 123456.f;
    // An edit: the body too.
    e.store.updateMessage(c, ts, [](model::Message &m) {
        m.text   = "edited words";
        m.edited = true;
    });
    pump(8);
    CHECK_FALSE(marked());
    row = static_cast<MessageRow *>(e.row(ts));
    REQUIRE(row != nullptr && !row->selectionLabels().empty());
    CHECK(
        static_cast<RichLabel *>(row->selectionLabels()[0])->text().find("edited words") !=
        std::string::npos
    );
}

TEST("dates: separators say Today, Yesterday, then the date") {
    Env                   e(false);
    const int64_t         now = base::nowSecs();
    const base::CivilTime lt  = base::localTime(now);
    auto                  at  = [&](int daysAgo, int hour) {
        return base::fromLocal(lt.year, lt.month, lt.day - daysAgo, hour, 0);
    };
    std::vector<model::Message> ms;
    ms.push_back(msg(0, at(9, 10), "old"));
    ms.push_back(msg(0, at(1, 10), "yesterday"));
    ms.push_back(msg(1, at(1, 11), "yesterday later"));
    // A minute ago, or the first minute of today, whichever is earlier;
    // midnight itself in the first minute after it.
    ms.push_back(msg(0, std::max(at(0, 0), std::min(now - 60, at(0, 0) + 60)), "today"));
    const ConvRef c = addConv(e.store, std::move(ms));
    e.list->showConversation(c);
    pump();
    std::vector<std::string> days;
    for (size_t i = 0; i < e.list->items().size(); ++i)
        if (e.list->items()[i].kind == Kind::Day)
            days.push_back(e.list->itemLabel(i));
    REQUIRE(days.size() == 3);
    CHECK_STR(days[1], "Yesterday");
    CHECK_STR(days[2], "Today");
    CHECK(days[0] != "Today" && days[0] != "Yesterday" && !days[0].empty());
}

TEST("anchoring: live appends keep the bottom pinned; scrolled up, the viewport stays") {
    Env           e(true);
    const ConvRef dm = e.conv("D0MIRA");
    REQUIRE(dm != model::kNoConv);
    e.list->showConversation(dm);
    pump(10);
    CHECK(e.list->list().pinned());
    // Send: the pending copy appears at once, then the canned reply after
    // "Mira is typing…".
    e.backend.send(dm, "Are we still on for the crit?", 0, nullptr);
    pump(4);
    const auto &msgs = e.store.conversation(dm).messages;
    REQUIRE(!msgs.empty());
    const Ts mine = msgs.back().ts;
    CHECK(e.store.user(msgs.back().user).id == "U0ALEX");
    REQUIRE(until([&] { return !e.list->typingText().empty(); }, 5000));
    CHECK(e.list->typingText().find("is typing") != std::string::npos);
    REQUIRE(until([&] { return e.store.conversation(dm).messages.back().ts != mine; }, 6000));
    pump(6);
    CHECK(e.list->typingText().empty());
    CHECK(e.list->list().pinned());
    ui::View *last = e.row(e.store.conversation(dm).messages.back().ts);
    REQUIRE(last != nullptr);
    CHECK(std::abs(last->frame().y + last->frame().h - e.list->list().height()) < 1);
    // Scrolled up in a channel longer than the viewport: an append must not
    // move what is on screen.
    const ConvRef design = e.conv("C0DESIGN");
    e.list->showConversation(design);
    pump(10);
    REQUIRE(e.list->list().canScroll());
    e.list->list().scrollBy(-120);
    pump(6);
    REQUIRE(!e.list->list().pinned());
    const int first = e.list->list().firstVisible();
    REQUIRE(first >= 0);
    ui::View   *v  = e.list->list().viewFor(first);
    const float y0 = v->frame().y;
    e.backend.postAs(design, e.store.findUser("U0MIRA"), "One more thing");
    pump(6);
    CHECK(e.list->list().viewFor(first) == v);
    CHECK(std::abs(v->frame().y - y0) < 0.5f);
}

TEST(
    "anchoring: jumpTo — a search hit scrolls into view and flashes, also once its first page lands"
) {
    Env           e(true);
    const ConvRef design = e.conv("C0DESIGN");
    const Ts      oldest = e.store.conversation(design).messages.front().ts;
    e.list->showConversation(design);
    pump(10);
    REQUIRE(e.list->list().canScroll());
    e.list->jumpTo(oldest);
    pump(4);
    CHECK(e.list->flashing(oldest));
    REQUIRE(until([&] { return e.row(oldest) != nullptr; }));
    // Not loaded yet (a jump that also switched conversations): the
    // jump waits for the first page.
    model::Conversation c;
    c.id                = "C0LATER";
    c.name              = "later";
    c.hasMoreBefore     = true;
    const ConvRef later = e.store.addConversation(std::move(c));
    e.list->showConversation(later);
    const model::UserRef mira = e.store.findUser("U0MIRA");
    e.list->jumpTo(5000 * 1000000LL);
    CHECK_FALSE(e.list->flashing(5000 * 1000000LL));
    std::vector<model::Message> page;
    page.push_back(msg(mira, 4000, "before"));
    page.push_back(msg(mira, 5000, "the hit"));
    e.store.addPage(later, std::move(page));
    pump(4);
    CHECK(e.list->flashing(5000 * 1000000LL));
    // A target the loaded list lacks is dropped, not kept for later.
    e.list->jumpTo(6000 * 1000000LL);
    e.store.addMessage(later, msg(mira, 6000, "arrives later"));
    pump(4);
    CHECK_FALSE(e.list->flashing(6000 * 1000000LL));
}

namespace {
// A jump's target on screen, flashed.
bool showsJump(MessageList &list, Ts ts) {
    for (int i = std::max(0, list.list().firstVisible()); i <= list.list().lastVisible(); ++i)
        if (list.items()[size_t(i)].ts == ts)
            return list.flashing(ts);
    return false;
}
} // namespace

TEST("anchoring: a jump before the first layout takes priority over the saved position") {
    Env                         e(false);
    const int64_t               start = sameDayStart(3600);
    std::vector<model::Message> messages;
    for (int i = 0; i < 80; ++i)
        messages.push_back(msg(0, start + i, "A message from the conversation"));
    const ConvRef conv   = addConv(e.store, std::move(messages));
    const Ts      target = (start + 5) * 1000000;
    e.list->setVisible(false);
    auto *list = e.win->root().add<MessageList>(e.ctx);
    list->showConversation(conv);
    list->jumpTo(target);
    REQUIRE(until([&] { return showsJump(*list, target); }));
}

TEST("actions: a reaction pill toggles mine; the newest message on screen marks read") {
    Env           e(true);
    const ConvRef design = e.conv("C0DESIGN");
    e.store.updateConversation(design, [](model::Conversation &c) { c.lastRead = 0; });
    e.list->showConversation(design);
    pump(10);
    const auto &msgs = e.store.conversation(design).messages;
    REQUIRE(until([&] { return e.store.conversation(design).lastRead == msgs.back().ts; }));
    CHECK(!e.store.conversation(design).hasMoreBefore); // it asked for older history
    // The "+1" on Priya's empty-states message: Mira reacted, I have not.
    Ts target = 0;
    for (const model::Message &m : msgs)
        for (const model::Reaction &r : m.reactions)
            if (r.name == "+1" && !e.store.reactedByMe(r))
                target = m.ts;
    REQUIRE(target != 0);
    e.list->scrollToMessage(target, false, false);
    pump(8);
    ui::View *row = e.row(target);
    REQUIRE(row != nullptr);
    ui::View *pill = findByTooltip(row, "reacted with :+1:");
    REQUIRE(pill != nullptr);
    const ui::RectF r = pill->windowRect();
    auto           *h = app().platform().testHooks();
    h->injectPointerMove(e.win->native(), {r.x + r.w / 2, r.y + r.h / 2});
    h->injectButton(e.win->native(), plat::Button::Left, true);
    h->injectButton(e.win->native(), plat::Button::Left, false);
    pump(6);
    const model::Message *m = e.store.findMessage(design, target);
    REQUIRE(m != nullptr);
    bool mineNow = false;
    for (const model::Reaction &x : m->reactions)
        if (x.name == "+1")
            mineNow = e.store.reactedByMe(x);
    CHECK(mineNow);
    // The hover toolbar's "…" opens the message menu.
    e.list->openMenu(target, {200, 200});
    pump(4);
    CHECK(e.win->topPopup() != nullptr);
}

TEST("actions: the hover toolbar on the list's top message comes down to stay whole") {
    Env           e(true);
    const ConvRef design = e.conv("C0DESIGN");
    e.list->showConversation(design);
    pump(10);
    // The topmost row on screen: no room above it for the card.
    const ui::RectF list = e.list->windowRect();
    ui::View       *top  = nullptr;
    for (const model::Message &m : e.store.conversation(design).messages)
        if (ui::View *r = e.row(m.ts); r && r->visible() && r->windowRect().y + 30 > list.y) {
            top = r;
            break;
        }
    REQUIRE(top != nullptr);
    const ui::RectF rr = top->windowRect();
    REQUIRE(rr.y - list.y < 36); // the card would stick out above the list
    app().platform().testHooks()->injectPointerMove(
        e.win->native(), {rr.x + 300, std::max(rr.y, list.y) + 20}
    );
    pump(4);
    REQUIRE(e.list->toolbarRow() != nullptr);
    ui::View *card = e.list->quickReactionBar()->parent();
    REQUIRE(card->visible());
    CHECK(std::fabs(card->windowRect().y - list.y) <= 1);
}

TEST("actions: the toolbar's one-click reactions add mine, and a second click takes it back") {
    Env           e(true);
    const ConvRef design = e.conv("C0DESIGN");
    e.ctx.quickReactions = [] { return std::vector<std::string>{"tada", "eyes", "+1"}; };
    e.list->showConversation(design);
    pump(10);
    ui::View *row = e.row(e.store.conversation(design).messages.back().ts);
    REQUIRE(row != nullptr);
    auto           *h  = app().platform().testHooks();
    const ui::RectF rr = row->windowRect();
    h->injectPointerMove(e.win->native(), {rr.x + 300, rr.y + 20});
    pump(4);
    // The message the toolbar is on (the hover, whichever row it found).
    REQUIRE(e.list->toolbarRow() != nullptr);
    const Ts  ts  = e.list->toolbarRow()->ts();
    ui::View *bar = e.list->quickReactionBar();
    REQUIRE(bar->visible());
    REQUIRE(bar->childCount() == 3);
    CHECK_STR(bar->child(0)->tooltip(), "React with :tada:");
    auto mine = [&]() -> bool {
        const model::Message *m = e.store.findMessage(design, ts);
        if (!m)
            return false;
        for (const model::Reaction &r : m->reactions)
            if (r.name == "tada")
                return e.store.reactedByMe(r);
        return false;
    };
    // A real click: the pointer on the button, pressed and released.
    auto press = [&](size_t i) {
        const ui::RectF br = bar->child(i)->windowRect();
        h->injectPointerMove(e.win->native(), {br.x + br.w / 2, br.y + br.h / 2});
        pump(2);
        h->injectButton(e.win->native(), plat::Button::Left, true);
        h->injectButton(e.win->native(), plat::Button::Left, false);
        pump(6);
    };
    REQUIRE(!mine());
    press(0);
    CHECK(mine());
    press(0);
    CHECK_FALSE(mine());
    // Off (or no shell to ask): none.
    e.ctx.quickReactions = [] { return std::vector<std::string>{}; };
    e.list->refreshToolbar();
    CHECK_FALSE(bar->visible());
}

TEST("actions: one-click reactions go in my skin tone and find mine under any tone or name") {
    Env           e(true);
    const ConvRef design = e.conv("C0DESIGN");
    e.ctx.quickReactions = [] {
        return std::vector<std::string>{"thumbsup", "raised_hands", "tada"};
    };
    screens::EmojiPicker::restoreState({}, 3);
    e.list->showConversation(design);
    pump(10);
    ui::View *row = e.row(e.store.conversation(design).messages.back().ts);
    REQUIRE(row != nullptr);
    auto           *h  = app().platform().testHooks();
    const ui::RectF rr = row->windowRect();
    h->injectPointerMove(e.win->native(), {rr.x + 300, rr.y + 20});
    pump(4);
    // The message the toolbar is on (the hover, whichever row it found).
    REQUIRE(e.list->toolbarRow() != nullptr);
    const Ts                           ts   = e.list->toolbarRow()->ts();
    // Which row that is depends on the day (the fixture is relative to now,
    // dividers move): start it with none of mine.
    // A copy: setReaction changes the message's list under the loop.
    const std::vector<model::Reaction> mine = e.store.findMessage(design, ts)->reactions;
    for (const model::Reaction &r : mine)
        if (e.store.reactedByMe(r))
            e.store.setReaction(design, ts, r.name, e.store.me, false);
    ui::View *bar = e.list->quickReactionBar();
    REQUIRE(bar->visible());
    REQUIRE(bar->childCount() == 3);
    CHECK_STR(bar->child(0)->tooltip(), "React with :thumbsup:");
    auto names = [&] {
        std::vector<std::string> out;
        for (const model::Reaction &r : e.store.findMessage(design, ts)->reactions)
            if (e.store.reactedByMe(r))
                out.push_back(r.name);
        return out;
    };
    auto click = [&](size_t i) {
        static_cast<ui::Clickable *>(bar->child(i))->activate();
        pump(4);
    };
    using V = std::vector<std::string>;
    // Skinnable: sent in the picker's tone; not skinnable: as it is.
    click(1);
    CHECK((names() == V{"raised_hands::skin-tone-3"}));
    click(2);
    CHECK((names() == V{"raised_hands::skin-tone-3", "tada"}));
    click(1);
    click(2);
    CHECK(names().empty());
    // Mine in another tone is taken back, not doubled.
    e.store.setReaction(design, ts, "raised_hands::skin-tone-5", e.store.me, true);
    click(1);
    CHECK(names().empty());
    // "thumbsup" is Slack's "+1": someone's "+1" is joined under that name,
    // and the next click takes mine back.
    e.store.setReaction(design, ts, "+1", 1, true);
    click(0);
    CHECK((names() == V{"+1::skin-tone-3"}));
    click(0);
    CHECK(names().empty());
    // A new tone rebuilds the buttons.
    screens::EmojiPicker::restoreState({}, 0);
    e.list->refreshToolbar();
    click(1);
    CHECK((names() == V{"raised_hands"}));
}

// A workspace of any service (the picker asks the backend which).
struct ServiceBackend : fake::FakeBackend {
    using fake::FakeBackend::FakeBackend;
    Service svc = Service::Slack;
    Service service() const override { return svc; }
};

TEST("emoji: in the picker, custom emoji sit under the workspace's service mark") {
    model::Store   store;
    ServiceBackend backend{store, app().platform()};
    ImageCache     images{app().platform()};
    Context        ctx{app(), store, backend, images};
    store.setCustomEmoji("partyparrot", asset("avatars/mira.png"));
    // The last tab is Custom's.
    auto customTab = [&] {
        EmojiPicker p(ctx, [](const std::string &) {});
        CHECK_STR(p.sections().back(), "Custom");
        return p.tabIcon(p.tabCount() - 1);
    };
    CHECK(customTab() == gfx::Icon::SlackMark);
    backend.svc = model::Backend::Service::Mattermost;
    CHECK(customTab() == gfx::Icon::MattermostMark);
    // A service without a mark of its own: a generic one.
    backend.svc = model::Backend::Service::Other;
    CHECK(customTab() == gfx::Icon::Sparkles);
}

TEST("emoji: in the picker, an animated custom emoji plays in the grid and as a glyph") {
    Env               e(false);
    const std::string gif = asset("gifs/party-confetti.gif");
    e.store.setCustomEmoji("confetti", gif);
    auto *picker = EmojiPicker::show(*e.win, {400, 500, 20, 20}, e.ctx, [](const std::string &) {});
    picker->filter("confetti");
    REQUIRE(until([&] {
        pump(1);
        return e.images.pending() == 0;
    }));
    // The grid asked for its frames, not only the still: they are in already.
    const int                px = int(std::lround(24 * e.win->root().windowScale()));
    const ImageCache::Frames f  = e.images.frames({gif, px, px});
    REQUIRE(f != nullptr);
    CHECK(f->size() > 1);
    picker->close();
    pump(2);
    auto *glyph =
        static_cast<CachedImage *>(EmojiPicker::addGlyph(&e.win->root(), e.ctx, "confetti", 18));
    CHECK(glyph->animated());
}

TEST("thread: an agent's thread of a link has a chip back to the Slack thread") {
    Env           e(true);
    const ConvRef design = e.conv("C0DESIGN");
    Ts            root   = 0;
    for (const model::Message &m : e.store.conversation(design).messages)
        if (m.replyCount > 0)
            root = m.ts;
    REQUIRE(root != 0);
    std::vector<Context::AgentLinkAction> actions;
    e.ctx.agentLinkSource = [&](ConvRef, Ts r) {
        return r == root ? std::string("#general in Lumen") : std::string();
    };
    e.ctx.agentLinkAction = [&](ConvRef, Ts r, Context::AgentLinkAction a, const std::string &) {
        CHECK(r == root);
        actions.push_back(a);
    };
    auto *panel = e.win->root().add<ThreadPanel>(e.ctx);
    panel->show(design, root);
    REQUIRE(panel->linkChip()->visible());
    CHECK_STR(panel->linkChipText(), "#general in Lumen");
    panel->linkChip()->activate();
    CHECK(actions == std::vector<Context::AgentLinkAction>{Context::AgentLinkAction::OpenSource});
    // A long name in a narrow panel: the chip gives way ("…", the whole
    // name in its tooltip), "Thread" stays one line at its own width.
    const std::string longName = "Vladimir Osipov in CityCity Consulting";
    e.ctx.agentLinkSource = [&](ConvRef, Ts r) { return r == root ? longName : std::string(); };
    panel->refreshLink();
    CHECK_STR(panel->linkChipText(), longName);
    CHECK(panel->linkChip()->tooltip().find(longName) != std::string::npos);
    panel->style().width(360);
    pump(4);
    ui::View   *title = panel->child(0)->child(1); // after the back arrow
    const float tw    = title->measure(ui::kInf, ui::kInf).w;
    CHECK(title->width() >= tw - 1);
    CHECK(title->height() < 2 * title->measure(ui::kInf, ui::kInf).h);
    CHECK(panel->linkChip()->width() > 0);
    CHECK(panel->linkChip()->width() < panel->linkChip()->measure(ui::kInf, ui::kInf).w);
    // Another thread: none.
    e.ctx.agentLinkSource = [](ConvRef, Ts) { return std::string(); };
    panel->refreshLink();
    CHECK_FALSE(panel->linkChip()->visible());
}

TEST("rich: a list item's bullet sits on its first line, however many lines it wraps to") {
    Env   e(false);
    auto *col = e.win->root().add<ui::View>();
    col->style().width(220);
    screens::buildBody(
        e.ctx,
        col,
        "\xE2\x80\xA2 Despawning a ship despawns nested objects but tells them they don't need "
        "to destroy, since an ancestor is coming down anyway\n\xE2\x80\xA2 short",
        {},
        nullptr
    );
    pump();
    REQUIRE(col->childCount() == 2);
    for (size_t i = 0; i < 2; ++i) {
        const ui::View *row = col->child(i);
        REQUIRE(row->childCount() == 2);
        const ui::View *bullet = row->child(0), *text = row->child(1);
        CHECK_STR(static_cast<const ui::Label *>(bullet)->text(), "\xE2\x80\xA2");
        // Its own line's height at the top, not stretched to the item and
        // centred (the bullet halfway down a long item).
        CHECK(bullet->frame().y == text->frame().y);
        CHECK(bullet->height() <= text->height());
    }
    CHECK(col->child(0)->child(0)->height() < col->child(0)->child(1)->height() / 2);
}

TEST("thread: day dividers, the root and its replies; the summary opens the thread") {
    Env           e(true);
    const ConvRef design = e.conv("C0DESIGN");
    Ts            root   = 0;
    for (const model::Message &m : e.store.conversation(design).messages)
        if (m.replyCount > 0)
            root = m.ts;
    REQUIRE(root != 0);
    auto *panel = e.win->root().add<ThreadPanel>(e.ctx);
    panel->show(design, root);
    REQUIRE(until([&] { return panel->list().items().size() >= 3; }));
    // The thread view: a day divider above the root, no reply-count row.
    const auto messages = [&] {
        size_t n = 0;
        for (const auto &x : panel->list().items()) {
            CHECK(x.kind != Kind::Divider);
            n += x.kind == Kind::Message;
        }
        return n;
    };
    const auto &it = panel->list().items();
    CHECK(it[0].kind == Kind::Day && it[1].ts == root);
    const size_t replies = e.store.findMessage(design, root)->replyCount;
    CHECK(messages() == 1 + replies);
    auto      slot = std::make_unique<ui::TextEdit>();
    ui::View *c    = panel->setComposer(std::move(slot));
    CHECK(c && panel->composer() == c);
    // A live reply lands in the panel.
    e.backend.postAs(design, e.store.findUser("U0MIRA"), "late reply", root);
    pump(6);
    CHECK(messages() == 2 + replies);
    // In the channel, the root's summary asks the shell to open the thread.
    panel->setVisible(false); // it was stacked over the list
    e.list->showConversation(design);
    e.list->scrollToMessage(root, false, false);
    pump(8);
    ui::View *row = e.row(root);
    REQUIRE(row != nullptr);
    prim::Fn<ui::View *(ui::View *)> findReplies = [&](ui::View *v) -> ui::View * {
        if (v->accessibleName().find("replies") != std::string::npos && v->parent() &&
            v->parent()->role() == ui::Role::Button)
            return v->parent();
        for (size_t i = 0; i < v->childCount(); ++i)
            if (ui::View *f = findReplies(v->child(i)))
                return f;
        return nullptr;
    };
    ui::View *bar = findReplies(row);
    REQUIRE(bar != nullptr);
    const ui::RectF r = bar->windowRect();
    auto           *h = app().platform().testHooks();
    h->injectPointerMove(e.win->native(), {r.x + r.w - 6, r.y + r.h / 2});
    h->injectButton(e.win->native(), plat::Button::Left, true);
    h->injectButton(e.win->native(), plat::Button::Left, false);
    pump(4);
    REQUIRE(e.threads.size() == 1);
    CHECK(e.threads[0].second == root);
}

namespace {

std::string exportPath(const char *name) {
    const char *t = std::getenv("TMPDIR");
    return file::join(
        t && *t ? t : "/tmp",
        std::string("msga-test-") + name + "-" + std::to_string(base::nowMicros()) + "-" +
            std::to_string(std::random_device()()) // distinct across parallel runs too + ".txt"
    );
}

Ts threadRoot(Env &e, ConvRef c) {
    for (const model::Message &m : e.store.conversation(c).messages)
        if (m.replyCount > 0)
            return m.ts;
    return 0;
}

} // namespace

TEST("thread: Home jumps to the root in a thread, to the oldest loaded message in a channel") {
    Env                         e(false);
    const int64_t               start = sameDayStart(7200);
    const Ts                    root  = start * 1000000;
    std::vector<model::Message> channel;
    channel.push_back(msg(0, start, "Thread root"));
    for (int i = 1; i <= 60; ++i)
        channel.push_back(msg(0, start + i, "Channel history"));
    const ConvRef               conv = addConv(e.store, std::move(channel));
    std::vector<model::Message> replies;
    for (int i = 1; i <= 60; ++i) {
        auto reply     = msg(1, start + 60 + i, "Thread reply");
        reply.threadTs = root;
        replies.push_back(std::move(reply));
    }
    e.store.addPage(conv, std::move(replies));

    auto      &list      = e.list->list();
    const auto pressHome = [&] {
        list.focus();
        auto &hooks = *app().platform().testHooks();
        hooks.injectKey(e.win->native(), plat::Key::Home, true);
        hooks.injectKey(e.win->native(), plat::Key::Home, false);
        pump();
    };
    e.list->showThread(conv, root);
    pump();
    list.scrollToBottom();
    pump();
    REQUIRE(list.scrollOffset() > 0);
    pressHome();
    CHECK(list.scrollOffset() == 0);
    CHECK(e.row(root) != nullptr);

    e.list->showConversation(conv);
    pump();
    list.scrollToBottom();
    pump();
    REQUIRE(list.scrollOffset() > 0);
    pressHome();
    CHECK(list.scrollOffset() == 0);
    CHECK(e.row(root) != nullptr);
}

TEST("thread: download fetches the thread and writes it in the background, past the panel") {
    Env           e(true);
    const ConvRef design = e.conv("C0DESIGN");
    const Ts      root   = threadRoot(e, design);
    REQUIRE(root != 0);
    auto *panel = e.win->root().add<ThreadPanel>(e.ctx);
    panel->show(design, root);
    pump(4);
    const size_t      jobsBefore = model::jobs().count();
    const std::string path       = exportPath("thread");
    int               calls      = 0;
    bool              ok         = false;
    exportThread(e.ctx, design, root, threadExportTitle(e.store, design), path, [&](bool o) {
        ++calls;
        ok = o;
    });
    // From the click: the job shows, nothing is written inside the call.
    CHECK(calls == 0);
    CHECK(model::jobs().count() == jobsBefore + 1);
    const std::vector<std::string> d = model::jobs().descriptions();
    CHECK(!d.empty() && d.back() == "Downloading thread…");
    // The panel goes to another thread and closes; the export carries on.
    panel->show(design, 0);
    e.win->root().clearChildren();
    REQUIRE(until([&] { return calls > 0; }));
    CHECK(calls == 1);
    CHECK(ok);
    CHECK(model::jobs().count() == jobsBefore);
    std::string out;
    REQUIRE(file::readAll(path, &out));
    const auto *replies = e.store.replies(design, root);
    REQUIRE(replies && !replies->empty());
    CHECK(out.rfind("Thread in #design\n", 0) == 0);
    CHECK(
        out.find(str::concat({"Messages: ", str::number(int64_t(1 + replies->size())), "\n\n"})) !=
        std::string::npos
    );
    const model::Message *r = e.store.findMessage(design, root);
    REQUIRE(r);
    // The root first, right under the header.
    const std::string who = r->extra && !r->extra->botName.empty()
                                ? r->extra->botName
                                : std::string(e.store.user(r->user).label());
    CHECK(out.find(who + " \xE2\x80\x94 ") == out.find("\n\n") + 2);
    file::remove(path);
}

TEST("thread: a failed download writes nothing and ends its job") {
    Env               e(true);
    const ConvRef     design     = e.conv("C0DESIGN");
    const size_t      jobsBefore = model::jobs().count();
    const std::string path       = exportPath("thread-fail");
    int               calls      = 0;
    bool              ok         = true;
    // No such thread: the fetch fails, so there is no (truncated) file.
    exportThread(e.ctx, design, 12345, "#design", path, [&](bool o) {
        ++calls;
        ok = o;
    });
    CHECK(model::jobs().count() == jobsBefore + 1);
    REQUIRE(until([&] { return calls > 0; }));
    CHECK(!ok);
    CHECK(!file::exists(path));
    CHECK(model::jobs().count() == jobsBefore);
    pump(10);
    CHECK(calls == 1);
}

TEST("thread: a download ends when the workspace goes before the replies arrive") {
    Env           e(true);
    const ConvRef design = e.conv("C0DESIGN");
    const Ts      root   = threadRoot(e, design);
    REQUIRE(root != 0);
    const size_t      jobsBefore = model::jobs().count();
    const std::string path       = exportPath("thread-switch");
    int               calls      = 0;
    bool              ok         = true;
    exportThread(e.ctx, design, root, "#design", path, [&](bool o) {
        ++calls;
        ok = o;
    });
    e.store.clear(); // signed out / another workspace
    CHECK(model::jobs().count() == jobsBefore);
    REQUIRE(until([&] { return calls > 0; }));
    CHECK(!ok);
    pump(20); // the backend's late answer changes nothing
    CHECK(calls == 1);
    CHECK(!file::exists(path));
}

namespace {

bool near(float a, float b, float eps = 0.5f) {
    return a > b - eps && a < b + eps;
}

std::string menuLabels(const std::vector<ui::MenuItem> &items) {
    std::string out;
    for (const ui::MenuItem &it : items) {
        if (!out.empty())
            out += '|';
        out += it.separator ? std::string("-") : it.label;
        if (!it.enabled && it.label == "Preview")
            out += "(off)";
    }
    return out;
}

std::string clipboard(const char *mime = "text/plain;charset=utf-8") {
    std::string out;
    bool        done = false;
    app().platform().requestClipboard(mime, [&](std::optional<std::string> s) {
        out  = s.value_or("");
        done = true;
    });
    until([&] { return done; });
    return out;
}

} // namespace

TEST("actions: the toolbar's Reply in thread opens the thread; not in the thread panel") {
    Env           e(true);
    const ConvRef design = e.conv("C0DESIGN");
    Ts            root   = 0;
    for (const model::Message &m : e.store.conversation(design).messages)
        if (m.replyCount > 0)
            root = m.ts;
    REQUIRE(root != 0);
    auto *h     = app().platform().testHooks();
    auto  hover = [&](Ts ts) {
        ui::View *row = e.row(ts);
        REQUIRE(row != nullptr);
        const ui::RectF rr = row->windowRect();
        h->injectPointerMove(e.win->native(), {rr.x + 300, rr.y + std::min(rr.h / 2, 12.f)});
        pump(4);
        REQUIRE(e.list->toolbarRow() != nullptr);
        CHECK(e.list->toolbarRow()->ts() == ts);
    };
    e.list->showConversation(design);
    e.list->scrollToMessage(root, false, false);
    pump(8);
    hover(root);
    ui::View *reply = e.list->replyButton();
    REQUIRE(reply->visible());
    CHECK_STR(reply->tooltip(), "Reply in thread");
    // The menu still has it first.
    CHECK(menuLabels(e.list->menuItems(root)).rfind("Reply in thread|", 0) == 0);
    const ui::RectF br = reply->windowRect();
    h->injectPointerMove(e.win->native(), {br.x + br.w / 2, br.y + br.h / 2});
    pump(2);
    h->injectButton(e.win->native(), plat::Button::Left, true);
    h->injectButton(e.win->native(), plat::Button::Left, false);
    pump(4);
    REQUIRE(e.threads.size() == 1);
    CHECK(e.threads[0].first == design && e.threads[0].second == root);
    // In the thread itself: no Reply in thread, on the root or a reply.
    e.list->showThread(design, root);
    REQUIRE(until([&] { return e.list->items().size() >= 3; }));
    pump(8);
    hover(root);
    CHECK(!e.list->replyButton()->visible());
    CHECK(menuLabels(e.list->menuItems(root)).find("Reply in thread") == std::string::npos);
}
TEST("actions: the message menu, item for item, acts through the backend") {
    Env           e(true);
    const ConvRef eng = e.conv("C0ENG");
    e.list->showConversation(eng);
    pump(10);
    Ts linked = 0;
    for (const model::Message &m : e.store.conversation(eng).messages)
        if (m.text.find("<https://gitforge.dev/lumen/atlas-web/pull/1482|") != std::string::npos)
            linked = m.ts;
    REQUIRE(linked != 0);
    // message_list.cpp showContextMenu for someone else's message in Slack.
    CHECK_STR(
        menuLabels(e.list->menuItems(linked)),
        "Reply in thread|Get notified about new replies|-|Copy link|Copy link from message|"
        "Copy message|-|Mark unread|Pin to channel|Save for later|Remind me|-|Forward message|"
        "Summarize down|Add reaction"
    );
    const auto items = e.list->menuItems(linked);
    CHECK_STR(items[0].hint, "T");
    CHECK_STR(items[3].hint, "L");
    CHECK_STR(items[5].hint, "Ctrl+C");
    CHECK_STR(items[7].hint, "U");
    CHECK_STR(items[8].hint, "P");
    CHECK(items[0].icon == uint16_t(gfx::Icon::MessageSquareReply));
    CHECK(items[1].icon == uint16_t(gfx::Icon::Bell));
    CHECK(items[7].icon == uint16_t(gfx::Icon::Eye));
    CHECK(items[10].icon == uint16_t(gfx::Icon::AlarmClock));
    CHECK(!items[12].enabled && !items[13].enabled); // no forwarding hook / AI provider here

    using M = MessageList;
    e.list->runMenuAction(linked, M::kCopyLinkInText);
    CHECK_STR(clipboard(), "https://gitforge.dev/lumen/atlas-web/pull/1482");
    e.list->runMenuAction(linked, M::kCopyLink);
    CHECK_STR(clipboard(), e.store.permalink(eng, linked));
    e.list->runMenuAction(linked, M::kCopyText);
    CHECK(clipboard().rfind("PR for the new tokens is up: atlas-web#1482", 0) == 0);
    e.list->runMenuAction(linked, M::kPin);
    e.list->runMenuAction(linked, M::kSave);
    CHECK(e.store.findMessage(eng, linked)->pinned && e.store.findMessage(eng, linked)->saved);
    CHECK(
        menuLabels(e.list->menuItems(linked)).find("Unpin from channel|Remove from saved|") !=
        std::string::npos
    );
    // Remind me: the presets; a reminder replaces "Remove from saved".
    CHECK_STR(
        menuLabels(MessageList::remindItems()),
        "Remind me about this…|In 20 minutes|In 1 hour|In 3 hours|Tomorrow|Next week|-|Custom…"
    );
    e.list->runMenuAction(linked, M::kRemindPreset + 1); // in 1 hour
    const int64_t due = e.store.reminderAt(eng, linked);
    CHECK(due > base::nowSecs() + 3500 && due < base::nowSecs() + 3700);
    CHECK(
        menuLabels(e.list->menuItems(linked)).find("Unpin from channel|Remove reminder|-|") !=
        std::string::npos
    );
    e.list->runMenuAction(linked, M::kRemoveReminder);
    CHECK(e.store.reminderAt(eng, linked) == 0);
    CHECK_FALSE(e.store.findMessage(eng, linked)->saved);

    // My own message: Edit (when the shell provides it) and Delete.
    bool sent = false;
    e.backend.send(eng, "mine", 0, [&](bool ok, const std::string &) { sent = ok; });
    REQUIRE(until([&] { return sent; }));
    const Ts mine    = sentTs(e.store, eng, "mine");
    Ts       editing = 0;
    e.list->onEdit   = [&](ConvRef, Ts ts) { editing = ts; };
    CHECK_STR(
        menuLabels(e.list->menuItems(mine)),
        "Reply in thread|Turn off notifications for replies|-|Edit message|-|Copy link|"
        "Copy message|-|Mark unread|Pin to channel|Save for later|Remind me|-|Forward message|"
        "Move to thread…|Summarize down|Add reaction|-|Delete message…"
    );
    e.list->runMenuAction(mine, M::kEdit);
    CHECK(editing == mine);
    // My own thread is followed; it can be turned off too.
    CHECK(e.backend.threadFollowed(eng, mine));
    e.list->runMenuAction(mine, M::kUnfollowThread);
    CHECK_FALSE(e.backend.threadFollowed(eng, mine));
    e.list->runMenuAction(mine, M::kDelete); // the confirmation first
    auto *dlg = static_cast<ui::Dialog *>(e.win->topPopup());
    REQUIRE(dlg != nullptr);
    dlg->accept();
    pump(2);
    CHECK(e.store.findMessage(eng, mine) == nullptr);

    // Following by hand: on (Get notified about new replies), off again
    // (Turn off notifications for replies), the label following the state.
    CHECK_FALSE(e.backend.threadFollowed(eng, linked));
    e.list->runMenuAction(linked, M::kFollowThread);
    CHECK(e.backend.threadFollowed(eng, linked));
    CHECK(
        menuLabels(e.list->menuItems(linked))
            .rfind("Reply in thread|Turn off notifications for replies|-|", 0) == 0
    );
    e.list->runMenuAction(linked, M::kUnfollowThread);
    CHECK_FALSE(e.backend.threadFollowed(eng, linked));

    // A thread's messages can mute it (Mute thread).
    Ts root = 0;
    for (const model::Message &m : e.store.conversation(eng).messages)
        if (m.replyCount > 0)
            root = m.ts;
    if (root) {
        CHECK(menuLabels(e.list->menuItems(root)).rfind("Reply in thread|Mute thread|", 0) == 0);
        e.list->runMenuAction(root, M::kMuteThread);
        CHECK(e.store.threadMuted(eng, root));
    }
}

TEST("actions: Save for later and Remind me need messageReminders (session tokens)") {
    // An OAuth workspace has no saved.* — no items, no toolbar Save.
    Env           e(true);
    const ConvRef eng = e.conv("C0ENG");
    e.list->showConversation(eng);
    pump(10);
    const Ts ts = e.store.conversation(eng).messages.back().ts;
    CHECK(menuLabels(e.list->menuItems(ts)).find("Save for later|Remind me") != std::string::npos);
    e.backend.reminders      = false;
    const std::string labels = menuLabels(e.list->menuItems(ts));
    CHECK(labels.find("Save for later") == std::string::npos);
    CHECK(labels.find("Remind me") == std::string::npos);
    CHECK(labels.find("Pin to channel") != std::string::npos);
}

TEST("actions: Mark unread moves the cursor back and holds it while the chat is on screen") {
    Env           e(true);
    const ConvRef design = e.conv("C0DESIGN");
    e.store.updateConversation(design, [](model::Conversation &c) { c.lastRead = 0; });
    e.list->showConversation(design);
    pump(10);
    const auto &msgs = e.store.conversation(design).messages;
    REQUIRE(until([&] { return e.store.conversation(design).lastRead == msgs.back().ts; }));
    // Someone else's message a few from the end.
    Ts             target = 0;
    model::UserRef other  = model::kNoUser;
    for (size_t i = msgs.size(); i-- > 0 && !target;)
        if (msgs[i].user != e.store.me && !msgs[i].isReply() && i + 3 <= msgs.size()) {
            target = msgs[i].ts;
            other  = msgs[i].user;
        }
    REQUIRE(target != 0);
    CHECK(
        menuLabels(e.list->menuItems(target)).find("Copy message|-|Mark unread|Pin to channel") !=
        std::string::npos
    );
    e.list->runMenuAction(target, MessageList::kMarkUnread);
    CHECK(e.store.conversation(design).lastRead == target - 1);
    CHECK(e.store.conversation(design).unread > 0);
    CHECK(e.ctx.unreadHeld(design, 0));
    // The newest message is on screen, yet it stays unread...
    pump(10);
    CHECK(e.store.conversation(design).lastRead == target - 1);
    // ...also when a new message comes in, or the list is shown again in
    // place (a settings change rebuilds it).
    model::Message m;
    m.user = other;
    m.ts   = msgs.back().ts + 1000000;
    m.text = "one more";
    e.store.addMessage(design, std::move(m));
    pump(10);
    e.list->showConversation(design);
    pump(10);
    CHECK(e.store.conversation(design).lastRead == target - 1);
    // Opened again (the shell drops the hold): read as usual.
    e.ctx.releaseUnread(design, 0);
    e.list->showConversation(design);
    e.list->list().scrollToBottom();
    REQUIRE(until([&] { return e.store.conversation(design).lastRead == msgs.back().ts; }));
}

TEST("actions: Mark unread on a reply — the followed thread from there, the channel stays read") {
    Env     e(true);
    // A thread I follow (the demo's: started or replied in) and one I don't.
    ConvRef conv = model::kNoConv, otherConv = model::kNoConv;
    Ts      root = 0, otherRoot = 0;
    for (ConvRef c = 0; c < e.store.conversationCount(); ++c)
        for (const model::Thread &t : e.store.conversation(c).threads) {
            if (t.replies.size() < 2)
                continue;
            if (e.backend.canMarkThreadUnread(c, t.root) && !root) {
                conv = c;
                root = t.root;
            } else if (!e.backend.canMarkThreadUnread(c, t.root) && !otherRoot) {
                otherConv = c;
                otherRoot = t.root;
            }
        }
    REQUIRE(root != 0);
    e.list->showThread(conv, root);
    REQUIRE(until([&] { return e.list->items().size() > 3; }));
    pump(10);
    CHECK(e.store.unreadThreads() == 0);
    const auto &replies = *e.store.replies(conv, root);
    const Ts    reply   = replies[replies.size() - 2].ts;
    const Ts    chRead  = e.store.conversation(conv).lastRead;
    CHECK(menuLabels(e.list->menuItems(reply)).find("Mark unread") != std::string::npos);
    // The root in the panel is the channel's message: the channel's cursor.
    CHECK(menuLabels(e.list->menuItems(root)).find("Mark unread") != std::string::npos);
    e.list->runMenuAction(reply, MessageList::kMarkUnread);
    CHECK(e.store.unreadThreads() == 1); // the Threads entry
    CHECK(e.store.conversation(conv).lastRead == chRead);
    CHECK(e.ctx.unreadHeld(conv, root));
    CHECK_FALSE(e.ctx.unreadHeld(conv, 0));
    pump(10);
    CHECK(e.store.unreadThreads() == 1); // open, but held
    // The Threads page sees the cursor just before the reply.
    bool                        loaded = false;
    model::Backend::ThreadsView page;
    e.backend.loadThreadsView({}, [&](bool ok, model::Backend::ThreadsView p) {
        loaded = ok;
        page   = std::move(p);
    });
    REQUIRE(until([&] { return loaded; }));
    bool seen = false;
    for (const auto &t : page.threads)
        if (t.conv == conv && t.root.ts == root) {
            seen = true;
            CHECK(t.lastRead == reply - 1);
        }
    CHECK(seen);
    // Opened again: it reads itself.
    e.ctx.releaseUnread(conv, root);
    e.list->showThread(conv, root);
    REQUIRE(until([&] { return e.store.unreadThreads() == 0; }));
    // A reply in a thread I don't follow: no item (no cursor of mine there).
    if (otherRoot) {
        e.list->showThread(otherConv, otherRoot);
        REQUIRE(until([&] { return e.list->items().size() > 3; }));
        const auto &rs = *e.store.replies(otherConv, otherRoot);
        CHECK(menuLabels(e.list->menuItems(rs.back().ts)).find("Mark unread") == std::string::npos);
    }
}

TEST("actions: a message link is a chip; a click jumps there or opens the browser") {
    Env           e(false);
    const ConvRef c = addConv(e.store, {});
    model::User   jo;
    jo.id                     = "U3";
    jo.displayName            = "Jo";
    const auto          joRef = e.store.addUser(jo);
    model::Conversation dm;
    dm.id     = "D1";
    dm.kind   = model::ConvKind::Dm;
    dm.dmUser = e.store.findUser("U2");
    e.store.addConversation(std::move(dm));
    model::Conversation g;
    g.id   = "G1";
    g.name = "mpdm-me--mira--jo-1";
    g.kind = model::ConvKind::Group;
    e.store.addConversation(std::move(g));
    auto ref = [](const char *conv, const char *ts, const char *thread = "") {
        return mrkdwn::MessageRef{"acme.slack.com", conv, ts, thread, ""};
    };
    // The chip's label: the place, the author when Slack named one.
    CHECK_STR(messageLinkLabel(e.store, ref("C1", "1.000001")), "#design");
    CHECK_STR(messageLinkLabel(e.store, ref("D1", "1.000001")), "Mira");
    CHECK_STR(messageLinkLabel(e.store, ref("G1", "1.000001")), "group message");
    CHECK_STR(messageLinkLabel(e.store, ref("C9", "1.000001")), "message");
#ifdef MSGA_MULTIBACKEND
    // A channel this workspace doesn't have, named by its service (a
    // Mattermost post of another team): that name, not "message"; one it
    // has keeps its own.
    mrkdwn::MessageRef named = ref("C9", "1.000001");
    named.place              = "#off-topic";
    CHECK_STR(messageLinkLabel(e.store, named), "#off-topic");
    named.conv = "C1";
    CHECK_STR(messageLinkLabel(e.store, named), "#design");
    // The place rides the chip's token.
    named.url = "https://chat.example.com/team/pl/abc";
    CHECK_STR(mrkdwn::refFromToken(mrkdwn::refToToken(named)).place, "#off-topic");
    CHECK_STR(mrkdwn::refFromToken(mrkdwn::refToToken(named)).url, named.url);
    // A backend's chip opens its url: a web link only.
    CHECK(mrkdwn::parseServiceMessageLink(mrkdwn::serviceMessageLink(named)).valid());
    named.url = "file:///etc/passwd";
    CHECK_FALSE(mrkdwn::parseServiceMessageLink(mrkdwn::serviceMessageLink(named)).valid());
#endif
    e.store.setLinkedAuthor("C1", "2.000002", joRef);
    CHECK_STR(messageLinkLabel(e.store, ref("C1", "2.000002")), "Jo in #design");
    CHECK_STR(messageLinkLabel(e.store, ref("C9", "2.000002")), "message");
    CHECK_STR(
        mrkdwn::messagePermalink(ref("C9", "1712.000100", "1711.000001")),
        "https://acme.slack.com/archives/C9/p1712000100?thread_ts=1711.000001&cid=C9"
    );
    // In a message: the chip (icon box + label) on the mention tint.
    std::vector<std::string>   images;
    const text::AttributedText t = richText(
        e.ctx, "see <https://acme.slack.com/archives/C1/p1700000000000100> now", {}, &images
    );
    CHECK(t.text.find("#design") != std::string::npos);
    CHECK(t.text.find("archives") == std::string::npos);
    REQUIRE(images.size() == 1);
    bool tinted = false, box = false;
    for (const text::Span &sp : t.spans) {
        tinted |= std::string_view(t.text).substr(sp.start, sp.end - sp.start).find("#design") !=
                      std::string_view::npos &&
                  sp.style.background == ui::themed(ui::C::MentionBg);
        box |= sp.style.inlineBoxId == 1 && sp.style.background == ui::themed(ui::C::MentionBg);
    }
    CHECK(tinted);
    CHECK(box);
    // Clicks: here → the message (its thread for a reply); elsewhere → browser.
    struct Jump {
        ConvRef c;
        Ts      ts, thread;
    };
    std::vector<Jump>        jumps;
    std::vector<std::string> urls;
    e.ctx.openMessage = [&](ConvRef cc, Ts ts, Ts th) { jumps.push_back({cc, ts, th}); };
    e.ctx.openUrl     = [&](const std::string &u) { urls.push_back(u); };
    auto *label       = e.win->root().add<RichLabel>(e.ctx, nullptr);
    auto  click       = [&](const char *text) {
        jumps.clear();
        urls.clear();
        std::vector<RichLabel::Target> targets;
        const mrkdwn::Rich             r = mrkdwn::parse(text);
        REQUIRE(r.entities.size() == 1);
        targets.push_back({r.entities[0].kind, r.entities[0].data});
        label->setContent({}, std::move(targets), {});
        label->activate(1);
    };
    click("<https://acme.slack.com/archives/C1/p1700000000000100>");
    REQUIRE(jumps.size() == 1);
    CHECK(
        jumps[0].c == c && jumps[0].ts == model::parseTs("1700000000.000100") && !jumps[0].thread
    );
    click(
        "<https://acme.slack.com/archives/C1/p1700000000000200?thread_ts=1700000000.000100&cid=C1>"
    );
    REQUIRE(jumps.size() == 1);
    CHECK(jumps[0].thread == model::parseTs("1700000000.000100"));
    click("<https://other.slack.com/archives/C77/p1700000000000100>");
    CHECK(jumps.empty());
    REQUIRE(urls.size() == 1);
    CHECK_STR(urls[0], "https://other.slack.com/archives/C77/p1700000000000100");
}

// Hovering a URL link underlines it and shows the URL: only the label's
// layout is rebuilt, from the text the label holds (no second copy of the
// message text, none for the hover either).
TEST("actions: link hover underlines without copying the text") {
    Env                  e(false);
    auto                *label = e.win->root().add<RichLabel>(e.ctx, nullptr);
    text::AttributedText t;
    text::Style          st;
    t.append("see the ", st);
    st.linkId = 1;
    t.append("docs", st);
    std::vector<RichLabel::Target> targets;
    targets.push_back({mrkdwn::Kind::Link, "https://x.example/a"});
    label->setContent(std::move(t), std::move(targets), {});
    label->measureContent(400, 100);
    REQUIRE(label->textLayout() != nullptr);
    const ui::RectF  caret  = label->textLayout()->caretRect(10);
    const ui::PointF o      = label->textOrigin();
    const size_t     builds = text::layoutBuilds(), copied = text::layoutTextOwned();
    ui::Event        ev{ui::EventType::PointerMove, {o.x + caret.x, o.y + caret.y + caret.h / 2}};
    REQUIRE(label->linkAt(ev.pos) == 1);
    label->onEvent(ev);
    CHECK_STR(label->tooltip(), "https://x.example/a");
    label->measureContent(400, 100);
    CHECK(text::layoutBuilds() == builds); // the underline is paint time only
    CHECK(text::layoutTextOwned() == copied);
    // The label's own spans stay as set: the underline is the layout's.
    REQUIRE(label->richText() != nullptr);
    for (const text::Span &sp : label->richText()->spans)
        CHECK(!sp.style.underline);
    // Off the link: no tooltip.
    ev.type = ui::EventType::PointerLeave;
    label->onEvent(ev);
    CHECK(label->tooltip().empty());
}

TEST("image: two or more pictures are a gallery of equal 180-px tiles") {
    Env               e(false);
    model::Message    m   = msg(model::kNoUser, 1700000000, "pics");
    const std::string png = asset("avatars/mira.png");
    for (int i = 0; i < 4; ++i) {
        model::File f;
        f.name   = "p" + std::to_string(i) + ".png";
        f.mime   = "image/png";
        f.path   = png;
        f.width  = 400;
        f.height = 300;
        m.extras().files.push_back(f);
    }
    model::File doc;
    doc.name = "notes.txt";
    doc.mime = "text/plain";
    doc.path = "/tmp/notes.txt";
    m.extras().files.insert(m.extras().files.begin(), doc);
    std::vector<model::Message> msgs;
    msgs.push_back(std::move(m));
    const ConvRef c = addConv(e.store, std::move(msgs));
    e.list->showConversation(c);
    pump(10);
    // Find the gallery: a view whose children are four 180-px tiles, 2×2.
    prim::Fn<ui::View *(ui::View *)> find = [&](ui::View *v) -> ui::View * {
        if (v->childCount() == 4 && v->child(0)->height() == 180 && v->child(3)->height() == 180)
            return v;
        for (size_t i = 0; i < v->childCount(); ++i)
            if (ui::View *f = find(v->child(i)))
                return f;
        return nullptr;
    };
    ui::View *g = find(&e.win->root());
    REQUIRE(g != nullptr);
    CHECK(g->width() <= 520);
    CHECK(g->child(0)->frame().y == g->child(1)->frame().y); // two per row for four
    CHECK(g->child(2)->frame().y == 180 + 8);
    CHECK(g->child(0)->width() == g->child(1)->width());
    CHECK(g->child(1)->frame().x == g->child(0)->width() + 8);
}

TEST("actions: the link and file menus") {
    Env           e(true);
    const ConvRef design = e.conv("C0DESIGN");
    e.list->showConversation(design);
    pump(10);
    CHECK_STR(menuLabels(MessageList::linkMenuItems()), "Open link|Copy link");
    Ts          withImage = 0;
    std::string path;
    for (const model::Message &m : e.store.conversation(design).messages)
        for (const model::File &f : m.files())
            if (f.isImage()) {
                withImage = m.ts;
                path      = f.path;
            }
    REQUIRE(withImage != 0);
    // Someone else's image: no delete.
    CHECK_STR(
        menuLabels(e.list->fileMenuItems(withImage, path)), "Copy link to image|Copy full image"
    );
    e.list->runMenuAction(withImage, MessageList::kCopyImageLink, path);
    CHECK_STR(clipboard(), file::toFileUrl(path));
    // Copy full image: a background job while the bytes are read off-thread.
    e.list->runMenuAction(withImage, MessageList::kCopyImage, path);
    REQUIRE(model::jobs().count() == 1);
    CHECK(model::jobs().descriptions()[0].rfind("Copying ", 0) == 0);
    REQUIRE(until([&] { return model::jobs().count() == 0; }));
    std::string png;
    REQUIRE(file::readAll(path, &png));
    CHECK(clipboard("image/png") == png);
    CHECK_STR(clipboard("text/uri-list"), file::toFileUrl(path));
    // As an admin: "Delete image…" after a separator, and it deletes.
    e.store.user(e.store.me).admin = true;
    CHECK_STR(
        menuLabels(e.list->fileMenuItems(withImage, path)),
        "Copy link to image|Copy full image|-|Delete image…"
    );
    e.list->runMenuAction(withImage, MessageList::kDeleteFile, path);
    CHECK(e.store.findMessage(design, withImage)->files().empty());
    // A CSV file: Preview (disabled: no table viewer yet), Copy link to file.
    const ConvRef general = e.conv("C0GENERAL");
    Ts            csvTs   = 0;
    std::string   csv;
    for (const model::Message &m : e.store.conversation(general).messages)
        for (const model::File &f : m.files())
            if (f.name.size() > 4 && f.name.compare(f.name.size() - 4, 4, ".csv") == 0) {
                csvTs = m.ts;
                csv   = f.path;
            }
    REQUIRE(csvTs != 0);
    e.list->showConversation(general);
    pump(10);
    CHECK(menuLabels(e.list->fileMenuItems(csvTs, csv)).rfind("Preview|Copy link to file", 0) == 0);
    // Preview: read and parsed in the background, then the table viewer.
    e.list->runMenuAction(csvTs, MessageList::kPreview, csv);
    CHECK(e.win->topPopup() == nullptr);
    REQUIRE(model::jobs().count() == 1);
    CHECK_STR(model::jobs().descriptions()[0], "Downloading signups-week-37.csv");
    REQUIRE(until([&] { return model::jobs().count() == 0; }));
    pump(2);
    REQUIRE(e.win->topPopup() != nullptr);
    e.win->topPopup()->close();
    pump(2);
}

TEST("actions: a shared message's files open in the viewer, never deleted or forwarded") {
    Env e(false);
    e.ctx.forwardMessage = [](ConvRef, Ts, const std::string &) {};
    const int64_t     t0 = sameDayStart(3600);
    model::Attachment un;
    un.msgUnfurl   = true;
    un.linkPreview = true;
    un.author      = "Mira";
    un.channel     = "C1";
    un.ts          = (t0 - 60) * 1000000;
    model::File img;
    img.id     = "FIMG";
    img.name   = "mira.png";
    img.mime   = "image/png";
    img.path   = asset("avatars/mira.png");
    img.width  = 256;
    img.height = 256;
    un.files.push_back(img);
    model::Message m = msg(0, t0, "look"); // mine: its own files could be deleted
    m.extras().attachments.push_back(un);
    std::vector<model::Message> ms;
    ms.push_back(std::move(m));
    e.list->showConversation(addConv(e.store, std::move(ms)));
    pump(8);
    const Ts ts = t0 * 1000000;
    CHECK_STR(
        menuLabels(e.list->fileMenuItems(ts, img.path)), "Copy link to image|Copy full image"
    );
    e.list->openFileViewer(ts, img.path);
    pump(2);
    ui::Popup *viewer = e.win->topPopup();
    REQUIRE(viewer != nullptr);
    ui::View *download = findByTooltip(viewer, "Download");
    ui::View *forward  = findByTooltip(viewer, "Forward");
    REQUIRE(download != nullptr);
    REQUIRE(forward != nullptr);
    CHECK(download->visible());
    CHECK_FALSE(forward->visible());
    viewer->close();
    pump(2);
}

TEST("blocks: link previews off never leaves a message blank (issue #305)") {
    Env e(false);
    e.ctx.linkPreviews   = false;
    const int64_t     t0 = sameDayStart(3600);
    model::Attachment preview;
    preview.msgUnfurl       = true;
    preview.linkPreview     = true;
    preview.author          = "Mira";
    preview.text            = "fun times";
    model::Attachment share = preview; // forwarded: the message's own content
    share.linkPreview       = false;
    std::vector<model::Message> ms;
    for (const auto &[text, a] :
         {std::pair{"a link", &preview}, {"", &preview}, {"a note", &share}, {"", &share}}) {
        model::Message m = msg(0, t0 + int64_t(ms.size()), text);
        m.extras().attachments.push_back(*a);
        ms.push_back(std::move(m));
    }
    e.list->showConversation(addConv(e.store, std::move(ms)));
    pump(8);
    const auto hidden = [&](int i) {
        return e.list->attachmentHidden(*e.list->message((t0 + i) * 1000000), 0);
    };
    CHECK(hidden(0)); // the text still has the link
    CHECK_FALSE(hidden(1));
    CHECK_FALSE(hidden(2));
    CHECK_FALSE(hidden(3));
}

TEST("actions: the viewer plays a GIF, not a still copy of it over it (issue #201)") {
    Env           e(false);
    const int64_t t0 = sameDayStart(3600);
    // Slack's shape: path = url_private (the GIF itself, no thumbnail),
    // original = url_private_download.
    model::File   gif;
    gif.id            = "FGIF";
    gif.name          = "bouncing-ball.gif";
    gif.mime          = "image/gif";
    gif.path          = asset("gifs/bouncing-ball.gif");
    gif.original      = asset("gifs/download/bouncing-ball.gif");
    gif.width         = 64;
    gif.height        = 64;
    // A backend with a still preview of the GIF (Mattermost's /preview).
    model::File still = gif;
    still.id          = "FSTILL";
    still.path        = asset("avatars/mira.png");
    still.original    = asset("gifs/bouncing-ball.gif");
    // Mattermost's GIF: one URL, the file itself, with no .gif to go by.
    model::File bare  = gif;
    bare.id           = "FBARE";
    bare.path         = "/api/v4/files/FBARE";
    bare.original.clear();
    // Mattermost's WebP: a still preview over the file, neither with an
    // extension; the file is typed a WebP and plays.
    model::File webp = gif;
    webp.id          = "FWEBP";
    webp.mime        = "image/webp";
    webp.path        = "/api/v4/files/FWEBP/preview";
    webp.original    = "/api/v4/files/FWEBP";
    model::Message m = msg(0, t0, "look");
    m.extras().files = {gif, still, bare, webp};
    std::vector<model::Message> ms;
    ms.push_back(std::move(m));
    e.list->showConversation(addConv(e.store, std::move(ms)));
    pump(8);
    const Ts ts     = t0 * 1000000;
    // The viewer's children: the bar, its picture layers, then Previous /
    // Next (this message has two pictures).
    auto     images = [](ui::View *v) {
        std::vector<CachedImage *> out;
        for (size_t i = 1; i < v->childCount(); ++i)
            if (v->child(i)->tooltip() != "Previous" && v->child(i)->tooltip() != "Next")
                out.push_back(static_cast<CachedImage *>(v->child(i)));
        return out;
    };
    e.list->openFileViewer(ts, gif.path);
    pump(2);
    ui::Popup *viewer = e.win->topPopup();
    REQUIRE(viewer != nullptr);
    std::vector<CachedImage *> shown = images(viewer);
    REQUIRE(shown.size() == 1);
    CHECK_STR(shown[0]->path(), gif.path);
    CHECK(shown[0]->animated());
    viewer->close();
    pump(2);
    e.list->openFileViewer(ts, still.path);
    pump(2);
    viewer = e.win->topPopup();
    REQUIRE(viewer != nullptr);
    shown = images(viewer);
    REQUIRE(shown.size() == 2);
    CHECK_FALSE(shown[0]->animated());
    CHECK_STR(shown[1]->path(), still.original);
    CHECK(shown[1]->animated());
    viewer->close();
    pump(2);
    e.list->openFileViewer(ts, bare.path);
    pump(2);
    viewer = e.win->topPopup();
    REQUIRE(viewer != nullptr);
    shown = images(viewer);
    REQUIRE(shown.size() == 1);
    CHECK_STR(shown[0]->path(), bare.path);
    CHECK(shown[0]->animated());
    viewer->close();
    pump(2);
    e.list->openFileViewer(ts, webp.path);
    pump(2);
    viewer = e.win->topPopup();
    REQUIRE(viewer != nullptr);
    shown = images(viewer);
    REQUIRE(shown.size() == 2);
    CHECK_FALSE(shown[0]->animated());
    CHECK_STR(shown[1]->path(), webp.original);
    CHECK(shown[1]->animated());
    viewer->close();
    pump(2);
}

TEST("actions: an uploaded GIF plays inline by its type, its URL with no .gif") {
    // Mattermost's shape: the file at /api/v4/files/{id}, no extension. The
    // same bytes typed a GIF play (every frame held), typed a PNG don't.
    const std::string dir = base::test::makeTempDir("msga-upload-gif");
    std::string       bytes;
    REQUIRE(file::readAll(asset("gifs/bouncing-ball.gif"), &bytes));
    const std::string upload = dir + "/FGIF";
    REQUIRE(file::writeAtomic(upload, bytes));
    const auto held = [&](const char *mime, int files) {
        Env           e(false);
        const int64_t t0 = sameDayStart(3600);
        model::File   f;
        f.id             = "FGIF";
        f.name           = "C2567F6B-73145.gif";
        f.mime           = mime;
        f.path           = upload;
        f.width          = 240;
        f.height         = 160;
        model::Message m = msg(0, t0, "look");
        for (int i = 0; i < files; ++i) // two or more: the gallery's tiles
            m.extras().files.push_back(f);
        std::vector<model::Message> ms;
        ms.push_back(std::move(m));
        e.list->showConversation(addConv(e.store, std::move(ms)));
        pump(8);
        CHECK(until([&] { return e.images.pending() == 0; }));
        pump(2);
        return e.images.bytes();
    };
    for (int files : {1, 2}) {
        const size_t still = held("image/png", files);
        REQUIRE(still > 0);
        CHECK(held("image/gif", files) > still);
    }
}

TEST("actions: the viewer goes through a message's pictures, looping, by button and arrow key") {
    Env           e(false);
    const int64_t t0 = sameDayStart(3600);
    // Two pictures and a file with no preview between them (skipped).
    model::File   a;
    a.id     = "FA";
    a.name   = "alex.png";
    a.mime   = "image/png";
    a.path   = asset("avatars/alex.png");
    a.width  = 256;
    a.height = 256;
    model::File zip;
    zip.id             = "FZ";
    zip.name           = "notes.zip";
    zip.mime           = "application/zip";
    zip.path           = "/files/FZ";
    model::File b      = a;
    b.id               = "FB";
    b.name             = "mira.png";
    b.path             = asset("avatars/mira.png");
    model::File c      = a;
    c.id               = "FC";
    c.name             = "deploybot.png";
    c.path             = asset("avatars/deploybot.png");
    model::Message m   = msg(0, t0, "pics");
    m.extras().files   = {a, zip, b};
    model::Message one = msg(0, t0 + 60, "one pic");
    one.extras().files = {c};
    std::vector<model::Message> ms;
    ms.push_back(std::move(m));
    ms.push_back(std::move(one));
    e.list->showConversation(addConv(e.store, std::move(ms)));
    pump(8);
    const Ts ts        = t0 * 1000000;
    auto     shownPath = [&]() -> std::string {
        ui::Popup *v = e.win->topPopup();
        return v && v->childCount() > 1 ? static_cast<CachedImage *>(v->child(1))->path() : "";
    };
    auto *h     = app().platform().testHooks();
    // A real click: the button takes the press, the backdrop doesn't close.
    auto  click = [&](const char *tip) {
        ui::View *btn = findByTooltip(e.win->topPopup(), tip);
        REQUIRE(btn != nullptr);
        const ui::RectF br = btn->windowRect();
        h->injectPointerMove(e.win->native(), {br.x + br.w / 2, br.y + br.h / 2});
        pump(2);
        h->injectButton(e.win->native(), plat::Button::Left, true);
        h->injectButton(e.win->native(), plat::Button::Left, false);
        pump(2);
    };
    auto key = [&](plat::Key k) {
        h->injectKey(e.win->native(), k, true);
        h->injectKey(e.win->native(), k, false);
        pump(2);
    };
    e.list->openFileViewer(ts, a.path);
    pump(2);
    REQUIRE(e.win->topPopup() != nullptr);
    CHECK_STR(shownPath(), a.path);
    click("Next");
    CHECK_STR(shownPath(), b.path); // the zip has no picture to show
    click("Next");
    CHECK_STR(shownPath(), a.path); // looped round
    click("Previous");
    CHECK_STR(shownPath(), b.path); // and back the other way
    key(plat::Key::Left);
    CHECK_STR(shownPath(), a.path);
    key(plat::Key::Right);
    CHECK_STR(shownPath(), b.path);
    // One viewer at a time: each step replaced the last.
    e.win->topPopup()->close();
    pump(2);
    CHECK(e.win->topPopup() == nullptr);
    // A message with one picture has nothing to go through.
    e.list->openFileViewer(ts + 60 * 1000000, c.path);
    pump(2);
    REQUIRE(e.win->topPopup() != nullptr);
    CHECK(findByTooltip(e.win->topPopup(), "Next") == nullptr);
    key(plat::Key::Right);
    CHECK_STR(shownPath(), c.path);
    e.win->topPopup()->close();
    pump(2);
}

TEST("actions: a remote CSV's Preview downloads it to a temporary file, removed once read") {
    Env           e(true);
    const ConvRef general = e.conv("C0GENERAL");
    Ts            ts      = 0;
    std::string   url;
    for (model::Message &m : e.store.conversation(general).messages)
        for (model::File &f : m.extras().files)
            if (f.name == "signups-week-37.csv") {
                ts     = m.ts;
                f.path = url = "https://files.csv.test/files/signups-week-37.csv";
            }
    REQUIRE(ts != 0);
    e.list->showConversation(general);
    pump(10);
    e.list->runMenuAction(ts, MessageList::kPreview, url);
    REQUIRE(until([&] { return model::jobs().count() == 0; }));
    pump(2);
    REQUIRE(e.backend.asked.size() == 1);
    CHECK_STR(e.backend.asked[0].url, url);
    CHECK_FALSE(file::exists(e.backend.asked[0].to));
    CHECK_FALSE(file::exists(std::string(file::dirName(e.backend.asked[0].to))));
    REQUIRE(e.win->topPopup() != nullptr);
    e.win->topPopup()->close();
    pump(2);
    // A failed download ends the job and opens nothing.
    for (model::Message &m : e.store.conversation(general).messages)
        for (model::File &f : m.extras().files)
            if (f.path == url)
                f.path = url = "https://files.csv.test/files/missing.csv";
    e.list->runMenuAction(ts, MessageList::kPreview, url);
    REQUIRE(until([&] { return model::jobs().count() == 0; }));
    pump(2);
    CHECK(e.win->topPopup() == nullptr);
    CHECK_FALSE(file::exists(e.backend.asked.back().to));
}

TEST("actions: right click on a message opens its menu, and R opens the reaction picker") {
    Env            e(true);
    const ConvRef  eng      = e.conv("C0ENG");
    model::UserRef hovered  = model::kNoUser;
    int            lastMode = -1;
    e.ctx.profileHover      = [&](model::UserRef u, ui::RectF, int mode) {
        hovered  = u;
        lastMode = mode;
    };
    e.list->showConversation(eng);
    pump(10);
    const model::Message &last = e.store.conversation(eng).messages.back();
    ui::View             *row  = e.row(last.ts);
    REQUIRE(row != nullptr);
    const ui::RectF av = row->child(0)->windowRect();
    auto           *h  = app().platform().testHooks();
    h->injectPointerMove(e.win->native(), {av.x + 5, av.y + 5});
    pump(2);
    CHECK(hovered == last.user && lastMode == 1);
    h->injectPointerMove(e.win->native(), {av.x + 400, av.y + 30});
    pump(2);
    CHECK(lastMode == 0);
    auto openContext = [&](ui::PointF point) {
        h->injectPointerMove(e.win->native(), {point.x, point.y});
        pump(2);
        h->injectButton(e.win->native(), plat::Button::Right, true);
        h->injectButton(e.win->native(), plat::Button::Right, false);
        pump(4);
        return static_cast<ui::Menu *>(e.win->topPopup());
    };
    auto *menu = openContext({av.x + 5, av.y + 5});
    REQUIRE(menu != nullptr);
    CHECK(menuLabels(menu->items()) == menuLabels(e.list->menuItems(last.ts)));
    menu->close();
    menu = openContext({av.x + 400, av.y + 30});
    REQUIRE(menu != nullptr);
    CHECK(menuLabels(menu->items()) == menuLabels(e.list->menuItems(last.ts)));
    h->injectKey(e.win->native(), plat::Key::R, true);
    h->injectKey(e.win->native(), plat::Key::R, false);
    pump(4);
    REQUIRE(e.win->topPopup() && e.win->topPopup() != menu);
    static_cast<EmojiPicker *>(e.win->topPopup())->pick("tada");
    pump(4);
    const auto &reactions = e.store.findMessage(eng, last.ts)->reactions;
    CHECK(std::any_of(reactions.begin(), reactions.end(), [&](const model::Reaction &r) {
        return r.name == "tada" && e.store.reactedByMe(r);
    }));
}

TEST("actions: right clicking a link keeps the message menu and offers the clicked address") {
    Env                         e(false);
    const int64_t               t0 = sameDayStart(3600);
    const Ts                    ts = t0 * 1000000;
    std::vector<model::Message> ms;
    ms.push_back(msg(0, t0, "<https://first.test|First> and <https://second.test|Second>"));
    const ConvRef ch = addConv(e.store, std::move(ms));
    e.list->showConversation(ch);
    pump(8);
    auto *row = static_cast<MessageRow *>(e.row(ts));
    REQUIRE(row && !row->selectionLabels().empty());
    auto      *label = static_cast<RichLabel *>(row->selectionLabels().front());
    auto      *h     = app().platform().testHooks();
    const auto hit   = label->textLayout()->selectionRects(10, 11);
    REQUIRE(!hit.empty());
    const auto p = label->mapToWindow(
        {label->textOrigin().x + hit[0].x + hit[0].w / 2,
         label->textOrigin().y + hit[0].y + hit[0].h / 2}
    );
    h->injectPointerMove(e.win->native(), {p.x, p.y});
    pump(2);
    h->injectButton(e.win->native(), plat::Button::Right, true);
    h->injectButton(e.win->native(), plat::Button::Right, false);
    pump(4);
    auto *menu = static_cast<ui::Menu *>(e.win->topPopup());
    REQUIRE(menu != nullptr);
    // The message menu without "Copy link from message": "Copy link address"
    // is the one copy of a link here, the clicked one.
    auto messageItems = e.list->menuItems(ts);
    REQUIRE(std::erase_if(messageItems, [](const ui::MenuItem &item) {
                return item.id == MessageList::kCopyLinkInText;
            }) == 1);
    CHECK(menuLabels(menu->items()).starts_with(menuLabels(messageItems)));
    const auto &items = menu->items();
    CHECK(std::none_of(items.begin(), items.end(), [](const ui::MenuItem &item) {
        return item.id == MessageList::kCopyLinkInText;
    }));
    const auto copy = std::find_if(items.begin(), items.end(), [](const ui::MenuItem &item) {
        return item.id == MessageList::kCopyLinkUrl;
    });
    REQUIRE(copy != items.end());
    menu->setCurrent(int(copy - items.begin()));
    h->injectKey(e.win->native(), plat::Key::Enter, true);
    h->injectKey(e.win->native(), plat::Key::Enter, false);
    pump(2);
    CHECK_STR(clipboard(), "https://second.test");
}

TEST("actions: the hover toolbar — react, reply, forward, save, more; save toggles") {
    Env           e(true);
    const ConvRef design  = e.conv("C0DESIGN");
    ConvRef       fwdConv = model::kNoConv;
    Ts            fwdTs   = 0;
    std::string   fwdFile = "-";
    e.ctx.forwardMessage  = [&](ConvRef c, Ts ts, const std::string &f) {
        fwdConv = c;
        fwdTs   = ts;
        fwdFile = f;
    };
    e.list->showConversation(design);
    pump(10);
    const model::Message &last = e.store.conversation(design).messages.back();
    ui::View             *row  = e.row(last.ts);
    REQUIRE(row != nullptr);
    auto           *h  = app().platform().testHooks();
    const ui::RectF rr = row->windowRect();
    h->injectPointerMove(e.win->native(), {rr.x + 300, rr.y + 20});
    pump(4);
    // The five buttons after the (empty) one-click reactions, their tooltips,
    // 28-px buttons in a 16/12-padded card
    // (Ask agent hidden: no agent links here).
    ui::View *fwd = findByTooltip(e.win->root().child(0), "Forward message");
    REQUIRE(fwd != nullptr);
    ui::View *card = fwd->parent();
    REQUIRE(card->visible());
    REQUIRE(card->childCount() == 7);
    CHECK_FALSE(card->child(0)->visible()); // no one-click reactions without the shell
    CHECK_STR(card->child(1)->tooltip(), "Add reaction");
    CHECK_STR(card->child(2)->tooltip(), "Reply in thread");
    CHECK_STR(card->child(4)->tooltip(), "Save for later");
    CHECK_FALSE(card->child(5)->visible());
    CHECK_STR(card->child(6)->tooltip(), "More actions");
    CHECK(near(card->frame().w, 16 + 5 * 28 + 4 * 4) && near(card->frame().h, 40));
    // Above the row, its bottom tenth over the row's top edge (40 × 0.9 = 36
    // above it), 12 px from the right.
    CHECK(near(card->windowRect().y, rr.y - 36, 1));
    CHECK(near(card->windowRect().x + card->frame().w, e.win->size().w - 12, 1));
    // Forward asks the shell for its dialog; Save toggles the bookmark.
    static_cast<ui::Clickable *>(card->child(3))->activate();
    CHECK(fwdConv == design && fwdTs == last.ts && fwdFile.empty());
    static_cast<ui::Clickable *>(card->child(4))->activate();
    CHECK(e.store.findMessage(design, last.ts)->saved);
    CHECK_STR(card->child(4)->tooltip(), "Remove from saved");
    static_cast<ui::Clickable *>(card->child(4))->activate();
    CHECK_FALSE(e.store.findMessage(design, last.ts)->saved);
    // A reminder is a saved item too: Save removes it whole.
    e.backend.setReminder(design, last.ts, base::nowSecs() + 3600);
    static_cast<ui::Clickable *>(card->child(4))->activate();
    CHECK(e.store.reminderAt(design, last.ts) == 0 && !e.store.findMessage(design, last.ts)->saved);
    // No toolbar on a pending send.
    e.backend.send(design, "pending one", 0, nullptr);
    pump(2);
    const Ts pend = sentTs(e.store, design, "pending one");
    REQUIRE(e.store.findMessage(design, pend)->pending);
    e.list->scrollToMessage(pend, false, false);
    pump(4);
    if (ui::View *pr = e.row(pend)) {
        const ui::RectF p = pr->windowRect();
        h->injectPointerMove(e.win->native(), {p.x + 300, p.y + 10});
        pump(2);
        CHECK_FALSE(card->visible());
    }
}

TEST("actions: the robot asks an agent, active on a linked thread; its menu items") {
    Env                                                  e(true);
    const ConvRef                                        design     = e.conv("C0DESIGN");
    // The shell's links, stood in for: the newest message's thread linked.
    Ts                                                   linkedRoot = 0;
    std::vector<std::pair<Ts, Context::AgentLinkAction>> actions;
    std::string                                          quote;
    e.ctx.agentLink = [&](ConvRef, const model::Message &m) {
        Context::AgentLink a;
        a.offered  = true;
        a.linked   = (m.isReply() ? m.threadTs : m.ts) == linkedRoot;
        a.root     = a.linked && m.ts == linkedRoot;
        a.canAllow = a.linked;
        return a;
    };
    e.ctx.agentLinkAction = [&](ConvRef, Ts ts, Context::AgentLinkAction a, const std::string &q) {
        actions.push_back({ts, a});
        quote = q;
    };
    e.list->showConversation(design);
    pump(10);
    const model::Message &last = e.store.conversation(design).messages.back();
    ui::View             *row  = e.row(last.ts);
    REQUIRE(row != nullptr);
    auto           *h  = app().platform().testHooks();
    const ui::RectF rr = row->windowRect();
    h->injectPointerMove(e.win->native(), {rr.x + 300, rr.y + 20});
    pump(4);
    // Hovering the message shows the robot before More actions.
    auto *robot = static_cast<IconButton *>(findByTooltip(e.win->root().child(0), "Ask agent"));
    REQUIRE(robot != nullptr);
    REQUIRE(robot->visible());
    CHECK(robot->icon() == gfx::Icon::Bot);
    CHECK(robot->parent()->child(6) == findByTooltip(e.win->root().child(0), "More actions"));
    CHECK(robot->ink() != ui::C::Accent);
    robot->activate();
    REQUIRE(actions.size() == 1);
    CHECK(actions[0].first == last.ts && actions[0].second == Context::AgentLinkAction::Ask);
    // Quoted for an external agent: the message, or what is selected in it.
    CHECK(quote.starts_with("> " + plainText(e.store, last.text).substr(0, 5)));
    CHECK(quote.find(e.store.permalink(design, last.ts, last.threadTs)) != std::string::npos);
    e.list->select({last.ts, 1}, {last.ts, 4});
    robot->activate();
    // Trimmed: which message is the newest, and so what is selected, depends
    // on the time of day.
    const std::string selected = e.list->selectedText();
    REQUIRE(!str::trim(selected).empty());
    CHECK(quote.starts_with(str::concat({"> ", str::trim(selected), "\n"})));
    e.list->clearSelection();
    actions.pop_back();
    // The menu's does the same.
    std::string labels = menuLabels(e.list->menuItems(last.ts));
    CHECK(labels.find("Ask agent") != std::string::npos);
    e.list->runMenuAction(last.ts, MessageList::kAskAgent);
    REQUIRE(actions.size() == 2);
    CHECK(actions[0] == actions[1]);
    actions.pop_back();
    CHECK(labels.find("Unlink agent") == std::string::npos);
    // Linked: active, "Open agent thread"; the menu lets its author ask and
    // the root unlink.
    linkedRoot = last.ts;
    e.list->refreshToolbar();
    CHECK(robot->ink() == ui::C::Accent);
    CHECK_STR(robot->tooltip(), "Open agent thread");
    labels = menuLabels(e.list->menuItems(last.ts));
    CHECK(labels.find("Open agent thread") != std::string::npos);
    CHECK(labels.find("Allow ") != std::string::npos);
    CHECK(labels.find(" to ask agent") != std::string::npos);
    CHECK(labels.find("Unlink agent") != std::string::npos);
    e.list->runMenuAction(last.ts, MessageList::kUnlinkAgent);
    REQUIRE(actions.size() == 2);
    CHECK(actions[1].second == Context::AgentLinkAction::Unlink);
    // Nothing offered (no Claude Code workspace): hidden.
    e.ctx.agentLink = [](ConvRef, const model::Message &) { return Context::AgentLink{}; };
    e.list->refreshToolbar();
    CHECK_FALSE(robot->visible());
    CHECK(menuLabels(e.list->menuItems(last.ts)).find("agent") == std::string::npos);
}

TEST("actions: an alert that is all attachment is quoted for the agent with what it says") {
    Env               e(false);
    const int64_t     t0 = sameDayStart(3600);
    // Slack's app alerts: no text, a card of a title and fields, a card of blocks.
    model::Attachment card;
    card.title  = "Disk almost full";
    card.fields = {{"Host", "db-1"}};
    model::Attachment structured;
    structured.blocks.resize(2);
    structured.blocks[0].kind = model::Block::Kind::Header;
    structured.blocks[0].text = "Deploy failed";
    structured.blocks[1].text = "Exit code *3*";
    model::Message m          = msg(1, t0, "");
    m.extras().attachments    = {card, structured};
    std::vector<model::Message> ms;
    ms.push_back(std::move(m));
    std::string quote;
    e.ctx.agentLink = [](ConvRef, const model::Message &) {
        Context::AgentLink a;
        a.offered = true;
        return a;
    };
    e.ctx.agentLinkAction = [&](ConvRef, Ts, Context::AgentLinkAction, const std::string &q) {
        quote = q;
    };
    e.list->showConversation(addConv(e.store, std::move(ms)));
    pump(8);
    ui::View *row = e.row(t0 * 1000000);
    REQUIRE(row != nullptr);
    const ui::RectF r = row->windowRect();
    app().platform().testHooks()->injectPointerMove(e.win->native(), {r.x + 300, r.y + 20});
    pump(4);
    auto *robot = static_cast<IconButton *>(findByTooltip(e.win->root().child(0), "Ask agent"));
    REQUIRE(robot != nullptr);
    robot->activate();
    CHECK(
        quote.starts_with("> Disk almost full\n> Host: db-1\n> Deploy failed\n> Exit code 3\n\n")
    );
}

TEST("actions: Up/Down choose a message; Enter replies, Shift+F10 opens its menu") {
    Env           e(true);
    const ConvRef design = e.conv("C0DESIGN");
    e.list->showConversation(design);
    pump(10);
    const auto press = [&](plat::Key k, uint32_t mods = 0) {
        plat::Event ev;
        ev.type = plat::EventType::KeyDown;
        ev.key  = k;
        ev.mods = mods;
        e.win->handle(ev);
        pump(4);
    };
    std::vector<Ts> shown;
    for (const auto &it : e.list->items())
        if (it.kind == Kind::Message)
            shown.push_back(it.ts);
    const auto chosen = [&] { return e.list->toolbarRow() ? e.list->toolbarRow()->ts() : Ts(0); };
    e.win->setFocus(&e.list->list(), true); // as Tab does
    pump(4);
    CHECK(chosen() == shown.back());
    Ts ts = 0;
    for (size_t i = 2; i <= 6 && i <= shown.size(); ++i) { // past the viewport's top
        ts = shown[shown.size() - i];
        for (int n = 0; n < 20 && chosen() != ts; ++n)
            press(plat::Key::Up); // a tall one scrolls first
        REQUIRE(chosen() == ts);
    }
    press(plat::Key::Enter);
    REQUIRE(e.threads.size() == 1);
    CHECK(e.threads[0].second == ts);
    press(plat::Key::F10, plat::ModShift);
    CHECK(e.win->topPopup() != nullptr);
    press(plat::Key::Escape); // the menu, then the choice
    CHECK(e.win->topPopup() == nullptr && chosen() == ts);
    press(plat::Key::Escape);
    CHECK(chosen() == 0);
}

// The list with the keyboard on it, as Tab leaves it.
struct KeyEnv : Env {
    ConvRef design;
    KeyEnv() : Env(true), design(conv("C0DESIGN")) {
        list->showConversation(design);
        pump(10);
    }
    void tabIn() {
        win->setFocus(&list->list(), true);
        pump();
    }
    void press(plat::Key k, uint32_t mods = 0) {
        plat::Event ev;
        ev.type = plat::EventType::KeyDown;
        ev.key  = k;
        ev.mods = mods;
        win->handle(ev);
        pump();
    }
    void move(ui::PointF p) {
        app().platform().testHooks()->injectPointerMove(win->native(), {p.x, p.y});
        pump();
    }
    void settle() { // a glide's end
        for (float at = -1; at != list->list().scrollOffset();) {
            at             = list->list().scrollOffset();
            const double t = app().nowMs() + 60;
            until([&] { return app().nowMs() > t; });
        }
    }
    Ts         chosen() const { return list->toolbarRow() ? list->toolbarRow()->ts() : Ts(0); }
    ui::View  *toolbar() const { return list->replyButton()->parent(); }
    // A point on message ts, clear of its text and of the toolbar's end.
    ui::PointF on(Ts ts) {
        const ui::RectF r = row(ts)->windowRect();
        return {r.x + 300, r.y + r.h / 2};
    }
    Ts nth(size_t fromEnd) const { // 1: the newest message
        for (size_t i = list->items().size(); i-- > 0;)
            if (list->items()[i].kind == Kind::Message && --fromEnd == 0)
                return list->items()[i].ts;
        return 0;
    }
};

TEST("actions: after a click Up/Down scroll the list, and Enter does nothing") {
    KeyEnv e;
    e.move(e.on(e.nth(2)));
    REQUIRE(e.chosen() == e.nth(2));
    e.win->setFocus(&e.list->list()); // as a click does: no ring
    const float at = e.list->list().scrollOffset();
    e.press(plat::Key::Enter);
    CHECK(e.threads.empty());
    e.press(plat::Key::Up);
    until([&] { return e.list->list().scrollOffset() <= at - 39; }, 500);
    CHECK(e.list->list().scrollOffset() <= at - 39);
}

TEST("actions: the robot's key does nothing once its toolbar is gone") {
    KeyEnv e;
    int    asked    = 0;
    e.ctx.agentLink = [](ConvRef, const model::Message &) {
        Context::AgentLink a;
        a.offered = true;
        return a;
    };
    e.ctx.agentLinkAction = [&](ConvRef, Ts, Context::AgentLinkAction, const std::string &) {
        ++asked;
    };
    CHECK_FALSE(e.list->pressTool(MessageList::kAskAgent));
    e.tabIn();
    CHECK(e.list->pressTool(MessageList::kAskAgent));
    CHECK(asked == 1);
    e.win->setFocus(nullptr); // Tab went on
    pump();
    REQUIRE(!e.toolbar()->visible());
    CHECK_FALSE(e.list->pressTool(MessageList::kAskAgent));
    CHECK(asked == 1);
}

TEST("actions: the toolbar's bookmark follows the menu's Save for later") {
    KeyEnv   e;
    const Ts ts = e.nth(1);
    e.move(e.on(ts));
    REQUIRE(e.toolbar()->visible());
    CHECK(findByTooltip(e.toolbar(), "Save for later") != nullptr);
    e.list->runMenuAction(ts, MessageList::kSave);
    pump();
    CHECK(findByTooltip(e.toolbar(), "Remove from saved") != nullptr);
    e.list->runMenuAction(ts, MessageList::kUnsave);
    pump();
    CHECK(findByTooltip(e.toolbar(), "Save for later") != nullptr);
}

TEST("actions: moving the mouse takes over from the keys, on the row it was resting on too") {
    KeyEnv           e;
    const Ts         rest = e.nth(1);
    const ui::PointF at   = e.on(rest);
    e.move(at);
    e.tabIn();
    e.press(plat::Key::Up);
    REQUIRE(e.chosen() != rest);
    e.move({e.on(rest).x + 1, e.on(rest).y});
    CHECK(e.chosen() == rest);
    // Back over the very point it was at when a key chose.
    e.press(plat::Key::Up);
    const Ts keyed = e.chosen();
    REQUIRE(keyed != rest);
    const ui::PointF was = e.win->pointerPos();
    e.move(e.on(keyed));
    CHECK(e.chosen() == keyed);
    e.move(was);
    CHECK(e.chosen() == rest);
}

TEST("actions: the mouse in the menu of the message the keys chose keeps it chosen") {
    KeyEnv e;
    e.move(e.on(e.nth(1)));
    e.tabIn();
    e.press(plat::Key::Up);
    const Ts ts = e.chosen();
    e.press(plat::Key::F10, plat::ModShift);
    REQUIRE(e.win->topPopup() != nullptr);
    CHECK(e.toolbar()->visible()); // which message it is for
    const ui::RectF m = e.win->topPopup()->windowRect();
    e.move({m.x + m.w / 2, m.y + m.h / 2});
    CHECK(e.chosen() == ts);
    e.press(plat::Key::Escape);
    CHECK(e.win->topPopup() == nullptr);
    CHECK(e.chosen() == ts);
    CHECK(e.toolbar()->visible());
}

TEST("actions: only Tab into the list chooses its last message") {
    KeyEnv e;
    e.tabIn();
    e.press(plat::Key::Escape); // no choice, the ring still there
    REQUIRE(e.chosen() == 0);
    ui::Popup *p = e.win->showPopup(std::make_unique<ui::Popup>());
    e.win->closePopup(p);
    CHECK(e.chosen() == 0);
    plat::Event ev; // back to the window from another
    ev.type = plat::EventType::FocusOut;
    e.win->handle(ev);
    ev.type = plat::EventType::FocusIn;
    e.win->handle(ev);
    CHECK(e.chosen() == 0);
}

TEST("actions: Down scrolls through a message taller than the list, then goes on") {
    KeyEnv      e;
    std::string text = "line";
    for (int i = 0; i < 60; ++i)
        text += "\nline";
    model::Message tall = msg(0, model::tsSecs(e.nth(2)), text.c_str());
    tall.ts             = e.nth(2) + 1;
    e.store.addMessage(e.design, std::move(tall));
    pump();
    e.tabIn();
    e.press(plat::Key::Up);
    const Ts ts = e.nth(2);
    REQUIRE(e.chosen() == ts);
    const float h = e.list->list().height();
    REQUIRE(e.row(ts)->height() > h + 100);
    CHECK(std::fabs(e.row(ts)->frame().y) <= 1); // from its top
    e.press(plat::Key::Down);
    e.settle();
    CHECK(e.chosen() == ts);
    CHECK(e.row(ts)->frame().y < -20);
    for (int n = 0; n < 60 && e.chosen() == ts; ++n) {
        e.press(plat::Key::Down);
        if (e.chosen() == ts)
            e.settle();
        else
            CHECK(e.row(ts)->frame().bottom() <= h + 1);
    }
    CHECK(e.chosen() == e.nth(1));
}

TEST("actions: keys faster than the frames each move the choice") {
    KeyEnv e;
    e.tabIn();
    plat::Event ev;
    ev.type = plat::EventType::KeyDown;
    ev.key  = plat::Key::Up;
    for (int i = 0; i < 4; ++i)
        e.win->handle(ev);
    CHECK(e.chosen() == e.nth(5));
}

TEST("actions: the chosen message scrolled out of view has no toolbar and takes no keys") {
    KeyEnv e;
    e.tabIn();
    const ui::RectF view = e.list->list().windowRect();
    for (int i = 0; i < 60; ++i) { // up and down past it by the pixel
        e.list->list().scrollBy(i < 30 ? -30.f : 30.f);
        pump();
        const MessageRow *row   = e.list->toolbarRow();
        const ui::RectF   r     = row ? row->windowRect() : ui::RectF{};
        const bool        shown = row && r.y < view.bottom() && r.bottom() > view.y;
        CHECK(e.toolbar()->visible() == shown);
        if (row && row->ts() != e.nth(1))
            CHECK(row->ts() == e.nth(1));
    }
    e.press(plat::Key::Home);
    pump(10);
    const size_t before = e.threads.size();
    e.press(plat::Key::Enter);
    CHECK(e.threads.size() == before);
}

TEST("actions: the toolbar of a message the keys chose goes with the focus, and comes back") {
    KeyEnv    e;
    ui::View *other = e.win->root().add<ui::View>();
    other->setFocusable(true);
    e.tabIn();
    e.press(plat::Key::Up);
    const Ts ts = e.chosen();
    REQUIRE(e.toolbar()->visible());
    e.win->setFocus(other, true);
    pump();
    CHECK_FALSE(e.toolbar()->visible());
    e.tabIn();
    CHECK(e.chosen() == ts);
    CHECK(e.toolbar()->visible());
}

// The wash under a pointer at rest comes from the hover, not the toolbar,
// which scrolling hides.
TEST("actions: the hovered message stays washed when the wheel scrolls it") {
    KeyEnv e;
    Ts     tall = 0;
    for (size_t i = 1; !tall && e.nth(i); ++i)
        if (const ui::View *r = e.row(e.nth(i)); r && r->visible() && r->height() > 200)
            tall = e.nth(i);
    REQUIRE(tall != 0);
    e.list->list().scrollToItem(
        e.list->list().indexOf(e.row(tall)), ui::VirtualList::ItemAlign::Start, false
    );
    pump();
    const ui::RectF r = e.row(tall)->windowRect();
    e.move({r.x + r.w - 60, r.y + 120});
    REQUIRE(e.chosen() == tall);
    const auto wash = [&] {
        uint32_t c = 0;
        app().platform().testHooks()->readPixel(
            e.win->native(), int(r.x + r.w - 60), int(r.y + 120), &c
        );
        return c & 0xffffff;
    };
    const uint32_t hovered = wash();
    REQUIRE(hovered != (ui::color(ui::C::Surface) & 0xffffff));
    app().platform().testHooks()->injectScroll(e.win->native(), 0, 1);
    e.settle();
    CHECK(e.row(tall)->hovered());
    CHECK(wash() == hovered);
}

// The focus ring stays at the list's edges: scrolling must not carry it along.
TEST("actions: the focused list scrolls without smearing its ring") {
    KeyEnv     e;
    const auto grab = [&] {
        std::vector<uint32_t> px;
        for (int y = 0; y < 600; ++y)
            for (int x = 0; x < 780; x += 20) { // not the scrollbar
                uint32_t c = 0;
                app().platform().testHooks()->readPixel(e.win->native(), x, y, &c);
                px.push_back(c);
            }
        return px;
    };
    e.tabIn();
    for (plat::Key k : {plat::Key::Up, plat::Key::PageUp, plat::Key::Down}) {
        e.press(k);
        e.settle();
        const auto got = grab();
        e.win->damageAll();
        pump();
        CHECK(got == grab());
    }
}

TEST("actions: the file bar on hovered files; right click opens the message menu") {
    Env           e(true);
    const ConvRef general = e.conv("C0GENERAL");
    std::string   shared;
    e.ctx.forwardMessage = [&](ConvRef, Ts, const std::string &f) { shared = f; };
    e.list->showConversation(general);
    pump(10);
    Ts          csvTs = 0;
    std::string csv;
    for (const model::Message &m : e.store.conversation(general).messages)
        for (const model::File &f : m.files())
            if (!f.isImage())
                csvTs = m.ts, csv = f.path;
    REQUIRE(csvTs != 0);
    e.list->scrollToMessage(csvTs, false, false);
    pump(6);
    ui::View *row = e.row(csvTs);
    REQUIRE(row != nullptr);
    // The chip: the column's last child; hover it.
    ui::View                  *chip = nullptr;
    prim::Fn<void(ui::View *)> find = [&](ui::View *v) {
        for (size_t i = 0; i < v->childCount(); ++i) {
            if (v->child(i)->frame().h == 60 && v->child(i)->childCount() == 0)
                chip = v->child(i);
            find(v->child(i));
        }
    };
    find(row);
    REQUIRE(chip != nullptr);
    const ui::RectF c = chip->windowRect();
    auto           *h = app().platform().testHooks();
    h->injectPointerMove(e.win->native(), {c.x + 20, c.y + 30});
    pump(4);
    ui::View *dl = findByTooltip(e.win->root().child(0), "Download");
    REQUIRE(dl != nullptr);
    ui::View *bar = dl->parent();
    CHECK(bar->visible());
    CHECK(near(bar->frame().w, 140) && near(bar->frame().h, 40));
    CHECK(near(bar->windowRect().y, c.y - 20, 1));
    CHECK(near(bar->windowRect().x + 140, c.x + c.w - 1, 1));
    CHECK_STR(bar->child(1)->tooltip(), "Share");
    static_cast<ui::Clickable *>(bar->child(1))->activate();
    CHECK_STR(shared, csv); // "Forward this file"
    // Download, Share, Add reaction, More actions: the reaction comes from
    // the hovered file's message, like the message toolbar's.
    ui::View *react = findByTooltip(bar, "Add reaction");
    REQUIRE(react != nullptr);
    CHECK(react == bar->child(2));
    CHECK(react->visible());
    static_cast<ui::Clickable *>(react)->activate();
    pump(2);
    auto *ep = static_cast<screens::EmojiPicker *>(e.win->topPopup());
    REQUIRE(ep != nullptr);
    ep->pick("tada");
    pump(4);
    const model::Message *fileMsg = e.store.findMessage(general, csvTs);
    REQUIRE(fileMsg != nullptr);
    bool reacted = false;
    for (const model::Reaction &r : fileMsg->reactions)
        if (r.name == "tada")
            reacted = e.store.reactedByMe(r);
    CHECK(reacted);
    if (e.win->topPopup() == ep)
        ep->close();
    pump(2);
    h->injectButton(e.win->native(), plat::Button::Right, true);
    h->injectButton(e.win->native(), plat::Button::Right, false);
    pump(2);
    auto *menu = static_cast<ui::Menu *>(e.win->topPopup());
    REQUIRE(menu != nullptr);
    CHECK(menuLabels(menu->items()) == menuLabels(e.list->menuItems(csvTs)));
}

TEST("actions: the file bar reacts to an image thumbnail too") {
    Env           e(false);
    const int64_t t0 = sameDayStart(600);
    model::File   img;
    img.id           = "FIMG";
    img.name         = "mira.png";
    img.mime         = "image/png";
    img.path         = asset("avatars/mira.png");
    img.width        = 256;
    img.height       = 256;
    model::Message m = msg(0, t0, "look");
    m.extras().files.push_back(img);
    std::vector<model::Message> ms;
    ms.push_back(std::move(m));
    const ConvRef conv = addConv(e.store, std::move(ms));
    e.list->showConversation(conv);
    pump(10);
    const Ts  ts  = t0 * 1000000;
    ui::View *row = e.row(ts);
    REQUIRE(row != nullptr);
    // The thumbnail: the image leaf (256 px), not the 36-px avatar.
    ui::View                  *thumb = nullptr;
    prim::Fn<void(ui::View *)> find  = [&](ui::View *v) {
        for (size_t i = 0; i < v->childCount(); ++i) {
            ui::View *c = v->child(i);
            if (c->childCount() == 0 && c->frame().h > 100)
                thumb = c;
            find(c);
        }
    };
    find(row);
    REQUIRE(thumb != nullptr);
    auto           *h = app().platform().testHooks();
    const ui::RectF t = thumb->windowRect();
    h->injectPointerMove(e.win->native(), {t.x + t.w / 2, t.y + t.h / 2});
    pump(4);
    ui::View *dl = findByTooltip(e.win->root().child(0), "Download");
    REQUIRE(dl != nullptr);
    ui::View *bar = dl->parent();
    REQUIRE(bar->visible());
    ui::View *react = findByTooltip(bar, "Add reaction");
    REQUIRE(react != nullptr);
    CHECK(react->visible());
    static_cast<ui::Clickable *>(react)->activate();
    pump(2);
    auto *ep = static_cast<screens::EmojiPicker *>(e.win->topPopup());
    REQUIRE(ep != nullptr);
    ep->pick("tada");
    pump(4);
    const model::Message *imgMsg = e.store.findMessage(conv, ts);
    REQUIRE(imgMsg != nullptr);
    bool reacted = false;
    for (const model::Reaction &r : imgMsg->reactions)
        if (r.name == "tada")
            reacted = e.store.reactedByMe(r);
    CHECK(reacted);
    if (e.win->topPopup() == ep)
        ep->close();
    pump(2);
}

TEST("actions: the file bar on a file narrower than it stays inside the list") {
    Env           e(false);
    const int64_t t0 = sameDayStart(600);
    model::File   img;
    img.id           = "FTINY";
    img.name         = "dot.png";
    img.mime         = "image/png";
    img.path         = asset("avatars/mira.png");
    img.width        = 16;
    img.height       = 16;
    model::Message m = msg(0, t0, "");
    m.extras().files.push_back(img);
    std::vector<model::Message> ms;
    ms.push_back(std::move(m));
    const ConvRef conv = addConv(e.store, std::move(ms));
    e.list->showConversation(conv);
    pump(10);
    ui::View *row = e.row(t0 * 1000000);
    REQUIRE(row != nullptr);
    // The 16-px image, far narrower than the bar.
    ui::View                  *thumb = nullptr;
    prim::Fn<void(ui::View *)> find  = [&](ui::View *v) {
        for (size_t i = 0; i < v->childCount(); ++i) {
            ui::View *c = v->child(i);
            if (c->childCount() == 0 && near(c->frame().w, 16) && near(c->frame().h, 16))
                thumb = c;
            find(c);
        }
    };
    find(row);
    REQUIRE(thumb != nullptr);
    auto           *h = app().platform().testHooks();
    const ui::RectF t = thumb->windowRect();
    h->injectPointerMove(e.win->native(), {t.x + t.w / 2, t.y + t.h / 2});
    pump(4);
    ui::View *dl = findByTooltip(e.win->root().child(0), "Download");
    REQUIRE(dl != nullptr);
    ui::View *bar = dl->parent();
    REQUIRE(bar->visible());
    // 12 px in from the list's left edge: every button on screen.
    const ui::RectF list = e.list->windowRect();
    CHECK(near(bar->windowRect().x, list.x + 12, 1));
    CHECK(dl->windowRect().x >= list.x);
    CHECK(bar->windowRect().x + bar->frame().w <= list.x + list.w);
}

TEST("actions: the file bar goes with its file: a message deleted under the pointer") {
    Env           e(false);
    const int64_t t0 = sameDayStart(600);
    model::File   img;
    img.id           = "FGONE";
    img.name         = "mira.png";
    img.mime         = "image/png";
    img.path         = asset("avatars/mira.png");
    img.width        = 256;
    img.height       = 256;
    model::Message m = msg(0, t0, "look");
    m.extras().files.push_back(img);
    std::vector<model::Message> ms;
    ms.push_back(std::move(m));
    ms.push_back(msg(0, t0 + 60, "and this"));
    const ConvRef conv = addConv(e.store, std::move(ms));
    e.list->showConversation(conv);
    pump(10);
    const Ts  ts  = t0 * 1000000;
    ui::View *row = e.row(ts);
    REQUIRE(row != nullptr);
    ui::View                  *thumb = nullptr;
    prim::Fn<void(ui::View *)> find  = [&](ui::View *v) {
        for (size_t i = 0; i < v->childCount(); ++i) {
            ui::View *c = v->child(i);
            if (c->childCount() == 0 && c->frame().h > 100)
                thumb = c;
            find(c);
        }
    };
    find(row);
    REQUIRE(thumb != nullptr);
    auto           *h = app().platform().testHooks();
    const ui::RectF t = thumb->windowRect();
    h->injectPointerMove(e.win->native(), {t.x + t.w / 2, t.y + t.h / 2});
    pump(4);
    ui::View *dl = findByTooltip(e.win->root().child(0), "Download");
    REQUIRE(dl != nullptr);
    ui::View *bar = dl->parent();
    REQUIRE(bar->visible());
    // Deleted (here or elsewhere) while the pointer rests on it: its row and
    // the picture go, and the bar with them; its buttons would act on a
    // message that is no longer there.
    REQUIRE(e.store.removeMessage(conv, ts));
    pump(4);
    CHECK_FALSE(bar->visible());
    // The pointer moving on finds nothing of it (no stale view to ask).
    h->injectPointerMove(e.win->native(), {t.x + t.w / 2, t.y + t.h / 2 + 40});
    pump(4);
    CHECK_FALSE(bar->visible());
    // Another conversation under a resting pointer: the same.
    e.list->showConversation(e.conv("C0GENERAL"));
    pump(4);
    CHECK_FALSE(bar->visible());
}

TEST("actions: the delete, move to thread and reminder dialogs and the CSV viewer") {
    Env           e(true);
    const ConvRef eng = e.conv("C0DESIGN"); // it has a thread
    e.list->showConversation(eng);
    pump(10);
    bool sent = false;
    e.backend.send(eng, "move me", 0, [&](bool ok, const std::string &) { sent = ok; });
    REQUIRE(until([&] { return sent; }));
    const Ts mine = sentTs(e.store, eng, "move me");
    // Delete: a dialog first, then the backend.
    e.list->runMenuAction(mine, MessageList::kDelete);
    auto *del = static_cast<ui::Dialog *>(e.win->topPopup());
    REQUIRE(del != nullptr);
    CHECK(e.store.findMessage(eng, mine) != nullptr);
    del->reject();
    pump(2);
    CHECK(e.store.findMessage(eng, mine) != nullptr);
    // Move to thread: the roots newest first, the text posted, the original gone.
    const auto roots = e.list->threadRoots(mine);
    REQUIRE(!roots.empty());
    CHECK_STR(movedMessageText(e.ctx, *e.store.findMessage(eng, mine), false), "move me");
    CHECK(
        movedMessageText(e.ctx, *e.store.findMessage(eng, mine), true)
            .rfind("_Moved from the channel \xC2\xB7 originally posted by ", 0) == 0
    );
    { // the files go along as links under the text (a link-less one is left out)
        model::Message withFiles = e.store.findMessage(eng, mine)->clone();
        model::File    a, b, c;
        a.name                   = "plan.pdf";
        a.permalink              = "https://x.slack.com/files/U1/F1/plan.pdf";
        b.permalink              = "https://x.slack.com/files/U1/F2";
        withFiles.extras().files = {a, b, c};
        CHECK_STR(
            movedMessageText(e.ctx, withFiles, false),
            "move me\n<https://x.slack.com/files/U1/F1/plan.pdf|plan.pdf>\n"
            "https://x.slack.com/files/U1/F2"
        );
        withFiles.text.clear();
        CHECK_STR(movedMessageText(e.ctx, withFiles, false).substr(0, 9), "<https://");
    }
    Ts opened        = 0;
    e.ctx.openThread = [&](ConvRef, Ts r) { opened = r; };
    e.list->runMenuAction(mine, MessageList::kMoveToThread);
    REQUIRE(e.win->topPopup() != nullptr);
    auto *hooks = app().platform().testHooks();
    hooks->injectKey(e.win->native(), plat::Key::Enter, true); // the first thread is preselected
    hooks->injectKey(e.win->native(), plat::Key::Enter, false);
    REQUIRE(until([&] { return e.store.findMessage(eng, mine) == nullptr; }));
    CHECK(opened == roots.front());
    bool found = false;
    for (const model::Message &r : *e.store.replies(eng, roots.front()))
        found |= r.text == "move me";
    CHECK(found);
    // Reminder: Save → a due time at least a minute ahead.
    const Ts any = e.store.conversation(eng).messages.front().ts;
    e.list->runMenuAction(any, MessageList::kRemindCustom);
    auto *rem = static_cast<ui::Dialog *>(e.win->topPopup());
    REQUIRE(rem != nullptr);
    rem->accept();
    pump(2);
    CHECK(e.store.reminderAt(eng, any) > base::nowSecs() + 3000);
    // CSV: parsing (quotes, the header row), then the viewer.
    const auto rows = parseCsv("a,\"b,c\",\"d\"\"e\"\r\n1,2,3\n\n");
    REQUIRE(rows.size() == 2);
    CHECK_STR(rows[0][1], "b,c");
    CHECK_STR(rows[0][2], "d\"e");
    CHECK(parseCsv("x;y;z\n")[0].size() == 3);
    // Past `keep`, rows are only counted, the same rows as a full parse.
    {
        const std::string big = "h1,h2\n\"q\n1\",2\n\n,\n3,4\n5,6";
        size_t            n   = 0;
        const auto        two = parseCsv(big, 2, &n);
        CHECK(n == parseCsv(big).size());
        CHECK(n == 5); // the "," line is a row of two empty cells
        REQUIRE(two.size() == 2);
        CHECK_STR(two[1][0], "q\n1");
    }
    ui::Popup *v = showTableViewer(*e.win, readCsvFile(asset("files/signups-week-37.csv")));
    REQUIRE(v != nullptr);
    pump(2);
    hooks->injectKey(e.win->native(), plat::Key::Escape, true);
    hooks->injectKey(e.win->native(), plat::Key::Escape, false);
    pump(2);
    CHECK(e.win->topPopup() == nullptr);
}

// ── Remote images ───────────────────────────────────────────────────────────

namespace {

// A fresh directory for one test's disk cache.
std::string tempDir(const char *name) {
    const char *t = std::getenv("TMPDIR");
    std::string d = file::join(
        t && *t ? t : "/tmp",
        std::string("msga-test-") + name + "-" + std::to_string(base::nowMicros()) + "-" +
            std::to_string(std::random_device()()) // distinct across parallel runs too
    );
    file::makeDirs(d);
    return d;
}

void wipe(const std::string &dir) {
    std::vector<file::DirEntry> all;
    if (file::listDir(dir, &all))
        for (const file::DirEntry &e : all)
            file::remove(file::join(dir, e.name));
    file::remove(dir);
}

// The network as RemoteImages sees it: https://<host>.test/<path under the test assets>
// served from there, answered on a later loop turn; page.html
// is Slack's sign-in page (HTML, status 200). Records every request.
struct FakeNet {
    std::vector<net::Request> asked;
    void                      install(RemoteImages &r) {
        r.setFetch([this](net::Request q, prim::Fn<void(net::Response)> done) {
            asked.push_back(q);
            net::Response     resp;
            const size_t      at  = q.url.find(".test/");
            const std::string rel = at == std::string::npos ? "" : q.url.substr(at + 6);
            resp.status           = 200;
            if (rel == "page.html")
                resp.body = "<!DOCTYPE html><html><body>Sign in</body></html>";
            else if (!file::readAll(asset(rel.c_str()), &resp.body))
                resp.status = 404;
            app().platform().post([done, resp] { done(resp); });
        });
    }
};

} // namespace

TEST("image: a streamed GIF whose file goes stops on its last frame and says so") {
    const std::string dir  = tempDir("gifgone");
    const std::string path = file::join(dir, "big.gif");
    REQUIRE(file::copy(asset("gifs/party-confetti.gif"), path));
    {
        Env e(false);
        e.images.setBudget(size_t(80) * 60 * 4 * 2 * 2); // too small for it all
        e.images.setPlayLarge(true);
        auto *img = e.win->root().add<CachedImage>(e.images, path, ImageCache::Shape::Square);
        img->setAnimated(true);
        img->style().size(80, 60).alignSelf(ui::Align::Start);
        pump();
        REQUIRE(until([&] { return img->stream() && img->stream()->shown() >= 2; }, 5000));
        file::remove(path);
        // Round again from the start, there's no file: it stops, and the label
        // is painted without anything else asking for a paint.
        CHECK(until([&] { return img->stream() && img->stream()->failed(); }, 10000));
        CHECK(until([&] { return img->stillNote() == "Couldn't play this GIF"; }));
    }
    wipe(dir);
}

TEST("image: URLs download once through RemoteImages, auth per URL, and stay on disk") {
    const std::string         dir = tempDir("img");
    const ImageCache::Request r{
        "https://files.img.test/avatars/mira.png", 64, 64, ImageCache::Shape::Circle
    };
    {
        RemoteImages remote(app().platform(), nullptr, dir);
        FakeNet      fake;
        fake.install(remote);
        remote.setAuth([](const std::string &url, std::vector<net::Header> &h) {
            if (url.find("://files.") != std::string::npos)
                h.push_back({"Authorization", "Bearer xoxc-test"});
        });
        ImageCache cache(app().platform());
        cache.setRemote(&remote);
        int w = 0, h = 0;
        CHECK_FALSE(cache.naturalSize(r.path, &w, &h)); // not downloaded yet
        CHECK(cache.get(r) == nullptr);
        CHECK(cache.pending() == 1);
        // The same picture at another size joins the download.
        const ImageCache::Request small{r.path, 24, 24};
        CHECK(cache.get(small) == nullptr);
        REQUIRE(until([&] { return cache.pending() == 0; }));
        REQUIRE(fake.asked.size() == 1);
        REQUIRE(fake.asked[0].headers.size() == 1);
        CHECK_STR(fake.asked[0].headers[0].value, "Bearer xoxc-test");
        ImageCache::Bitmap b = cache.get(r);
        REQUIRE(b != nullptr);
        CHECK(b->width() == 64 && b->height() == 64);
        CHECK(cache.get(small) != nullptr);
        CHECK_FALSE(remote.cachedPath(r.path).empty());
        CHECK(cache.naturalSize(r.path, &w, &h));
        CHECK(w > 0 && h > 0);
        CHECK(remote.diskBytes() > 0);
        // A public CDN picture goes without the token.
        const ImageCache::Request cdn{"https://cdn.img.test/avatars/jonas.png", 40, 40};
        cache.get(cdn);
        REQUIRE(until([&] { return cache.pending() == 0; }));
        REQUIRE(fake.asked.size() == 2);
        CHECK(fake.asked[1].headers.empty());
        CHECK(cache.get(cdn) != nullptr);
    }
    {
        // The next run decodes from disk without asking the network.
        RemoteImages remote(app().platform(), nullptr, dir);
        FakeNet      fake;
        fake.install(remote);
        ImageCache cache(app().platform());
        cache.setRemote(&remote);
        cache.get(r);
        REQUIRE(until([&] { return cache.pending() == 0; }));
        CHECK(cache.get(r) != nullptr);
        CHECK(fake.asked.empty());
    }
    wipe(dir);
}

TEST("image: an SVG URL (the \"Slack\" system user's avatar) downloads and renders") {
    const std::string dir = tempDir("imgsvg");
    {
        RemoteImages remote(app().platform(), nullptr, dir);
        FakeNet      fake;
        fake.install(remote);
        ImageCache cache(app().platform());
        cache.setRemote(&remote);
        const ImageCache::Request r{
            "https://cdn.img.test/svg/logo-orbit.svg", 36, 36, ImageCache::Shape::Square
        };
        cache.get(r);
        REQUIRE(until([&] { return cache.pending() == 0; }));
        CHECK_FALSE(cache.failed(r));
        CHECK_FALSE(remote.cachedPath(r.path).empty());
        ImageCache::Bitmap b = cache.get(r);
        REQUIRE(b != nullptr);
        CHECK(b->width() == 36 && b->height() == 36);
    }
    wipe(dir);
}

TEST("image: \"Copy full image\" of a Slack-hosted image copies the original, not the thumbnail") {
    const std::string dir = tempDir("imgcopy");
    {
        RemoteImages remote(app().platform(), nullptr, dir);
        FakeNet      fake;
        fake.install(remote);
        Env e(true);
        e.ctx.remote         = &remote;
        const ConvRef design = e.conv("C0DESIGN");
        Ts            ts     = 0;
        std::string   local, thumb, url;
        for (model::Message &m : e.store.conversation(design).messages)
            for (model::File &f : m.extras().files)
                if (f.isImage() && !ts) {
                    ts     = m.ts;
                    local  = f.path;
                    // Slack: path is a thumbnail, original the full image.
                    f.path = thumb = "https://files.img.test/thumbs/never-copied.png";
                    f.original     = url =
                        "https://files.img.test/" + local.substr(std::strlen(MSGA_TEST_ASSETS) + 1);
                }
        REQUIRE(ts != 0);
        e.list->showConversation(design);
        pump(10);
        std::string png;
        REQUIRE(file::readAll(local, &png));
        app().platform().setClipboardText("before");
        // Not on disk yet: the backend downloads the original to a temporary
        // file, read off the UI thread and removed; the cog runs meanwhile.
        e.list->runMenuAction(ts, MessageList::kCopyImage, thumb);
        REQUIRE(model::jobs().count() == 1);
        REQUIRE(until([&] { return model::jobs().count() == 0; }));
        pump(2);
        CHECK(clipboard("image/png") == png);
        REQUIRE(e.backend.asked.size() == 1);
        CHECK_STR(e.backend.asked[0].url, url);
        CHECK_FALSE(file::exists(e.backend.asked[0].to));
        CHECK_FALSE(file::exists(std::string(file::dirName(e.backend.asked[0].to))));
        // In the image cache already (the viewer fetched it): no download.
        bool cached = false;
        remote.fetch(url, [&](const std::string &p) { cached = !p.empty(); });
        REQUIRE(until([&] { return cached; }));
        app().platform().setClipboardText("before");
        e.list->runMenuAction(ts, MessageList::kCopyImage, thumb);
        REQUIRE(until([&] { return model::jobs().count() == 0; }));
        pump(2);
        CHECK(clipboard("image/png") == png);
        CHECK(e.backend.asked.size() == 1);
        // A failed download: the job ends, the clipboard is left alone.
        for (model::Message &m : e.store.conversation(design).messages)
            for (model::File &f : m.extras().files)
                if (f.path == thumb)
                    f.original = "https://files.img.test/missing.png";
        app().platform().setClipboardText("before");
        e.list->runMenuAction(ts, MessageList::kCopyImage, thumb);
        REQUIRE(until([&] { return model::jobs().count() == 0; }));
        pump(2);
        CHECK_STR(clipboard(), "before");
        CHECK_FALSE(file::exists(e.backend.asked.back().to));
    }
    wipe(dir);
}

TEST("actions: the file bar's Download saves the original where asked, a job until written") {
    const std::string dir = tempDir("download");
    {
        Env           e(true);
        const ConvRef general = e.conv("C0GENERAL");
        Ts            ts      = 0;
        std::string   path;
        for (model::Message &m : e.store.conversation(general).messages)
            for (model::File &f : m.extras().files)
                if (f.name == "signups-week-37.csv") {
                    ts     = m.ts;
                    f.path = path = "https://files.csv.test/transcodes/signups.bin";
                    f.original    = "https://files.csv.test/files/signups-week-37.csv";
                }
        REQUIRE(ts != 0);
        e.list->showConversation(general);
        pump(10);
        auto             *hooks = app().platform().testHooks();
        const std::string to    = file::join(dir, "saved.csv");
        screens::setDownloadsFolder(dir); // Settings → Storage → Downloads
        REQUIRE(hooks->fileDialogRespond({to}));
        e.list->downloadFile(ts, path);
        REQUIRE(until([&] { return model::jobs().count() == 1; }));
        CHECK_STR(model::jobs().descriptions()[0], "Downloading signups-week-37.csv");
        plat::FileDialogDesc d;
        REQUIRE(hooks->lastFileDialog(&d));
        CHECK_STR(d.suggestedName, "signups-week-37.csv");
        CHECK_STR(d.initialDir, dir); // the downloads folder, not home (issue #239)
        REQUIRE(until([&] { return model::jobs().count() == 0; }));
        REQUIRE(e.backend.asked.size() == 1);
        CHECK_STR(e.backend.asked[0].url, "https://files.csv.test/files/signups-week-37.csv");
        std::string want, got;
        REQUIRE(file::readAll(asset("files/signups-week-37.csv"), &want));
        REQUIRE(file::readAll(to, &got));
        CHECK(got == want);
        // Cancelled: no job, no download.
        REQUIRE(hooks->fileDialogRespond({}));
        e.list->downloadFile(ts, path);
        pump(6);
        CHECK(model::jobs().count() == 0);
        CHECK(e.backend.asked.size() == 1);
        screens::setDownloadsFolder({});
    }
    wipe(dir);
}

TEST("image: failed downloads are not kept, cool down, and end with a sign-in") {
    const std::string dir = tempDir("imgfail");
    {
        RemoteImages remote(app().platform(), nullptr, dir);
        FakeNet      fake;
        fake.install(remote);
        ImageCache cache(app().platform());
        cache.setRemote(&remote);
        // Slack's sign-in page instead of the file (no auth yet).
        const ImageCache::Request page{"https://files.img.test/page.html", 20, 20};
        cache.get(page);
        REQUIRE(until([&] { return cache.pending() == 0; }));
        CHECK(cache.failed(page));
        CHECK(remote.cachedPath(page.path).empty()); // never cached
        CHECK(remote.failedRecently(page.path));
        // Repaints ask again: no new request while it cools down.
        for (int i = 0; i < 3; ++i) {
            CHECK(cache.get(page) == nullptr);
            pump(2);
        }
        CHECK(fake.asked.size() == 1);
        // A 404: the same.
        const ImageCache::Request gone{"https://files.img.test/nope.png", 20, 20};
        cache.get(gone);
        REQUIRE(until([&] { return cache.pending() == 0; }));
        CHECK(cache.failed(gone));
        CHECK(fake.asked.size() == 2);
        bool        called = false;
        std::string got    = "x";
        remote.fetch(gone.path, [&](const std::string &p) {
            called = true;
            got    = p;
        });
        CHECK_FALSE(called); // never inside the call
        REQUIRE(until([&] { return called; }));
        CHECK(got.empty());
        CHECK(fake.asked.size() == 2);
        // Signing in forgets the failures: the next paint asks again.
        remote.setAuth([](const std::string &, std::vector<net::Header> &h) {
            h.push_back({"Authorization", "Bearer xoxc-test"});
        });
        CHECK_FALSE(remote.failedRecently(page.path));
        CHECK(cache.get(page) == nullptr);
        REQUIRE(until([&] { return cache.pending() == 0; }));
        CHECK(fake.asked.size() == 3);
        CHECK_STR(fake.asked[2].headers[0].value, "Bearer xoxc-test");
    }
    {
        // Without RemoteImages (signed out, tests) a URL just fails.
        ImageCache                cache(app().platform());
        const ImageCache::Request r{"https://x.test/a.png", 10, 10};
        CHECK(cache.get(r) == nullptr);
        REQUIRE(until([&] { return cache.pending() == 0; }));
        CHECK(cache.failed(r));
    }
    wipe(dir);
}

TEST("image: the disk cache stays under its limit, least recently used first") {
    const std::string dir = tempDir("imgsweep");
    const std::string blob(400 * 1024, 'x');
    const char *const names[] = {"old", "mid", "new"};
    for (int i = 0; i < 3; ++i) {
        const std::string p = file::join(dir, names[i]);
        REQUIRE(file::writeAtomic(p, blob));
#ifndef _WIN32
        // Hours apart, oldest first ("used" = mtime).
        struct timespec ts[2];
        ts[0].tv_sec = ts[1].tv_sec = time(nullptr) - (3 - i) * 3600;
        ts[0].tv_nsec = ts[1].tv_nsec = 0;
        utimensat(AT_FDCWD, p.c_str(), ts, 0);
#endif
    }
    RemoteImages remote(app().platform(), nullptr, dir);
    bool         swept = false;
    remote.setLimitMb(1); // 1.2 MB → the oldest goes
    remote.sweepNow([&] { swept = true; });
    REQUIRE(until([&] { return swept; }));
#ifndef _WIN32
    CHECK_FALSE(file::exists(file::join(dir, "old")));
    CHECK(file::exists(file::join(dir, "mid")));
#endif
    CHECK(file::exists(file::join(dir, "new")));
    CHECK(remote.diskBytes() == int64_t(blob.size()) * 2);
    // Settings → Clear cache.
    remote.clear();
    REQUIRE(until([&] { return remote.diskBytes() == 0; }));
    std::vector<file::DirEntry> left;
    REQUIRE(until([&] { return file::listDir(dir, &left) && left.empty(); }));
    wipe(dir);
}

TEST("image: the limit covers the audio and file downloads and counts the workspaces' data") {
    // The cache sweep: everything counts, only blobs go, oldest first.
    const std::string root = tempDir("cachesweep");
    const std::string blob(400 * 1024, 'x');
    const std::string images = file::join(root, "images"), audio = file::join(root, "audio"),
                      files = file::join(root, "files"), kept = file::join(root, "workspaces");
    const std::string paths[] = {
        file::join(audio, "a.m4a"),         // oldest
        file::join(images, "i"),            // then this
        file::join(files, "f.html"),        // newest blob
        file::join(kept, "slack_T1/m.json") // never evicted, however old
    };
    for (int i = 0; i < 4; ++i) {
        REQUIRE(file::makeDirs(std::string(file::dirName(paths[i]))));
        REQUIRE(file::writeAtomic(paths[i], blob));
#ifndef _WIN32
        struct timespec ts[2];
        ts[0].tv_sec = ts[1].tv_sec = time(nullptr) - (i == 3 ? 9 : 3 - i) * 3600;
        ts[0].tv_nsec = ts[1].tv_nsec = 0;
        utimensat(AT_FDCWD, paths[i].c_str(), ts, 0);
#endif
    }
    RemoteImages remote(app().platform(), nullptr, images);
    remote.coverDirs({audio, files}, {kept});
    bool swept = false;
    remote.setLimitMb(1); // 1.6 MB with the kept 400 KB → two blobs go
    remote.sweepNow([&] { swept = true; });
    REQUIRE(until([&] { return swept; }));
#ifndef _WIN32
    CHECK_FALSE(file::exists(paths[0]));
    CHECK_FALSE(file::exists(paths[1]));
#endif
    CHECK(file::exists(paths[2]));
    CHECK(file::exists(paths[3]));
    CHECK(remote.diskBytes() == int64_t(blob.size())); // blobs only

    // A download into a covered folder counts at once.
    const std::string more = file::join(audio, "b.m4a");
    REQUIRE(file::writeAtomic(more, blob));
    remote.noteWritten(more);
    REQUIRE(until([&] { return remote.diskBytes() == int64_t(blob.size()) * 2; }));

    // Settings → Clear cache: every blob, the kept data left to its owner.
    remote.clear();
    REQUIRE(until([&] { return remote.diskBytes() == 0 && !file::exists(paths[2]); }));
    CHECK_FALSE(file::exists(more));
    CHECK(file::exists(paths[3]));
    file::remove(paths[3]);
    file::remove(file::dirName(paths[3]));
    for (const std::string &d : {images, audio, files, kept})
        wipe(d);
    wipe(root);
}

TEST("image: a real download through net::Client from a local http.server") {
    const std::string py = base::findExecutable("python3");
    if (py.empty()) {
        std::fprintf(stderr, "  no python3: skipped\n");
        return;
    }
    const int port = net::freeLoopbackPort();
    REQUIRE(port > 0);
    // http.server's own server (python3 -m http.server) looks up its host's
    // name first, which can hang on macOS's mDNS for good: a plain
    // TCPServer with the same handler doesn't.
    struct Server : base::Process {
        ~Server() { kill(true); } // however the case ends
    } server;
    REQUIRE(server.start(
        py,
        {"-c",
         "import functools, http.server, socketserver, sys\n"
         "h = functools.partial(http.server.SimpleHTTPRequestHandler, directory=sys.argv[2])\n"
         "socketserver.TCPServer(('127.0.0.1', int(sys.argv[1])), h).serve_forever()\n",
         std::to_string(port),
         asset("avatars")}
    ));
    const std::string dir = tempDir("imghttp");
    {
        net::Client       client(app().platform());
        const std::string url       = "http://127.0.0.1:" + std::to_string(port) + "/mira.png";
        // The server takes a moment to listen: ask until it answers.
        bool              listening = false, asking = false;
        REQUIRE(until(
            [&] {
                if (!asking) {
                    asking = true;
                    net::Request q;
                    q.url = url;
                    client.send(std::move(q), [&](net::Response a) {
                        listening = a.status == 200;
                        asking    = false;
                    });
                }
                return listening;
            },
            30000
        ));
        RemoteImages remote(app().platform(), &client, dir);
        ImageCache   cache(app().platform());
        cache.setRemote(&remote);
        const ImageCache::Request r{url, 48, 48};
        // A failure meanwhile is forgotten (setAuth) and asked again.
        const bool                ok = until(
            [&] {
                if (cache.get(r))
                    return true;
                if (cache.failed(r))
                    remote.setAuth({});
                return false;
            },
            10000
        );
        CHECK(ok);
        CHECK_FALSE(remote.cachedPath(r.path).empty());
        CHECK(remote.pending() == 0);
    }
    wipe(dir);
}

// ── Loading and empty states ────────────────────────────────────────────────

namespace {

// A backend whose history and thread pages arrive when the test says so.
struct HoldBackend final : fake::FakeBackend {
    using FakeBackend::FakeBackend;
    std::vector<Done> history, threads;
    void              loadHistory(model::ConvRef, model::Ts, Done d) override {
        history.push_back(std::move(d));
    }
    void loadThread(model::ConvRef, model::Ts, Done d) override { threads.push_back(std::move(d)); }
};

struct HoldEnv {
    model::Store                store;
    HoldBackend                 backend{store, app().platform()};
    ImageCache                  images{app().platform()};
    Context                     ctx{app(), store, backend, images};
    std::unique_ptr<ui::Window> win;
    MessageList                *list = nullptr;
    UserRef                     mira = model::kNoUser;
    HoldEnv() {
        plat::WindowDesc d;
        d.size = {800, 600};
        win    = std::make_unique<ui::Window>(d);
        list   = win->root().add<MessageList>(ctx);
        model::User u;
        u.id          = "U2";
        u.displayName = "Mira";
        mira          = store.addUser(u);
        pump();
    }
    ~HoldEnv() { win.reset(); }
    ConvRef conv(const char *id) {
        model::Conversation c;
        c.id   = id;
        c.name = id;
        return store.addConversation(std::move(c)); // hasMoreBefore: never loaded
    }
};

} // namespace

TEST("loading: the ring and its hints until the first page, then No messages yet") {
    using State = MessageList::State;
    HoldEnv       e;
    const ConvRef c = e.conv("C1");
    e.list->showConversation(c);
    CHECK(e.list->state() == State::Loading);
    CHECK(e.list->stateText().empty()); // no hint in the first second
    REQUIRE(until([&] { return !e.backend.history.empty(); }));
    REQUIRE(until([&] { return !e.list->stateText().empty(); }, 2500));
    CHECK_STR(e.list->stateText(), "Loading your stuff...");
    // The page is in, and empty.
    e.store.updateConversation(c, [](model::Conversation &x) { x.hasMoreBefore = false; });
    e.backend.history.front()(true, {});
    pump();
    CHECK(e.list->state() == State::Empty);
    CHECK_STR(e.list->stateText(), "No messages yet");
    // A message: nothing in its way.
    e.store.addMessage(c, msg(e.mira, 1000, "first"));
    pump();
    CHECK(e.list->state() == State::None);
    CHECK(e.list->items().size() == 2); // the day, the message
    // The workspace's first load (no conversation open): the ring as well.
    e.list->clear();
    CHECK(e.list->state() == State::None);
    e.list->setWaiting(true);
    CHECK(e.list->state() == State::Loading);
    e.list->setWaiting(false);
    CHECK(e.list->state() == State::None);
}

TEST("loading: reopening a channel keeps its new jump when the old request finishes") {
    HoldEnv       e;
    const ConvRef first  = e.conv("C1");
    const ConvRef other  = e.conv("C2");
    const Ts      target = 5000 * 1000000LL;
    e.list->showConversation(first);
    REQUIRE(until([&] { return e.backend.history.size() == 1; }));
    e.list->showConversation(other);
    REQUIRE(until([&] { return e.backend.history.size() == 2; }));
    e.list->showConversation(first);
    bool missing = false;
    e.list->jumpTo(target, [&] { missing = true; });
    REQUIRE(until([&] { return e.backend.history.size() == 3; }));

    e.backend.history[0](true, {});
    e.backend.history[1](true, {});
    CHECK_FALSE(missing);
    e.store.addMessage(first, msg(e.mira, 5000, "The selected message"));
    e.store.updateConversation(first, [](model::Conversation &c) { c.hasMoreBefore = false; });
    e.backend.history[2](true, {});
    REQUIRE(until([&] { return e.list->flashing(target); }));
    CHECK_FALSE(missing);
}

TEST("loading: a thread shows the ring, not its root, until the replies are in") {
    using State = MessageList::State;
    HoldEnv        e;
    const ConvRef  c                   = e.conv("C2");
    model::Message root                = msg(e.mira, 2000, "root");
    root.replyCount                    = 1;
    const Ts                    rootTs = root.ts;
    std::vector<model::Message> page;
    page.push_back(std::move(root));
    e.store.addPage(c, std::move(page));
    e.list->showThread(c, rootTs);
    CHECK(e.list->items().empty());
    CHECK(e.list->state() == State::Loading);
    REQUIRE(e.backend.threads.size() == 1);
    model::Message reply = msg(e.mira, 2100, "reply");
    reply.threadTs       = rootTs;
    std::vector<model::Message> replies;
    replies.push_back(std::move(reply));
    e.store.addPage(c, std::move(replies));
    pump();
    CHECK(e.list->items().empty()); // still the page's to deliver
    e.backend.threads.front()(true, {});
    pump();
    CHECK(e.list->state() == State::None);
    size_t messages = 0;
    for (const auto &it : e.list->items())
        messages += it.kind == Kind::Message;
    CHECK(messages == 2);
}

TEST("loading: a thread whose root is older than the loaded history loads and shows it") {
    using State = MessageList::State;
    HoldEnv                     e;
    const ConvRef               c = e.conv("C2");
    std::vector<model::Message> history;
    history.push_back(msg(e.mira, 5000, "recent"));
    e.store.addPage(c, std::move(history));
    // A reply in an old thread: the replies are held, the root is not.
    const Ts       rootTs = msg(e.mira, 2000, "").ts;
    model::Message reply  = msg(e.mira, 2100, "reply");
    reply.threadTs        = rootTs;
    std::vector<model::Message> replies;
    replies.push_back(std::move(reply));
    e.store.addPage(c, std::move(replies));
    e.list->showThread(c, rootTs);
    CHECK(e.list->state() == State::Loading); // not "No messages yet"
    REQUIRE(e.backend.threads.size() == 1);
    model::Message root = msg(e.mira, 2000, "old root");
    root.replyCount     = 1;
    e.store.setThreadRoot(c, std::move(root));
    e.backend.threads.front()(true, {});
    pump();
    CHECK(e.list->state() == State::None);
    size_t messages = 0;
    for (const auto &it : e.list->items())
        messages += it.kind == Kind::Message;
    CHECK(messages == 2);
    // Reopening refreshes the replies while leaving the cached thread visible.
    e.list->showThread(c, rootTs);
    CHECK(e.backend.threads.size() == 2);
    CHECK(e.list->state() == State::None);
}

// ── Summarize down (the job and its dialog) ─────────────────────────────────

namespace {

// The first view (depth first) whose accessible name contains `needle`.
ui::View *findNamed(ui::View *v, std::string_view needle) {
    if (v->accessibleName().find(needle) != std::string::npos)
        return v;
    for (size_t i = 0; i < v->childCount(); ++i)
        if (ui::View *f = findNamed(v->child(i), needle))
            return f;
    return nullptr;
}

Ts firstTs(const model::Store &st, ConvRef c, std::string_view text) {
    for (const model::Message &m : st.conversation(c).messages)
        if (m.text.find(text) != std::string::npos)
            return m.ts;
    return 0;
}

} // namespace

TEST("actions: Summarize down without an AI provider says so and links to the settings") {
    Env          e(true);
    llm::Service ai(app().platform());
    int          opened  = 0;
    e.ctx.window         = e.win.get();
    e.ctx.openAiSettings = [&] { ++opened; };
    const ConvRef eng    = e.conv("C0ENG");
    e.list->showConversation(eng);
    pump(10);
    const Ts ts = firstTs(e.store, eng, "search index");
    REQUIRE(ts != 0);
    // Not wired (no Context::ai): shown, disabled.
    const auto isSummary = [](const ui::MenuItem &item) {
        return item.id == MessageList::kSummarize;
    };
    const auto disabledItems = e.list->menuItems(ts);
    const auto disabled      = std::find_if(disabledItems.begin(), disabledItems.end(), isSummary);
    REQUIRE(disabled != disabledItems.end());
    CHECK_FALSE(disabled->enabled);
    e.ctx.ai           = &ai;
    const auto items   = e.list->menuItems(ts);
    const auto summary = std::find_if(items.begin(), items.end(), isSummary);
    REQUIRE(summary != items.end());
    CHECK_STR(summary->label, "Summarize down");
    CHECK(summary->icon == uint16_t(gfx::Icon::Sparkles));
    CHECK(summary->enabled); // always offered; the notice explains
    e.list->runMenuAction(ts, MessageList::kSummarize);
    CHECK(model::jobs().count() == 0); // fails fast: no job, no fetches
    ui::Popup *dlg = e.win->topPopup();
    REQUIRE(dlg != nullptr);
    CHECK(findNamed(dlg, "Discussion summary") != nullptr);
    CHECK(
        findNamed(
            dlg,
            "Summaries need an AI provider. Connect one in Settings \xE2\x86\x92 AI assistance."
        ) != nullptr
    );
    auto *open = static_cast<ui::Button *>(findNamed(dlg, "Open settings"));
    REQUIRE(open != nullptr);
    open->onClick();
    pump(4);
    CHECK(opened == 1);
    CHECK(e.win->topPopup() == nullptr);
}

TEST(
    "actions: Summarize down fetches the span's threads in the background, then shows the report"
) {
    const std::string &base = fakellm::server();
    if (base.empty()) {
        std::printf("skip: no python3 for the fake AI provider\n");
        return;
    }
    fakellm::ctl(app().platform(), "POST", "/_ctl/reset");
    Env          e(true);
    llm::Service ai(app().platform());
    ai.setProviders(
        {llm::fromSettings("anthropic", "Anthropic", "", "", "", ""),
         llm::fromSettings("custom-1", "Fake", base + "/v1", "", "fake-large", "")},
        "anthropic" // not connected: the custom server answers
    );
    ai.setLanguage("ja");
    e.ctx.ai             = &ai;
    e.ctx.window         = e.win.get();
    const ConvRef design = e.conv("C0DESIGN");
    e.list->showConversation(design);
    pump(10);
    const Ts from = firstTs(e.store, design, "Palette v3 is out");
    REQUIRE(from != 0);
    e.list->runMenuAction(from, MessageList::kSummarize);
    // Nothing blocks: the job runs, the report comes later.
    REQUIRE(model::jobs().count() == 1);
    CHECK_STR(model::jobs().descriptions()[0], "Summarizing discussion\xE2\x80\xA6");
    CHECK(e.win->topPopup() == nullptr);
    REQUIRE(until([&] { return e.win->topPopup() != nullptr; }, 10000));
    CHECK(model::jobs().count() == 0);
    ui::Popup *dlg = e.win->topPopup();
    CHECK(findNamed(dlg, "Discussion summary") != nullptr);
    CHECK(findNamed(dlg, "ship on Friday") != nullptr); // the Markdown, rendered

    // One request, to the custom server's light model (its own), with the
    // transcript: the span's messages, each thread's replies under its root.
    json::Document log;
    REQUIRE(log.parse(fakellm::ctl(app().platform(), "GET", "/_ctl/log").body, nullptr));
    REQUIRE(log.root().size() == 1);
    CHECK_STR(log.root()[0]["path"].str(), "/v1/chat/completions");
    json::Document body;
    REQUIRE(body.parse(std::string(log.root()[0]["body"].str()), nullptr));
    CHECK_STR(body.root()["model"].str(), "fake-large");
    CHECK(body.root()["max_tokens"].integer() == 512);
    const std::string_view system = body.root()["messages"][0]["content"].str();
    CHECK(system.find("Write in Japanese only") != std::string_view::npos);
    const std::string_view user  = body.root()["messages"][1]["content"].str();
    const size_t           root  = user.find("Mira Okafor: Palette v3 is out");
    const size_t           reply = user.find("    \xE2\x86\xB3 Priya Natarajan: Contrast on");
    const size_t           next  = user.find("Reminder for tomorrow's crit");
    CHECK(root != std::string_view::npos);
    CHECK(reply != std::string_view::npos && reply > root && reply < next);
    CHECK(user.find("\xE2\x86\xB3 Lena") != std::string_view::npos);    // Proposal B's thread too
    CHECK(user.find("Heads up: I'm moving") == std::string_view::npos); // another channel

    // Copy: the Markdown on the clipboard, "Copied" for a moment.
    auto *copy = static_cast<ui::Button *>(findNamed(dlg, "Copy"));
    REQUIRE(copy != nullptr);
    copy->onClick();
    CHECK_STR(copy->label(), "Copied");
    CHECK_STR(clipboard(), "The team agreed to **ship on Friday**.");
    REQUIRE(until([&] { return copy->label() == "Copy"; }, 3000));
    static_cast<ui::Dialog *>(dlg)->reject();
    pump(4);
}

TEST("actions: Summarize down in a thread, and when the provider fails") {
    const std::string &base = fakellm::server();
    if (base.empty()) {
        std::printf("skip: no python3 for the fake AI provider\n");
        return;
    }
    fakellm::ctl(app().platform(), "POST", "/_ctl/reset");
    fakellm::script(
        app().platform(),
        "/v1/messages",
        R"([{"__status":529,"error":{"type":"overloaded_error","message":"Overloaded"}}])"
    );
    Env           e(true);
    llm::Service  ai(app().platform());
    llm::Provider a = llm::fromSettings("anthropic", "Anthropic", "", "sk-test", "", "");
    a.baseUrl       = base; // the native wire, at the fake
    ai.setProviders({a}, "anthropic");
    e.ctx.ai             = &ai;
    e.ctx.window         = e.win.get();
    const ConvRef design = e.conv("C0DESIGN");
    const Ts      root   = firstTs(e.store, design, "Proposal B");
    REQUIRE(root != 0);
    e.list->showThread(design, root);
    REQUIRE(until([&] { return e.list->items().size() > 3; }));
    e.list->runMenuAction(root, MessageList::kSummarize);
    REQUIRE(until([&] { return e.win->topPopup() != nullptr; }, 10000));
    ui::Popup *dlg = e.win->topPopup();
    CHECK(findNamed(dlg, "Couldn't summarize: Overloaded") != nullptr);
    CHECK(findNamed(dlg, "Copy") == nullptr); // a notice: no buttons
    CHECK(model::jobs().count() == 0);

    json::Document log;
    REQUIRE(log.parse(fakellm::ctl(app().platform(), "GET", "/_ctl/log").body, nullptr));
    REQUIRE(log.root().size() == 1);
    CHECK_STR(log.root()[0]["headers"]["x-api-key"].str(), "sk-test");
    json::Document body;
    REQUIRE(body.parse(std::string(log.root()[0]["body"].str()), nullptr));
    CHECK_STR(body.root()["model"].str(), "claude-haiku-4-5"); // the light model
    // A thread's span is its messages as they are: no reply markers.
    const std::string_view user = body.root()["messages"][0]["content"].str();
    CHECK(user.find("Proposal B for onboarding") != std::string_view::npos);
    CHECK(user.find("Skip for now") != std::string_view::npos);
    CHECK(user.find("\n    \xE2\x86\xB3 ") == std::string_view::npos);
}

// ── Selection, opening position, blocks, cards, inline threads ─────────────

namespace {

ui::View *findLeaf(ui::View *v, std::string_view needle) {
    if (v->accessibleName().find(needle) != std::string::npos && v->childCount() == 0)
        return v;
    for (size_t i = 0; i < v->childCount(); ++i)
        if (ui::View *f = findLeaf(v->child(i), needle))
            return f;
    return nullptr;
}

// $MSGA_TEST_DUMP=<dir>: the window as a PPM (for looking at the rows).
void dump(Env &e, const char *name) {
    if (const char *dir = std::getenv("MSGA_TEST_DUMP"))
        e.win->dumpFullRepaint(std::string(dir) + "/" + name + ".ppm");
}

ui::Event key(plat::Key k, uint32_t mods) {
    ui::Event ev{ui::EventType::KeyDown};
    ev.key  = k;
    ev.mods = mods;
    return ev;
}

} // namespace

TEST("copy: links and looks come along as HTML") {
    Env                         e(false);
    const int64_t               t0 = sameDayStart(3600);
    std::vector<model::Message> ms;
    ms.push_back(msg(
        0, t0, "*See* <https://example.com/a?b=1&amp;c=2|the plan &amp; notes> or https://x.dev now"
    ));
    ms.push_back(msg(1, t0 + 600, "just words"));
    ms.push_back(msg(1, t0 + 1200, "<https://y.dev|two>\n```let x```"));
    const ConvRef c = addConv(e.store, std::move(ms));
    e.list->showConversation(c);
    pump(8);
    const Ts   a = t0 * 1000000, b = (t0 + 600) * 1000000, d = (t0 + 1200) * 1000000;
    const auto html = [] {
        std::string got;
        bool        done = false;
        app().platform().requestClipboard("text/html", [&](std::optional<std::string> s) {
            got  = s.value_or("none");
            done = true;
        });
        until([&] { return done; });
        return got;
    };
    const char *const link = "<a href=\"https://example.com/a?b=1&amp;c=2\">";
    // "Copy message": the words as before, and where they lead.
    e.list->runMenuAction(a, MessageList::kCopyText);
    CHECK_STR(clipboard(), "See the plan & notes or https://x.dev now");
    std::string h = html();
    CHECK(h.starts_with("<meta charset=\"utf-8\"><b>See</b> "));
    CHECK(h.find(link) != std::string::npos);
    CHECK(
        h.find("the plan &amp; notes</a> or <a href=\"https://x.dev\">https://x.dev</a> now") !=
        std::string::npos
    );
    // Nothing to add: plain text alone, as ever.
    e.list->runMenuAction(b, MessageList::kCopyText);
    CHECK_STR(clipboard(), "just words");
    CHECK_STR(html(), "none");
    // Part of a link is still a link; the rest isn't copied.
    e.list->select({a, 4}, {a, 7});
    ui::Event copy = key(plat::Key::C, plat::primaryMod());
    CHECK(e.list->onEvent(copy));
    CHECK_STR(clipboard(), "the");
    CHECK_STR(html(), std::string("<meta charset=\"utf-8\">") + link + "the</a>");
    // Over several messages, code and all: the same words in the same order.
    e.list->select({a, 0}, {d, 9});
    CHECK(e.list->onEvent(copy));
    h = html();
    CHECK(h.find("just words") != std::string::npos);
    CHECK(h.find("<a href=\"https://y.dev\">two</a><br><code>let x</code>") != std::string::npos);
    std::string              back;
    std::vector<uint16_t>    fmt;
    std::vector<std::string> links;
    ui::rich::fromHtml(h, &back, &fmt, &links);
    std::string plain = clipboard(); // HTML has no double spaces ("Me  3:05 PM")
    for (size_t at; (at = plain.find("  ")) != std::string::npos;)
        plain.erase(at, 1);
    CHECK_STR(back, plain);
    CHECK(links.size() == 3);
    // msga's own links and odd schemes lead nowhere elsewhere.
    CHECK_STR(copiedUrl(mrkdwn::Kind::Link, "javascript:alert(1)"), "");
    CHECK_STR(copiedUrl(mrkdwn::Kind::Link, "msga://thread/C1/1"), "");
    CHECK_STR(copiedUrl(mrkdwn::Kind::Link, "mailto:a@b.c"), "mailto:a@b.c");
}

TEST("selection: drag positions, across messages, Ctrl+C and the menu copy, Escape clears") {
    Env                         e(false);
    const int64_t               t0 = sameDayStart(3600);
    std::vector<model::Message> ms;
    ms.push_back(msg(0, t0, "first message here"));
    ms.push_back(msg(1, t0 + 600, "second one\n```with code```"));
    model::Message ed = msg(1, t0 + 1200, "edited text");
    ed.edited         = true;
    ms.push_back(std::move(ed));
    const ConvRef c = addConv(e.store, std::move(ms));
    e.list->showConversation(c);
    pump(8);
    const Ts   a = t0 * 1000000, b = (t0 + 600) * 1000000, d = (t0 + 1200) * 1000000;
    // What a selection runs over, also for rows not on screen.
    const auto texts = selectableTexts(*e.list, *e.store.findMessage(c, b));
    REQUIRE(texts.size() == 2);
    CHECK_STR(texts[1].text, "with code");
    CHECK_STR(
        selectableTexts(*e.list, *e.store.findMessage(c, d)).back().text, "edited text (edited)"
    );
    // A point on the first message's text maps to it.
    ui::View *l = findLeaf(e.row(a), "first message here");
    REQUIRE(l != nullptr);
    const ui::RectF r = l->windowRect();
    const auto      p = e.list->textPosAt({r.x + 1, r.y + r.h / 2});
    CHECK(p.ts == a && p.offset == 0);
    CHECK(e.list->textPosAt({r.x + 1, r.y - 30}).ts == 0); // the header is not text
    // From "message" in the first to "with" in the second.
    const std::string expected = "Me  " + base::formatTime(t0) + "\nmessage here\n\nMira  " +
                                 base::formatTime(t0 + 600) + "\nsecond one\nwith";
    e.list->select({a, 6}, {b, 15}); // "second one\nwith code"
    CHECK(e.list->hasSelection());
    CHECK_STR(e.list->selectedText(), expected);
    auto *lab = static_cast<ui::Label *>(l);
    CHECK(lab->selectionFrom() == 6 && lab->selectionTo() == 18);
    // Backwards is the same selection.
    e.list->select({b, 15}, {a, 6});
    CHECK_STR(e.list->selectedText(), expected);
    ui::Event copy = key(plat::Key::C, plat::primaryMod());
    CHECK(e.list->onEvent(copy));
    CHECK_STR(clipboard(), expected);
    // NumLock and CapsLock ride along as modifiers; Ctrl+C still copies.
    app().platform().setClipboardText("before");
    ui::Event locked = key(plat::Key::C, plat::primaryMod() | plat::ModNum | plat::ModCaps);
    CHECK(e.list->onEvent(locked));
    CHECK_STR(clipboard(), expected);
    // The menu of a message the selection reaches offers to copy just the
    // selection (it takes the Ctrl+C hint); one outside it doesn't.
    auto hintOf = [](const std::vector<ui::MenuItem> &items, int id) {
        for (const ui::MenuItem &it : items)
            if (it.id == id)
                return it.hint;
        return std::string("?");
    };
    for (Ts ts : {a, b}) {
        const auto items = e.list->menuItems(ts);
        CHECK(menuLabels(items).find("Copy selected text|Copy message|") != std::string::npos);
        CHECK_STR(hintOf(items, MessageList::kCopySelection), "Ctrl+C");
        CHECK_STR(hintOf(items, MessageList::kCopyText), "");
    }
    {
        const auto items = e.list->menuItems(d);
        CHECK(menuLabels(items).find("Copy selected text") == std::string::npos);
        CHECK_STR(hintOf(items, MessageList::kCopyText), "Ctrl+C");
    }
    app().platform().setClipboardText("before");
    e.list->runMenuAction(b, MessageList::kCopySelection);
    CHECK_STR(clipboard(), expected);
    ui::Event esc = key(plat::Key::Escape, 0);
    CHECK(e.list->onEvent(esc));
    CHECK_FALSE(e.list->hasSelection());
    CHECK(lab->selectionTo() == 0);
    ui::Event copy2 = key(plat::Key::C, plat::primaryMod());
    CHECK_FALSE(e.list->onEvent(copy2)); // nothing selected: not ours
    CHECK(menuLabels(e.list->menuItems(a)).find("Copy selected text") == std::string::npos);
}

TEST("selection: bot alert text in a legacy attachment can be dragged and copied") {
    Env            e(false);
    const int64_t  t0                              = sameDayStart(3600);
    model::Message alert                           = msg(model::kNoUser, t0, "");
    alert.extras().botName                         = "Monitor";
    alert.extras().attachments.emplace_back().text = "*Service alert*";
    const Ts                    ts                 = alert.ts;
    std::vector<model::Message> messages;
    messages.push_back(std::move(alert));
    const ConvRef c = addConv(e.store, std::move(messages));
    e.list->showConversation(c);
    pump(8);
    ui::View *label = findLeaf(e.row(ts), "Service alert");
    REQUIRE(label != nullptr);
    const ui::RectF r = label->windowRect();
    ui::Event       down{ui::EventType::PointerDown};
    down.button    = plat::Button::Left;
    down.windowPos = {r.x + 1, r.y + r.h / 2};
    CHECK(e.list->onEvent(down));
    ui::Event move{ui::EventType::PointerMove};
    move.windowPos = {r.x + r.w - 1, r.y + r.h / 2};
    CHECK(e.list->onEvent(move));
    ui::Event up{ui::EventType::PointerUp};
    up.button = plat::Button::Left;
    CHECK(e.list->onEvent(up));
    CHECK_STR(e.list->selectedText(), "Service alert");
    ui::Event copy = key(plat::Key::C, plat::primaryMod());
    CHECK(e.list->onEvent(copy));
    CHECK_STR(clipboard(), "Service alert");
}

TEST("selection: attachment copy uses the same collapsed preview as the row") {
    Env            e(false);
    model::Message alert = msg(0, base::nowSecs() - 3600, "Alert summary");
    alert.extras().attachments.emplace_back().text =
        "line one\nline two\nline three\nline four\nline five\nfull diagnostics";
    const Ts                    ts = alert.ts;
    std::vector<model::Message> messages;
    messages.push_back(std::move(alert));
    const ConvRef c = addConv(e.store, std::move(messages));
    e.list->showConversation(c);
    pump(8);
    auto checkOffsets = [&] {
        const auto parts = selectableTexts(*e.list, *e.store.findMessage(c, ts));
        auto      *row   = static_cast<MessageRow *>(e.row(ts));
        REQUIRE(row != nullptr);
        const auto &labels = row->selectionLabels();
        REQUIRE(labels.size() == parts.size());
        for (size_t i = 0; i < parts.size(); ++i)
            CHECK(labels[i]->textSize() == parts[i].text.size());
    };
    checkOffsets();
    e.list->select({ts, 0}, {ts, UINT32_MAX});
    CHECK(e.list->selectedText().find("full diagnostics") == std::string::npos);
    e.list->toggleUnfurl(ts, 0);
    pump(8);
    checkOffsets();
    e.list->select({ts, 0}, {ts, UINT32_MAX});
    CHECK_STR(
        e.list->selectedText(),
        "Alert summary\nline one\nline two\nline three\nline four\nline five\nfull diagnostics"
    );
}

TEST("selection: a pointer drag runs from one message's text into the next ones") {
    Env                         e(false);
    const int64_t               t0 = sameDayStart(3600);
    std::vector<model::Message> ms;
    ms.push_back(msg(0, t0, "first message here"));
    ms.push_back(msg(0, t0 + 60, "second one"));
    ms.push_back(msg(0, t0 + 120, "third text"));
    const ConvRef c = addConv(e.store, std::move(ms));
    e.list->showConversation(c);
    pump(8);
    const Ts          a = t0 * 1000000, d = (t0 + 120) * 1000000;
    const std::string expected = "Me  " + base::formatTime(t0) + "\nfirst message here\n\nMe  " +
                                 base::formatTime(t0 + 60) + "\nsecond one\n\nMe  " +
                                 base::formatTime(t0 + 120) + "\nthird text";
    ui::View         *l1       = findLeaf(e.row(a), "first message here");
    ui::View         *l3       = findLeaf(e.row(d), "third text");
    REQUIRE(l1 != nullptr && l3 != nullptr);
    const ui::RectF r1 = l1->windowRect(), r3 = l3->windowRect();
    auto           *h = app().platform().testHooks();
    h->injectPointerMove(e.win->native(), {r1.x + 1, r1.y + r1.h / 2});
    pump(2);
    h->injectButton(e.win->native(), plat::Button::Left, true);
    pump(2);
    // Down through the second message's header and text into the third's.
    for (float y = r1.y + r1.h / 2; y < r3.y + r3.h / 2; y += 6) {
        h->injectPointerMove(e.win->native(), {r1.x + 40, y});
        pump(1);
    }
    h->injectPointerMove(e.win->native(), {r3.x + r3.w, r3.y + r3.h / 2});
    pump(2);
    CHECK_STR(e.list->selectedText(), expected);
    // Over the header between texts: the next message's start.
    const ui::RectF r2 = findLeaf(e.row(d - 60000000), "second one")->windowRect();
    h->injectPointerMove(e.win->native(), {r2.x + 40, r2.y - 4});
    pump(2);
    CHECK_STR(e.list->selectedText(), "first message here");
    // Below the list (over the composer): the last text's end.
    const ui::RectF lr = e.list->list().windowRect();
    h->injectPointerMove(e.win->native(), {lr.x + 40, lr.y + lr.h + 10});
    pump(2);
    h->injectButton(e.win->native(), plat::Button::Left, false);
    pump(2);
    CHECK_STR(e.list->selectedText(), expected);
}

TEST("selection: a click copies inline code or a whole code block; a drag still selects") {
    Env                         e(false);
    const int64_t               t0 = sameDayStart(3600);
    std::vector<model::Message> ms;
    ms.push_back(msg(0, t0, "run `npm i` first\n```cd app\nmake test```"));
    const ConvRef c = addConv(e.store, std::move(ms));
    e.list->showConversation(c);
    pump(8);
    const Ts a     = t0 * 1000000;
    auto    *para  = static_cast<RichLabel *>(findLeaf(e.row(a), "npm i"));
    auto    *block = static_cast<RichLabel *>(findLeaf(e.row(a), "make test"));
    REQUIRE(para != nullptr && block != nullptr);
    auto      *h      = app().platform().testHooks();
    // Past the double-click time: each press a single click.
    const auto settle = [] {
        std::this_thread::sleep_for(
            std::chrono::milliseconds(app().platform().doubleClickMs() + 50)
        );
    };
    const auto click = [&](ui::PointF p) {
        settle();
        h->injectPointerMove(e.win->native(), {p.x, p.y});
        pump(2);
        h->injectButton(e.win->native(), plat::Button::Left, true);
        pump(1);
        h->injectButton(e.win->native(), plat::Button::Left, false);
        pump(2);
    };
    // Inline code: its highlight box; the hand over it, the I-beam beside.
    const std::vector<gfx::RectF> boxes = para->textLayout()->selectionRects(4, 9);
    REQUIRE(!boxes.empty());
    const ui::PointF o  = para->textOrigin();
    const ui::PointF in = {o.x + boxes[0].x + boxes[0].w / 2, o.y + boxes[0].y + boxes[0].h / 2};
    CHECK(para->cursorAt(in) == uint8_t(plat::Cursor::Hand));
    CHECK(para->cursorAt({o.x + 1, in.y}) == uint8_t(plat::Cursor::IBeam));
    app().platform().setClipboardText("before");
    click(para->mapToWindow({o.x + 1, in.y})); // plain text: nothing
    CHECK_STR(clipboard(), "before");
    click(para->mapToWindow(in));
    CHECK_STR(clipboard(), "npm i");
    CHECK_FALSE(e.list->hasSelection());
    // A code block: anywhere on its box, its padding too.
    const ui::RectF br = block->windowRect();
    CHECK(block->cursorAt({2, 2}) == uint8_t(plat::Cursor::Hand));
    click({br.x + 3, br.y + 3});
    CHECK_STR(clipboard(), "cd app\nmake test");
    // A drag over code selects instead of copying.
    app().platform().setClipboardText("before");
    settle();
    h->injectPointerMove(e.win->native(), {br.x + 12, br.y + br.h / 2});
    pump(2);
    h->injectButton(e.win->native(), plat::Button::Left, true);
    pump(1);
    h->injectPointerMove(e.win->native(), {br.x + br.w - 4, br.y + br.h / 2});
    pump(2);
    h->injectButton(e.win->native(), plat::Button::Left, false);
    pump(2);
    CHECK(e.list->hasSelection());
    CHECK_STR(clipboard(), "before");
}

TEST("selection: a drag held past the list's top scrolls it up, selecting on") {
    Env                         e(false);
    const int64_t               t0 = sameDayStart(7200);
    std::vector<model::Message> ms;
    for (int i = 0; i < 60; ++i)
        ms.push_back(msg(i % 2, t0 + i * 60, ("message " + std::to_string(i)).c_str()));
    const ConvRef c = addConv(e.store, std::move(ms));
    e.list->showConversation(c);
    pump(8);
    const Ts  last = (t0 + 59 * 60) * 1000000;
    ui::View *l    = findLeaf(e.row(last), "message 59");
    REQUIRE(l != nullptr);
    const ui::RectF r     = l->windowRect();
    const ui::RectF lr    = e.list->list().windowRect();
    const float     start = e.list->list().scrollOffset();
    auto           *h     = app().platform().testHooks();
    // Not soon after the last case's press: that would be a double click.
    for (const double until = app().nowMs() + 450; app().nowMs() < until;)
        app().pump(5);
    h->injectPointerMove(e.win->native(), {r.x + 1, r.y + r.h / 2});
    pump(2);
    h->injectButton(e.win->native(), plat::Button::Left, true);
    pump(2);
    REQUIRE(!e.list->hasSelection());
    h->injectPointerMove(e.win->native(), {r.x + 40, lr.y + 2}); // in the top band
    for (const double until = app().nowMs() + 400; app().nowMs() < until;)
        app().pump(5);
    const float scrolled = start - e.list->list().scrollOffset();
    CHECK(scrolled > 40);
    // Back inside: the scrolling stops.
    h->injectPointerMove(e.win->native(), {r.x + 40, lr.y + lr.h / 2});
    pump(2);
    const float held = e.list->list().scrollOffset();
    for (const double until = app().nowMs() + 100; app().nowMs() < until;)
        app().pump(5);
    CHECK(e.list->list().scrollOffset() == held);
    h->injectButton(e.win->native(), plat::Button::Left, false);
    pump(2);
    // From a message scrolled into view down to the start of the last one.
    const std::string sel = e.list->selectedText();
    CHECK(sel.size() > 40);
    CHECK(sel.size() >= 10 && sel.compare(sel.size() - 10, 10, "message 58") == 0);
}

TEST("selection: in a message taller than the list, its end scrolled out") {
    Env           e(false);
    const int64_t t0 = sameDayStart(3600);
    std::string   body;
    for (int i = 0; i < 40; ++i)
        body += "paragraph " + std::to_string(i) + "\n> quoted " + std::to_string(i) + "\n";
    std::vector<model::Message> ms;
    ms.push_back(msg(0, t0, "before"));
    ms.push_back(msg(0, t0 + 60, body.c_str()));
    const ConvRef c = addConv(e.store, std::move(ms));
    e.list->showConversation(c);
    pump(8);
    const Ts ts = (t0 + 60) * 1000000;
    REQUIRE(e.row(ts) != nullptr);
    REQUIRE(static_cast<MessageRow *>(e.row(ts))->selectionLabels().size() > 2);
    // Up a little: the message's last texts are now below the list.
    e.list->list().scrollBy(-200);
    pump(8);
    const ui::RectF lr = e.list->list().windowRect();
    ui::View       *l  = nullptr;
    for (int i = 39; i >= 0 && !l; --i) {
        ui::View *v = findLeaf(e.row(ts), ("paragraph " + std::to_string(i)).c_str());
        if (v && v->windowRect().y > lr.y + 40 &&
            v->windowRect().y + v->windowRect().h < lr.y + lr.h - 40)
            l = v;
    }
    REQUIRE(l != nullptr);
    const ui::RectF r = l->windowRect();
    auto           *h = app().platform().testHooks();
    for (const double until = app().nowMs() + 450; app().nowMs() < until;)
        app().pump(5);
    h->injectPointerMove(e.win->native(), {r.x + 1, r.y + r.h / 2});
    pump(2);
    h->injectButton(e.win->native(), plat::Button::Left, true);
    pump(2);
    h->injectPointerMove(e.win->native(), {r.x + r.w, r.y + r.h / 2});
    pump(2);
    h->injectButton(e.win->native(), plat::Button::Left, false);
    pump(2);
    const std::string sel = e.list->selectedText();
    CHECK(sel.rfind("paragraph ", 0) == 0);
}

TEST("opening: the first unread a third down, the saved position on return") {
    Env                         e(false);
    const int64_t               t0 = sameDayStart(7200);
    std::vector<model::Message> ms;
    for (int i = 0; i < 60; ++i)
        ms.push_back(msg(i % 2, t0 + i * 60, "a message long enough to take one line"));
    const ConvRef c  = addConv(e.store, std::move(ms));
    const Ts      lr = (t0 + 20 * 60) * 1000000; // read up to the 21st
    e.store.updateConversation(c, [&](model::Conversation &x) { x.lastRead = lr; });
    model::Conversation other;
    other.id            = "C2";
    other.name          = "other";
    other.hasMoreBefore = false;
    const ConvRef c2    = e.store.addConversation(std::move(other));
    e.list->showConversation(c);
    pump(8);
    const Ts  first = (t0 + 21 * 60) * 1000000;
    ui::View *row   = e.row(first);
    REQUIRE(row != nullptr);
    const float h = e.list->list().height();
    CHECK(std::abs(row->frame().y - std::floor(h / 3)) < 2);
    CHECK(e.store.conversation(c).lastRead == lr); // not marked read: the newest is off screen
    // Scrolled somewhere, away and back: the same place.
    e.list->list().scrollTo(e.list->list().scrollOffset() - 150);
    pump(4);
    const auto before = e.list->list().anchor();
    e.list->showConversation(c2);
    pump(4);
    e.list->showConversation(c);
    pump(8);
    const auto after = e.list->list().anchor();
    CHECK(after.index == before.index && std::abs(after.offset - before.offset) < 1);
    // Left at the bottom: back at the bottom.
    e.list->list().scrollToBottom();
    pump(4);
    e.list->showConversation(c2);
    e.list->showConversation(c);
    pump(8);
    CHECK(e.list->list().lastVisible() == int(e.list->items().size()) - 1);
}

TEST("blocks: headers, dividers, images and tables; ten rows and the pill; cards") {
    Env            e(false);
    const int64_t  t0 = sameDayStart(3600);
    model::Message m  = msg(1, t0, "fallback");
    using K           = model::Block::Kind;
    auto &x           = m.extras();
    x.blocks.push_back({K::Header, "Weekly *numbers*", {}, {}, 0, 0, {}});
    x.blocks.push_back({K::Divider, {}, {}, {}, 0, 0, {}});
    x.blocks.push_back({K::Text, "Body under the rule", {}, {}, 0, 0, {}});
    model::Block tb;
    tb.kind = K::Table;
    tb.rows.push_back({"*Step*", "Drop-off"});
    for (int i = 0; i < 14; ++i)
        tb.rows.push_back({"Row " + std::to_string(i), std::to_string(i * 3) + "%"});
    x.blocks.push_back(tb);
    model::Block img;
    img.kind  = K::Image;
    img.image = asset("avatars/mira.png");
    img.text  = "a picture";
    img.width = img.height = 256;
    x.blocks.push_back(img);
    // A shared message, a PDF with its page, a canvas.
    model::Attachment un;
    un.msgUnfurl      = true;
    un.linkPreview    = true;
    un.author         = "Jonas";
    un.channel        = "C1";
    un.ts             = t0 * 1000000;
    un.text           = "quoted words";
    model::Message m2 = msg(0, t0 + 600, "see this");
    m2.extras().attachments.push_back(un);
    model::File pdf;
    pdf.id     = "FPDF";
    pdf.name   = "spec.pdf";
    pdf.mime   = "application/pdf";
    pdf.path   = asset("files/does-not-matter.pdf");
    pdf.thumb  = asset("avatars/mira.png");
    pdf.width  = 256;
    pdf.height = 256;
    m2.extras().files.push_back(pdf);
    model::File cv;
    cv.id    = "FCANVAS";
    cv.name  = "notes";
    cv.title = "Huddle notes";
    cv.mime  = "application/vnd.slack-docs";
    m2.extras().files.push_back(cv);
    std::vector<model::Message> ms;
    ms.push_back(std::move(m));
    ms.push_back(std::move(m2));
    const ConvRef c = addConv(e.store, std::move(ms));
    e.list->showConversation(c);
    pump(8);
    ui::View *row = e.row(t0 * 1000000);
    REQUIRE(row != nullptr);
    CHECK(findLeaf(row, "fallback") == nullptr); // the blocks, not the text
    CHECK(findLeaf(row, "Weekly numbers") != nullptr);
    CHECK(findLeaf(row, "Body under the rule") != nullptr);
    CHECK(findLeaf(row, "a picture") != nullptr);
    auto *table = static_cast<TableView *>(findLeaf(row, "*Step* | Drop-off"));
    REQUIRE(table != nullptr);
    CHECK(table->clipped()); // 15 rows: ten shown, the pill on hover
    // The header and text blocks and the table are what a selection runs over.
    CHECK(static_cast<MessageRow *>(row)->selectionLabels().size() == 3);
    ui::View *row2 = e.row((t0 + 600) * 1000000);
    REQUIRE(row2 != nullptr);
    CHECK(findLeaf(row2, "Posted in #design") != nullptr);
    CHECK(findLeaf(row2, "quoted words") != nullptr);
    CHECK(findLeaf(row2, "spec.pdf") != nullptr); // the page's name band
    dump(e, "blocks");
    e.list->list().scrollToItem(0, ui::VirtualList::ItemAlign::Start, false);
    pump(6);
    if (ui::View *tr = e.row(t0 * 1000000))
        if (auto *tv = static_cast<TableView *>(findLeaf(tr, "*Step* | Drop-off"))) {
            const ui::RectF r = tv->windowRect();
            if (auto *h = app().platform().testHooks())
                h->injectPointerMove(e.win->native(), {r.x + 20, r.y + 40});
            pump(6);
        }
    dump(e, "blocks_top");
    // Hiding a preview (not mine: hidden here only).
    CHECK_FALSE(e.list->removesPreviewServerSide(*e.store.findMessage(c, (t0 + 600) * 1000000)));
    e.list->dismissAttachment((t0 + 600) * 1000000, 0);
    pump(4);
    row2 = e.row((t0 + 600) * 1000000);
    REQUIRE(row2 != nullptr);
    CHECK(findLeaf(row2, "quoted words") == nullptr);
}

TEST("image: a video shows its still under a play badge, and opens as a file") {
    Env           e(false);
    const int64_t t0 = sameDayStart(3600);
    model::File   v;
    v.id             = "FVID";
    v.name           = "demo.mp4";
    v.mime           = "video/mp4";
    v.path           = "https://files.slack.com/files-pri/T1-FVID/demo.mp4";
    v.thumb          = asset("images/atlas-dashboard.png");
    v.width          = 1200;
    v.height         = 760;
    v.durationMs     = 83400;
    model::File bare = v; // no still yet
    bare.name        = "new.mp4";
    bare.thumb.clear();
    bare.width = bare.height = 0;
    model::File pic;
    pic.name         = "pic.png";
    pic.mime         = "image/png";
    pic.path         = asset("images/blog-hero.png");
    pic.width        = 1200;
    pic.height       = 630;
    model::Message m = msg(1, t0, "one"), g = msg(1, t0 + 60, "both");
    m.extras().files = {v, bare};
    g.extras().files = {pic, v};
    std::vector<model::Message> ms;
    ms.push_back(std::move(m));
    ms.push_back(std::move(g));
    e.list->showConversation(addConv(e.store, std::move(ms)));
    pump(8);
    const Ts                                           ts = t0 * 1000000;
    prim::Fn<ui::View *(ui::View *, std::string_view)> find =
        [&](ui::View *at, std::string_view name) -> ui::View * {
        if (at->role() == ui::Role::Button && at->accessibleName() == name)
            return at;
        for (size_t i = 0; i < at->childCount(); ++i)
            if (ui::View *f = find(at->child(i), name))
                return f;
        return nullptr;
    };
    ui::View *row = e.row(ts), *both = e.row(ts + 60 * 1000000);
    REQUIRE(row != nullptr);
    REQUIRE(both != nullptr);
    ui::View *still = find(row, "demo.mp4"), *card = find(row, "new.mp4");
    REQUIRE(still != nullptr);
    REQUIRE(card != nullptr);
    CHECK(card->height() == 60 && card->childCount() == 0); // the file card
    REQUIRE(still->childCount() == 1);
    CHECK_STR(static_cast<CachedImage *>(still->child(0))->path(), v.thumb);
    CHECK(still->width() == 400 && still->height() == 253);
    ui::View *tile = find(both, "demo.mp4"); // beside a picture: a gallery tile
    REQUIRE(tile != nullptr);
    CHECK(tile->height() == 180);
    CHECK(e.backend.asked.empty()); // nothing but stills until a click
    REQUIRE(until([&] { return e.images.pending() == 0; }));
    dump(e, "video");
    auto *h = app().platform().testHooks();
    e.list->list().scrollToItem(0, ui::VirtualList::ItemAlign::Start, false);
    pump(4);
    still = find(e.row(ts), "demo.mp4");
    REQUIRE(still != nullptr);
    const ui::RectF r = still->windowRect();
    h->injectPointerMove(e.win->native(), {r.x + r.w / 2, r.y + r.h / 2});
    pump(2);
    ui::View *save = findByTooltip(e.list, "Download"); // the file bar
    CHECK(save != nullptr && save->parent()->visible());
    CHECK_STR(menuLabels(e.list->fileMenuItems(ts, v.path)), "Copy link to file");
    h->injectButton(e.win->native(), plat::Button::Left, true);
    h->injectButton(e.win->native(), plat::Button::Left, false);
    pump(4);
    CHECK(e.win->topPopup() == nullptr);  // not the picture viewer
    REQUIRE(e.backend.asked.size() == 1); // the video itself (which the fake has not)
    CHECK_STR(e.backend.asked[0].url, v.path);
    e.win->setFocus(still); // Enter opens it too
    h->injectKey(e.win->native(), plat::Key::Enter, true);
    h->injectKey(e.win->native(), plat::Key::Enter, false);
    pump(2);
    CHECK(e.backend.asked.size() == 2);
}

TEST("blocks: a click on the × beside a link preview hides it") {
    Env                         e(false);
    auto                       *h  = app().platform().testHooks();
    const int64_t               t0 = sameDayStart(3600);
    // A message with its author's header, then one grouped under it.
    std::vector<model::Message> ms;
    for (int i = 0; i < 2; ++i) {
        model::Message    m = msg(1, t0 + i * 60, "https://example.com");
        model::Attachment a;
        a.linkPreview = true;
        a.service     = "regex101";
        a.title       = i ? "Grouped preview" : "Header preview";
        a.link        = "https://example.com";
        a.text        = "Explore and test regular expressions";
        m.extras().attachments.push_back(a);
        ms.push_back(std::move(m));
    }
    const ConvRef c = addConv(e.store, std::move(ms));
    e.list->showConversation(c);
    pump(8);
    for (int i = 0; i < 2; ++i) {
        const Ts    ts    = (t0 + i * 60) * 1000000;
        const char *title = i ? "Grouped preview" : "Header preview";
        ui::View   *row   = e.row(ts);
        REQUIRE(row != nullptr);
        ui::View *t = findLeaf(row, title);
        REQUIRE(t != nullptr);
        const ui::RectF card = t->parent()->parent()->windowRect();
        // Over the card the "×" shows in the gutter, 4 px left of it: the
        // pointer gets there across the gap a pixel at a time, as a hand
        // moves it.
        for (float x = card.x + 30; x >= card.x - 13; x -= 1) {
            h->injectPointerMove(e.win->native(), {x, card.y + 9});
            pump(1);
        }
        pump(4);
        h->injectButton(e.win->native(), plat::Button::Left, true);
        h->injectButton(e.win->native(), plat::Button::Left, false);
        pump(6);
        CHECK(e.list->attachmentHidden(*e.store.findMessage(c, ts), 0));
        row = e.row(ts);
        REQUIRE(row != nullptr);
        CHECK(findLeaf(row, title) == nullptr);
    }
}

TEST("selection: runs over a table's cells, tab apart, a row per line") {
    Env            e(false);
    const int64_t  t0 = sameDayStart(3600);
    model::Message m  = msg(0, t0, "fallback");
    using K           = model::Block::Kind;
    m.extras().blocks.push_back({K::Text, "Intro", {}, {}, 0, 0, {}});
    model::Block tb;
    tb.kind = K::Table;
    tb.rows = {{"*Name*", "Score"}, {"Ann", "12"}, {"Bob", "7"}};
    m.extras().blocks.push_back(tb);
    std::vector<model::Message> ms;
    ms.push_back(std::move(m));
    const ConvRef c = addConv(e.store, std::move(ms));
    e.list->showConversation(c);
    pump(8);
    const Ts   a     = t0 * 1000000;
    const auto texts = selectableTexts(*e.list, *e.store.findMessage(c, a));
    REQUIRE(texts.size() == 2);
    CHECK_STR(texts[1].text, "Name\tScore\nAnn\t12\nBob\t7");
    auto *tv = static_cast<TableView *>(findLeaf(e.row(a), "*Name* | Score"));
    REQUIRE(tv != nullptr);
    CHECK(tv->textSize() == texts[1].text.size());
    // A cell's start, a point past a row's last cell, through the list.
    const ui::RectF r = tv->windowRect();
    CHECK(tv->textOffsetAt({13, 14}) == 0);
    CHECK(tv->textOffsetAt({r.w - 2, r.h - 14}) == tv->textSize());
    const auto p = e.list->textPosAt({r.x + 13, r.y + r.h - 14});
    CHECK(p.ts == a && p.offset == 6 + 18); // "Intro\n" + "Name\tScore\nAnn\t12\n"
    // Double click: the cell's word; triple click: the table row.
    uint32_t from = 0, to = 0;
    tv->wordAt(12, &from, &to);
    CHECK(from == 11 && to == 14);
    tv->lineAt({13, 14}, &from, &to);
    CHECK(from == 0 && to == 10);
    // From the text into the table; Ctrl+C copies the grid.
    e.list->select({a, 0}, {a, 6 + 17});
    pump(2);
    dump(e, "table_selection");
    CHECK_STR(e.list->selectedText(), "Intro\nName\tScore\nAnn\t12");
    ui::Event copy = key(plat::Key::C, plat::primaryMod());
    CHECK(e.list->onEvent(copy));
    CHECK_STR(clipboard(), "Intro\nName\tScore\nAnn\t12");
    CHECK(tv->cursorAt({13, 14}) == uint8_t(plat::Cursor::IBeam));
}

TEST("blocks: a table shapes its cells once; a narrower column shapes only what wraps") {
    Env                                   e(false);
    std::vector<std::vector<std::string>> cells = {
        {"*Step*", "Drop-off"}, {"Visited the page", "0%"}, {"Signed up for the newsletter", "12%"}
    };
    auto *tv = e.win->root().add<TableView>(e.ctx, cells);
    tv->measure(600, ui::kInf);
    const size_t shaped = text::layoutBuilds();
    const float  wide   = tv->measure(700, ui::kInf).w;
    CHECK(text::layoutBuilds() == shaped); // fits either way: nothing shaped
    CHECK_FALSE(tv->clipped());
    const ui::SizeF narrow = tv->measure(150, ui::kInf);
    CHECK(narrow.w <= 150 && narrow.w < wide && tv->clipped());
    const size_t wrapped = text::layoutBuilds() - shaped;
    CHECK(wrapped > 0 && wrapped < 6); // the cells that wrap; "0%" and "12%" fit
    tv->measure(700, ui::kInf);
    CHECK(text::layoutBuilds() - shaped == wrapped); // back to the natural ones
}

TEST("blocks: a squeezed table laid out at its measured width stays as tall as measured") {
    Env                                   e(false);
    std::vector<std::vector<std::string>> cells = {
        {"*Check*", "Result"},
        {"Signing key",
         "The kernel booted with `key=968cb0527f5e6bfc`, your `signing.key`. The stick's "
         "trusted-key list contains only that key, so `dev.key` images are now refused."},
        {"Development-key warning",
         "The \"development key: anything built on robin runs here\" line is gone from this "
         "boot. It was there in every earlier boot."},
        {"Build",
         "`fbb3c1b9` (current master). It booted from the stick's recovery image, which is "
         "normal right after a re-flash; the slots fill up again with the next install."},
        {"Pool", "Unlocked normally. Nothing in `security.conf` is turned off."}
    };
    auto *tv = e.win->root().add<TableView>(e.ctx, cells);
    // The list's column: measured at the room it has, framed at the
    // (squeezed, a little narrower) width that gave. The rows below start
    // at the measured height, so the table must not wrap taller there.
    for (float aw = 300; aw < 900; aw += 7) {
        const ui::SizeF m = tv->measure(aw, ui::kInf);
        tv->setFrame({0, 0, m.w, m.h});
        tv->layout();
        const ui::SizeF again = tv->measure(m.w, ui::kInf);
        CHECK(again.h == m.h);
        CHECK(again.w == m.w);
    }
}

TEST("blocks: a link in a table cell is a link, inline and in the full table") {
    Env e(false);
    addConv(e.store, {});
    std::vector<std::string> urls;
    e.ctx.openUrl = [&](const std::string &u) { urls.push_back(u); };
    std::vector<std::vector<std::string>> cells{{"*Name*", "Existing uses"}};
    for (int i = 0; i < 12; ++i)
        cells.push_back({"Cove", "A framework (<https://example.com/paper|paper>). Obscure"});
    auto *tv = e.win->root().add<TableView>(e.ctx, cells);
    pump(3);
    // Where the hand is over a view: the link's text, nowhere else.
    auto handAt = [](const ui::View &v, ui::RectF in) {
        for (float y = in.y + 1; y < in.y + in.h; y += 2)
            for (float x = in.x + 1; x < in.x + in.w; x += 2)
                if (v.cursorAt({x, y}) == uint8_t(plat::Cursor::Hand))
                    return ui::PointF{x, y};
        return ui::PointF{-1, -1};
    };
    // The first data row only: the pill shows at the bottom on hover.
    const ui::PointF p = handAt(*tv, {0, 0, tv->width(), 60});
    REQUIRE(p.x >= 0);
    CHECK(tv->cursorAt({14, 40}) != uint8_t(plat::Cursor::Hand)); // "Cove"
    // Hover: the URL tooltip; a click opens it.
    ui::Event move{ui::EventType::PointerMove, p, tv->mapToWindow(p)};
    tv->onEvent(move);
    CHECK_STR(tv->tooltip(), "https://example.com/paper");
    ui::Event down{ui::EventType::PointerDown, p, move.windowPos};
    CHECK(tv->onEvent(down));
    ui::Event up{ui::EventType::PointerUp, p, move.windowPos};
    tv->onEvent(up);
    REQUIRE(urls.size() == 1);
    CHECK_STR(urls[0], "https://example.com/paper");
    // So does a middle click.
    down.button = up.button = plat::Button::Middle;
    CHECK(tv->onEvent(down));
    tv->onEvent(up);
    REQUIRE(urls.size() == 2);
    CHECK_STR(urls[1], "https://example.com/paper");
    // Off the link: no tooltip, a press there is the list's (selection).
    ui::Event off{ui::EventType::PointerMove, {14, 40}, tv->mapToWindow({14, 40})};
    tv->onEvent(off);
    CHECK(tv->tooltip().empty());
    ui::Event plain{ui::EventType::PointerDown, {14, 40}, off.windowPos};
    CHECK_FALSE(tv->onEvent(plain));
    // The full table's cells link as well.
    tv->onOpenFull();
    pump(3);
    ui::Popup *viewer = e.win->topPopup();
    REQUIRE(viewer != nullptr);
    const ui::PointF q = handAt(*viewer, {0, 0, viewer->width(), viewer->height()});
    REQUIRE(q.x >= 0);
    urls.clear();
    ui::Event vdown{ui::EventType::PointerDown, q, viewer->mapToWindow(q)};
    viewer->onEvent(vdown);
    ui::Event vup{ui::EventType::PointerUp, q, vdown.windowPos};
    viewer->onEvent(vup);
    REQUIRE(urls.size() == 1);
    CHECK_STR(urls[0], "https://example.com/paper");
    CHECK(e.win->topPopup() == viewer); // a URL keeps the viewer open
    vdown.button = vup.button = plat::Button::Middle;
    viewer->onEvent(vdown);
    viewer->onEvent(vup);
    CHECK(urls.size() == 2);
    viewer->close();
    pump(2);
}

TEST("blocks: only a left click on a table's pill opens the full table") {
    Env                                   e(false);
    std::vector<std::vector<std::string>> cells{{"*Name*", "Uses"}};
    for (int i = 0; i < 12; ++i)
        cells.push_back({"Cove", "A framework"});
    auto *tv = e.win->root().add<TableView>(e.ctx, cells);
    pump(3);
    REQUIRE(tv->clipped());
    int opened     = 0;
    tv->onOpenFull = [&] { ++opened; };
    // The pill shows on hover.
    auto *hk       = app().platform().testHooks();
    REQUIRE(hk);
    const ui::PointF in = tv->mapToWindow({14, 40});
    hk->injectPointerMove(e.win->native(), {in.x, in.y});
    pump(3);
    // No links in the cells: the hand is over the pill only.
    ui::PointF at{-1, -1};
    for (float y = 1; y < tv->height() && at.x < 0; y += 4)
        for (float x = 1; x < tv->width() && at.x < 0; x += 4)
            if (tv->cursorAt({x, y}) == uint8_t(plat::Cursor::Hand))
                at = tv->mapToWindow({x + 4, y + 4});
    REQUIRE(at.x >= 0);
    hk->injectPointerMove(e.win->native(), {at.x, at.y});
    pump(2);
    for (plat::Button b : {plat::Button::Middle, plat::Button::Right, plat::Button::Left}) {
        CHECK(opened == 0);
        hk->injectButton(e.win->native(), b, true);
        hk->injectButton(e.win->native(), b, false);
        pump(2);
    }
    CHECK(opened == 1);
}

TEST("blocks: the full table is rich; a canvas card names mentions and draws emoji") {
    Env e(false);
    addConv(e.store, {});
    e.store.setCustomEmoji("partyparrot", asset("avatars/mira.png"));
    // The table's pill: every row in the viewer, cells as the message has them.
    std::vector<std::vector<std::string>> cells{{"*Who*", "Says"}};
    for (int i = 0; i < 12; ++i)
        cells.push_back({"<@U2>", ":partyparrot: <https://example.com|site> :smile:"});
    auto *tv = e.win->root().add<TableView>(e.ctx, cells);
    pump(2);
    REQUIRE(tv->onOpenFull);
    tv->onOpenFull();
    pump(3);
    REQUIRE(e.win->topPopup() != nullptr);
    e.win->topPopup()->close();
    pump(2);
    // The canvas preview: the title h1 out, <a>@U…</a> as "@Mira" on the
    // mention colours, :codes: as Unicode or a custom emoji box.
    model::File f;
    f.id    = "FCANVAS";
    f.title = "Plan :smile:";
    CHECK_STR(canvasTitle(e.ctx, f), "Plan \xF0\x9F\x98\x84");
    const std::string html =
        "<div class=\"quip-canvas-content\"><h1 id=\"t\">Plan \xF0\x9F\x98\x84</h1>"
        "<p id=\"a\">Ask <a>@U2</a> about "
        "<img src=\"x\" data-is-slack=\"1\">:smile:</img> and :partyparrot: now</p>"
        "<p id=\"b\"><code>keep :smile: here</code></p></div>";
    std::vector<std::string>   images;
    const text::AttributedText t = canvasPreviewText(e.ctx, html, f, &images);
    CHECK(t.text.find("Plan") == std::string::npos); // the title is the card's header
    CHECK(
        t.text.find("Ask @Mira about \xF0\x9F\x98\x84 and :partyparrot: now") != std::string::npos
    );
    CHECK(t.text.find("keep :smile: here") != std::string::npos); // never inside code
    REQUIRE(images.size() == 1);
    CHECK_STR(images[0], asset("avatars/mira.png"));
    bool chip = false, box = false;
    for (const text::Span &sp : t.spans) {
        const std::string_view piece = std::string_view(t.text).substr(sp.start, sp.end - sp.start);
        if (piece == "@Mira")
            chip = sp.style.background == ui::themed(ui::C::MentionBg) &&
                   sp.style.color == ui::themed(ui::C::MentionText);
        if (piece == ":partyparrot:")
            box = sp.style.inlineBoxId == 1 && sp.style.boxWidth > 0;
    }
    CHECK(chip);
    CHECK(box);
}

TEST("blocks: mentions of me, @here/@channel and my user group are the yellow chip") {
    // The own-mention background; everyone else's mention keeps the blue one.
    Env e(false);
    addConv(e.store, {});
    e.store.setUsergroups({{"S1", "design", "Design", {"U1"}}, {"S2", "ops", "Ops", {"U2"}}});
    const text::AttributedText t =
        richText(e.ctx, "<@U1> <@U2> <!here> <!channel> <!subteam^S1> <!subteam^S2>", {});
    auto bg = [&t](std::string_view piece) {
        for (const text::Span &sp : t.spans)
            if (std::string_view(t.text).substr(sp.start, sp.end - sp.start) == piece)
                return sp.style.background;
        return gfx::Color(0);
    };
    const gfx::Color self = ui::themed(ui::C::MentionSelfBg), other = ui::themed(ui::C::MentionBg);
    CHECK(bg("@Me") == self);
    CHECK(bg("@Mira") == other);
    CHECK(bg("@here") == self);
    CHECK(bg("@channel") == self);
    CHECK(bg("@design") == self);
    CHECK(bg("@ops") == other);
}

TEST("blocks: my mention keywords take the own-mention tint, not in code") {
    Env e(false);
    addConv(e.store, {});
    e.store.setMentionKeywords({"bed"}, {});
    const text::AttributedText t = richText(e.ctx, "back to bed, not bedroom `bed`", {});
    std::vector<std::string>   tinted;
    for (const text::Span &sp : t.spans)
        if (sp.style.background == ui::themed(ui::C::MentionSelfBg))
            tinted.emplace_back(std::string_view(t.text).substr(sp.start, sp.end - sp.start));
    CHECK(tinted == std::vector<std::string>{"bed"}); // the word; not bedroom, not the code
}

TEST("blocks: a table, a canvas card and a selection as rendered (MSGA_TEST_DUMP)") {
    struct CanvasBackend : DownloadingBackend {
        using DownloadingBackend::DownloadingBackend;
        void loadCanvasContent(const std::string &, CanvasHtmlDone done) override {
            app().platform().post([done] {
                done(
                    "<h1>Crit</h1><h2>Action items</h2><p>Ask <a>@U2</a> about the "
                    "skip link :partyparrot: :white_check_mark:</p><p>Then <b>ship</b> it "
                    ":rocket:</p>",
                    {}
                );
            });
        }
    };
    model::Store     store;
    CanvasBackend    backend{store, app().platform()};
    ImageCache       images{app().platform()};
    Context          ctx{app(), store, backend, images};
    plat::WindowDesc d;
    d.size     = {800, 600};
    auto  win  = std::make_unique<ui::Window>(d);
    auto *list = win->root().add<MessageList>(ctx);
    store.setCustomEmoji("partyparrot", asset("avatars/mira.png"));
    const int64_t  t0 = sameDayStart(3600);
    const ConvRef  c  = addConv(store, {});
    model::Message m  = msg(1, t0, "fallback");
    model::Block   tb;
    tb.kind = model::Block::Kind::Table;
    tb.rows.push_back({"*Who*", "Says"});
    for (int i = 0; i < 11; ++i)
        tb.rows.push_back({"<@U2>", "*bold* :partyparrot: <https://example.com|site> :smile:"});
    m.extras().blocks.push_back(tb);
    model::Message m2 = msg(1, t0 + 60, "Selected words here and a mention <@U1>");
    model::File    cv;
    cv.id    = "FCANVAS";
    cv.name  = "crit";
    cv.title = "Crit";
    cv.mime  = "application/vnd.slack-docs";
    m2.extras().files.push_back(cv);
    store.addPage(c, [&] {
        std::vector<model::Message> v;
        v.push_back(std::move(m));
        v.push_back(std::move(m2));
        return v;
    }());
    list->showConversation(c);
    pump(10);
    const char *dir = std::getenv("MSGA_TEST_DUMP");
    for (const auto &it : list->items())
        if (it.ts == (t0 + 60) * 1000000)
            if (auto *row =
                    static_cast<MessageRow *>(list->list().viewFor(int(&it - &list->items()[0]))))
                if (!row->selectionLabels().empty())
                    row->selectionLabels()[0]->selectText(0, 14);
    pump(4);
    if (dir)
        win->dumpFullRepaint(std::string(dir) + "/rich_list.ppm");
    std::vector<std::vector<std::string>> cells = tb.rows;
    REQUIRE(showTableViewer(*win, ctx, cells) != nullptr);
    pump(6);
    if (dir)
        win->dumpFullRepaint(std::string(dir) + "/rich_table_viewer.ppm");
    win.reset();
}

TEST("blocks: a forwarded message's \"Posted in\" jumps to it, a reply in its thread") {
    Env e(false);
    struct Jump {
        ConvRef c;
        Ts      ts, thread;
    };
    std::vector<Jump> jumps;
    e.ctx.openMessage    = [&](ConvRef c, Ts ts, Ts th) { jumps.push_back({c, ts, th}); };
    const int64_t     t0 = sameDayStart(3600);
    model::Attachment root;
    root.msgUnfurl          = true;
    root.linkPreview        = true;
    root.author             = "Mira";
    root.channel            = "C1";
    root.ts                 = model::parseTs("1700000000.000100");
    root.text               = "the root";
    root.link               = "https://acme.slack.com/archives/C1/p1700000000000100";
    model::Attachment reply = root;
    reply.ts                = model::parseTs("1700000000.000200");
    reply.text              = "a reply";
    reply.link =
        "https://acme.slack.com/archives/C1/p1700000000000200?thread_ts=1700000000.000100&cid=C1";
    model::Message m1 = msg(1, t0, "one");
    m1.extras().attachments.push_back(root);
    model::Message m2 = msg(1, t0 + 60, "two");
    m2.extras().attachments.push_back(reply);
    std::vector<model::Message> ms;
    ms.push_back(std::move(m1));
    ms.push_back(std::move(m2));
    const ConvRef c = addConv(e.store, std::move(ms));
    e.list->showConversation(c);
    pump(8);
    const auto click = [&](Ts ts) {
        ui::View *row = e.row(ts);
        REQUIRE(row != nullptr);
        auto *posted = static_cast<RichLabel *>(findLeaf(row, "Posted in #design"));
        REQUIRE(posted != nullptr);
        jumps.clear();
        posted->onLink(1);
        REQUIRE(jumps.size() == 1);
        CHECK(jumps[0].c == c);
    };
    click(t0 * 1000000);
    CHECK(jumps[0].ts == root.ts && jumps[0].thread == 0);
    click((t0 + 60) * 1000000);
    CHECK(jumps[0].ts == reply.ts && jumps[0].thread == root.ts);

    // Right-clicking it offers its permalink, as any other link.
    ui::View *row = e.row(t0 * 1000000);
    REQUIRE(row != nullptr);
    auto *posted = static_cast<RichLabel *>(findLeaf(row, "Posted in #design"));
    REQUIRE(posted != nullptr);
    const auto rects = posted->textLayout()->selectionRects(0, 1);
    REQUIRE(!rects.empty());
    const auto p = posted->mapToWindow(
        {posted->textOrigin().x + rects[0].x + rects[0].w / 2,
         posted->textOrigin().y + rects[0].y + rects[0].h / 2}
    );
    auto *h = app().platform().testHooks();
    h->injectPointerMove(e.win->native(), {p.x, p.y});
    pump(2);
    h->injectButton(e.win->native(), plat::Button::Right, true);
    h->injectButton(e.win->native(), plat::Button::Right, false);
    pump(4);
    auto *menu = static_cast<ui::Menu *>(e.win->topPopup());
    REQUIRE(menu != nullptr);
    const auto &items = menu->items();
    const auto  copy  = std::find_if(items.begin(), items.end(), [](const ui::MenuItem &mi) {
        return mi.id == MessageList::kCopyLinkUrl;
    });
    REQUIRE(copy != items.end());
    menu->setCurrent(int(copy - items.begin()));
    h->injectKey(e.win->native(), plat::Key::Enter, true);
    h->injectKey(e.win->native(), plat::Key::Enter, false);
    pump(2);
    CHECK_STR(clipboard(), "https://acme.slack.com/archives/C1/p1700000000000100");
}

TEST("blocks: a forwarded canvas's card re-binds once its preview is in") {
    struct CanvasBackend : DownloadingBackend {
        using DownloadingBackend::DownloadingBackend;
        void loadCanvasContent(const std::string &, CanvasHtmlDone done) override {
            pending = std::move(done);
        }
        CanvasHtmlDone pending;
    };
    model::Store     store;
    CanvasBackend    backend{store, app().platform()};
    ImageCache       images{app().platform()};
    Context          ctx{app(), store, backend, images};
    plat::WindowDesc d;
    d.size                 = {800, 600};
    auto              win  = std::make_unique<ui::Window>(d);
    auto             *list = win->root().add<MessageList>(ctx);
    const int64_t     t0   = sameDayStart(3600);
    const ConvRef     c    = addConv(store, {});
    model::Attachment un;
    un.msgUnfurl   = true;
    un.linkPreview = true;
    un.author      = "Mira";
    un.channel     = "C1";
    un.ts          = (t0 - 60) * 1000000;
    model::File cv;
    cv.id    = "FCANVAS";
    cv.name  = "crit";
    cv.title = "Crit";
    cv.mime  = "application/vnd.slack-docs";
    un.files.push_back(cv);
    model::Message m = msg(1, t0, "see this");
    m.extras().attachments.push_back(un);
    store.addPage(c, [&] {
        std::vector<model::Message> v;
        v.push_back(std::move(m));
        return v;
    }());
    list->showConversation(c);
    pump(10);
    REQUIRE(bool(backend.pending)); // the card asked for its preview
    const int binds = list->rowBinds();
    backend.pending("<h1>Crit</h1><p>Action items</p>", {});
    pump(4);
    CHECK(list->rowBinds() > binds);
    win.reset();
}

TEST("blocks: a bot card's mrkdwn title, Show more and its own buttons (MSGA_TEST_DUMP)") {
    // Outlook Calendar's reminder: the title holds dates and a link, the
    // long text folds, the second attachment is only its button.
    model::Store       store;
    DownloadingBackend backend{store, app().platform()};
    ImageCache         images{app().platform()};
    Context            ctx{app(), store, backend, images};
    plat::WindowDesc   d;
    d.size                 = {800, 600};
    auto              win  = std::make_unique<ui::Window>(d);
    auto             *list = win->root().add<MessageList>(ctx);
    const int64_t     t0   = sameDayStart(3600);
    const ConvRef     c    = addConv(store, {});
    model::Message    m    = msg(1, t0, "");
    model::Attachment a;
    a.color   = "#3AA3E3";
    a.pretext = ":loudspeaker: _1 minute until this event:_";
    a.author  = "Every weekday";
    a.title   = "<!date^1791184500^{time}|10:15 AM> - <!date^1791185400^{time}|10:30 AM> "
                "<https://outlook.office365.com/owa/?itemid=X&amp;path=/calendar/item|Stand-Up>";
    a.text    = "*Where:* Room 4\n*Guests:* <mailto:a@b.se|a@b.se> _(organizer)_, B, C\n"
                "*What:* Google Meet\nType : Video\nJoin Meeting : <https://meet.google.com/x>\n"
                " \nType : Phone\nPIN : 463247662";
    m.extras().attachments.push_back(a);
    m.extras().attachments.push_back({});
    model::Button b;
    b.label      = "Join Google Meet Meeting";
    b.url        = "https://meet.google.com/x";
    b.style      = model::Button::Style::Primary;
    b.attachment = 2;
    m.extras().buttons.push_back(b);
    store.addPage(c, [&] {
        std::vector<model::Message> v;
        v.push_back(std::move(m));
        return v;
    }());
    list->showConversation(c);
    pump(10);
    std::string                      shown;
    const prim::Fn<void(ui::View *)> walk = [&](ui::View *v) {
        shown += v->accessibleName() + "\n";
        for (size_t i = 0; i < v->childCount(); ++i)
            walk(v->child(i));
    };
    walk(&win->root());
    CHECK(shown.find("<!date") == std::string::npos);
    CHECK(shown.find("Stand-Up") != std::string::npos);
    CHECK(shown.find("Show more") != std::string::npos);
    CHECK(shown.find("PIN") == std::string::npos); // folded
    CHECK(shown.find("Join Google Meet Meeting") != std::string::npos);
    if (const char *dir = std::getenv("MSGA_TEST_DUMP"))
        win->dumpFullRepaint(std::string(dir) + "/bot_card.ppm");
    win.reset();
}

TEST("actions: right clicking a link button offers the button's URL") {
    Env            e(false);
    const int64_t  t0 = sameDayStart(3600);
    const Ts       ts = t0 * 1000000;
    model::Message m  = msg(1, t0, "see <https://text.test|the text link>");
    model::Button  b;
    b.label = "Open in admin";
    b.url   = "https://button.test/admin";
    b.style = model::Button::Style::Primary;
    m.extras().buttons.push_back(b);
    std::vector<model::Message> ms;
    ms.push_back(std::move(m));
    const ConvRef ch = addConv(e.store, std::move(ms));
    e.list->showConversation(ch);
    pump(10);
    ui::View *label = findLeaf(e.row(ts), "Open in admin");
    REQUIRE(label != nullptr);
    auto           *button = label->parent(); // the BotButton
    const ui::RectF r      = button->windowRect();
    auto           *h      = app().platform().testHooks();
    h->injectPointerMove(e.win->native(), {r.x + r.w / 2, r.y + r.h / 2});
    pump(2);
    h->injectButton(e.win->native(), plat::Button::Right, true);
    h->injectButton(e.win->native(), plat::Button::Right, false);
    pump(4);
    auto *menu = static_cast<ui::Menu *>(e.win->topPopup());
    REQUIRE(menu != nullptr);
    // The message menu plus the button's link items; "Copy link address"
    // copies the button's URL, and the text's link isn't offered beside it.
    const auto &items = menu->items();
    CHECK(std::none_of(items.begin(), items.end(), [](const ui::MenuItem &mi) {
        return mi.id == MessageList::kCopyLinkInText;
    }));
    const auto item = std::find_if(items.begin(), items.end(), [](const ui::MenuItem &mi) {
        return mi.id == MessageList::kCopyLinkUrl;
    });
    REQUIRE(item != items.end());
    menu->setCurrent(int(item - items.begin()));
    h->injectKey(e.win->native(), plat::Key::Enter, true);
    h->injectKey(e.win->native(), plat::Key::Enter, false);
    pump(2);
    CHECK_STR(clipboard(), "https://button.test/admin");
}

TEST("blocks: a remove preview on my own message goes to the backend") {
    struct RemovingBackend : DownloadingBackend {
        using DownloadingBackend::DownloadingBackend;
        int          removed = -1;
        Capabilities capabilities() const override {
            Capabilities c  = DownloadingBackend::capabilities();
            c.removePreview = true;
            return c;
        }
        void deleteAttachment(ConvRef c, Ts ts, int id, Done done) override {
            removed = id;
            _store.updateMessage(c, ts, [](model::Message &m) { m.extra->attachments.clear(); });
            app().platform().post([done] { done(true, {}); });
        }
    };
    model::Store     store;
    RemovingBackend  backend{store, app().platform()};
    ImageCache       images{app().platform()};
    Context          ctx{app(), store, backend, images};
    plat::WindowDesc d;
    d.size                 = {800, 600};
    auto              win  = std::make_unique<ui::Window>(d);
    auto             *list = win->root().add<MessageList>(ctx);
    model::Message    m    = msg(0, base::nowSecs() - 60, "https://example.com");
    model::Attachment a;
    a.linkPreview = true;
    a.title       = "Example";
    m.extras().attachments.push_back(a);
    const Ts      ts = m.ts;
    const ConvRef c  = addConv(store, {});
    store.addPage(c, [&] {
        std::vector<model::Message> v;
        v.push_back(std::move(m));
        return v;
    }());
    list->showConversation(c);
    pump(6);
    CHECK(list->removesPreviewServerSide(*store.findMessage(c, ts)));
    list->dismissAttachment(ts, 0);
    REQUIRE(until([&] { return backend.removed == 1; }));
    pump(4);
    CHECK(store.findMessage(c, ts)->attachments().empty());
    win.reset();
}

TEST("threads: Hide thread drops the reply bar, the message stays; Show thread brings it back") {
    using M = MessageList;
    Env                         e(false);
    const int64_t               t0 = base::nowSecs() - 3 * 86400, t1 = base::nowSecs() - 3600;
    std::vector<model::Message> ms;
    ms.push_back(msg(1, t0, "the agent's long run"));
    ms.push_back(msg(1, t1, "today"));
    const ConvRef  c    = addConv(e.store, std::move(ms));
    const Ts       root = t0 * 1000000;
    model::Message r    = msg(1, t0 + 60, "a reply");
    r.threadTs          = root;
    e.store.addMessage(c, std::move(r));
    e.list->showConversation(c);
    pump();
    e.list->scrollToMessage(root, false, false);
    pump(6);
    const size_t items = e.list->items().size();
    const auto   bar   = [&] {
        ui::View *row = e.row(root);
        return row && findLeaf(row, "1 reply") != nullptr;
    };
    REQUIRE(bar());
    // Only a thread with replies offers it, after Mute thread.
    CHECK(
        menuLabels(e.list->menuItems(root)).find("Mute thread|Hide thread|") != std::string::npos
    );
    CHECK(menuLabels(e.list->menuItems(t1 * 1000000)).find("Hide thread") == std::string::npos);

    // Hidden: the message stays where it was, without its reply bar, and its
    // menu says Show thread.
    e.list->runMenuAction(root, M::kHideThread);
    pump(4);
    CHECK(e.store.threadHidden(c, root));
    CHECK(e.list->items().size() == items);
    CHECK(e.row(root) != nullptr);
    CHECK_FALSE(bar());
    CHECK(
        menuLabels(e.list->menuItems(root)).find("Mute thread|Show thread|") != std::string::npos
    );
    // A reaction or an edit doesn't bring it back.
    e.store.updateMessage(c, root, [](model::Message &m) { m.text = "edited"; });
    pump(4);
    CHECK_FALSE(bar());

    // Show thread: the bar is back.
    e.list->runMenuAction(root, M::kShowThread);
    pump(4);
    CHECK_FALSE(e.store.threadHidden(c, root));
    CHECK(bar());

    // Hidden again; a newer reply (mine too) brings it back by itself.
    e.list->runMenuAction(root, M::kHideThread);
    pump(4);
    CHECK_FALSE(bar());
    model::Message mine = msg(0, t1 + 20, "back to it");
    mine.threadTs       = root;
    e.store.addMessage(c, std::move(mine));
    pump(4);
    CHECK_FALSE(e.store.threadHidden(c, root));
    CHECK(findLeaf(e.row(root), "2 replies") != nullptr);

    // In the thread panel, any of its messages hides the thread.
    e.list->showThread(c, root);
    pump();
    const Ts reply = (t0 + 60) * 1000000;
    CHECK(menuLabels(e.list->menuItems(reply)).find("Hide thread") != std::string::npos);
    e.list->runMenuAction(reply, M::kHideThread);
    CHECK(e.store.threadHidden(c, root));
    CHECK(menuLabels(e.list->menuItems(root)).find("Show thread") != std::string::npos);
}

TEST("threads: inline, the reply bar opens the replies under the message, and closes them") {
    Env e(true);
    e.ctx.threadsInline = true;
    e.list->setThreadsInline(true);
    const ConvRef c = e.conv("C0DESIGN");
    e.list->showConversation(c);
    pump(8);
    Ts root = 0;
    for (const model::Message &m : e.store.conversation(c).messages)
        if (m.replyCount > 0)
            root = m.ts;
    REQUIRE(root != 0);
    e.list->scrollToMessage(root, false, false);
    pump(6);
    e.list->replyBarClicked(root);
    CHECK(e.list->inlineOpen(root) && e.list->threadOpen(root));
    REQUIRE(until([&] { return e.store.replies(c, root) != nullptr; }));
    pump(8);
    ui::View *row = e.row(root);
    REQUIRE(row != nullptr);
    CHECK(findLeaf(row, "Reply to thread") != nullptr);
    CHECK(findLeaf(row, "Close thread") != nullptr);
    CHECK(e.threads.empty()); // no panel
    dump(e, "inline");
    e.list->replyBarClicked(root);
    pump(4);
    CHECK_FALSE(e.list->inlineOpen(root));
    row = e.row(root);
    REQUIRE(row != nullptr);
    CHECK(findLeaf(row, "Reply to thread") == nullptr);
}

TEST("threads: in a narrow column the reply bar keeps its count on one line") {
    Env           e(true);
    const ConvRef c = e.conv("C0DESIGN");
    e.list->showConversation(c);
    pump(8);
    Ts root = 0;
    for (const model::Message &m : e.store.conversation(c).messages)
        if (m.replyCount > 1)
            root = m.ts;
    REQUIRE(root != 0);
    e.win->native().setSize({380, 600});
    e.list->scrollToMessage(root, false, false);
    pump(8);
    ui::View *row = e.row(root);
    REQUIRE(row != nullptr);
    ui::View *count = findLeaf(row, " replies");
    REQUIRE(count != nullptr);
    CHECK(count->height() < 24); // one line, not a word broken over three
    const ui::RectF cr = count->windowRect(), br = count->parent()->windowRect();
    CHECK(cr.x + cr.w <= br.x + br.w + 0.5f); // inside the bar
}

TEST("blocks: the canvas section diff writes only what changed") {
    using namespace screens::canvas;
    const std::string html =
        "<div class=\"quip-canvas-content\"><h1 id=\"t\">Title</h1>"
        "<p id=\"a\">One</p><h2 id=\"b\">Two</h2>"
        "<div data-section-style='5'><ul id='c'><li id='c1'>x</li><li id='c2'>y</li></ul></div>"
        "<blockquote><p id='q'>quoted</p></blockquote><p id=\"d\">Four <b>bold</b></p></div>";
    std::vector<Chunk> base;
    REQUIRE(baseChunks(html, {"Title"}, &base));
    REQUIRE(base.size() == 5);
    CHECK_STR(base[0].md, "One");
    CHECK_STR(base[2].md, "- x\n- y");
    CHECK(base[3].fragile && base[2].id == "c");
    CHECK_STR(base[4].md, "Four **bold**");
    std::vector<Change> ops;
    // Unchanged: nothing.
    REQUIRE(
        diff(base, documentChunks("One\n\n## Two\n\n- x\n- y\n\n> quoted\n\nFour **bold**"), &ops)
    );
    CHECK(ops.empty());
    // A paragraph edited, one inserted after it, the list removed.
    REQUIRE(diff(base, documentChunks("One!\n\nNew\n\n## Two\n\n> quoted\n\nFour **bold**"), &ops));
    REQUIRE(ops.size() == 3);
    CHECK(
        ops[0].op == Change::Op::InsertAfter && ops[0].sectionId == "a" && ops[0].markdown == "New"
    );
    CHECK(ops[1].op == Change::Op::ReplaceSection && ops[1].sectionId == "a");
    CHECK(ops[2].op == Change::Op::DeleteSection && ops[2].sectionId == "c");
    // The quote touched: the whole document instead.
    CHECK_FALSE(
        diff(base, documentChunks("One\n\n## Two\n\n- x\n- y\n\n> changed\n\nFour **bold**"), &ops)
    );
}

TEST("blocks: a huddle row says who, how many and how long in one sentence") {
    model::Store st;
    model::User  u;
    u.id                       = "UME";
    u.name                     = "me";
    st.me                      = st.addUser(u);
    u.id                       = "UMIRA";
    u.name                     = "mira";
    u.displayName              = "Mira";
    const model::UserRef mira  = st.addUser(u);
    u.id                       = "UJONAS";
    u.displayName              = "Jonas";
    const model::UserRef jonas = st.addUser(u);
    u.id                       = "UKAI";
    u.displayName              = "Kai";
    const model::UserRef kai   = st.addUser(u);
    model::Huddle        h;
    CHECK_STR(screens::huddleSummaryText(st, h), "The huddle is waiting for people to join.");
    h.attendees = {mira};
    CHECK_STR(screens::huddleSummaryText(st, h), "Mira is in the huddle.");
    h.attendees = {mira, st.me};
    CHECK_STR(screens::huddleSummaryText(st, h), "You and Mira are in the huddle.");
    h.ended     = true;
    h.startSec  = 1000;
    h.endSec    = 1000 + 65 * 60;
    h.attendees = {mira};
    CHECK_STR(screens::huddleSummaryText(st, h), "Mira was in the huddle for 1h 5m.");
    h.endSec    = 1000 + 20;
    h.attendees = {mira, jonas, kai, st.me};
    CHECK_STR(
        screens::huddleSummaryText(st, h), "You, Mira and 2 others were in the huddle for 1m."
    );
    h.startSec  = 0;
    h.attendees = {mira, jonas};
    CHECK_STR(screens::huddleSummaryText(st, h), "Mira and Jonas were in the huddle.");
    h.attendees.clear();
    CHECK_STR(screens::huddleSummaryText(st, h), "Nobody joined the huddle.");
}

TEST("blocks: a call card says when it started and who is in it") {
    model::Store st;
    model::User  u;
    u.id                      = "UME";
    u.name                    = "me";
    st.me                     = st.addUser(u);
    u.id                      = "UMIRA";
    u.name                    = "mira";
    u.displayName             = "Mira";
    const model::UserRef mira = st.addUser(u);
    model::Call          c;
    c.startSec    = 1000;
    c.peopleKnown = true;
    CHECK_STR(screens::callStartedText(c, 1000 + 7 * 60 + 5), "Started 7 minutes ago");
    CHECK_STR(screens::callStartedText(c, 1010), "Started just now");
    CHECK_STR(screens::callStatusText(st, c), "Waiting for people to join");
    c.people = {mira};
    CHECK_STR(screens::callStatusText(st, c), "Mira is in the call");
    c.people = {st.me, mira};
    CHECK_STR(screens::callStatusText(st, c), "You and Mira are in the call");
    CHECK(screens::callAvatarAlpha(c) == 1.f);
    // Ended: how long it lasted, and who was in it, their avatars faded.
    c.ended = true;
    CHECK(screens::callAvatarAlpha(c) < 1.f);
    c.endSec = 1000 + 12 * 60;
    CHECK_STR(screens::callStartedText(c, 5000), "Ended \xC2\xB7 lasted 12m");
    CHECK_STR(screens::callStatusText(st, c), "You and Mira were in the call");
    c.people = {mira};
    CHECK_STR(screens::callStatusText(st, c), "Mira was in the call");
    c.people.clear();
    CHECK_STR(screens::callStatusText(st, c), "");
}

TEST("blocks: a call card leaves out what the call didn't say") {
    model::Store st;
    model::Call  c; // a provider that sent nothing but the call
    c.id = "call";
    // No start: no age line; no participants list: no "Waiting…" either.
    CHECK_STR(screens::callStartedText(c, 5000), "");
    CHECK_STR(screens::callStatusText(st, c), "");
    // An empty list is news: nobody yet.
    c.peopleKnown = true;
    CHECK_STR(screens::callStatusText(st, c), "Waiting for people to join");
    // Ended without times: just "Ended".
    c.ended = true;
    CHECK_STR(screens::callStartedText(c, 5000), "Ended");
}

// ── Inline audio player ─────────────────────────────────────────────────────

namespace {

// plat's player, scripted: loads on the next turn, plays a 3 s clip.
struct FakePlayer final : plat::audio::Player {
    struct Log {
        std::vector<std::string> loaded;
        bool                     playing = false;
        int64_t                  pos = 0, seekedTo = -1;
    };
    explicit FakePlayer(Log &l) : log(l) {}
    void load(const std::string &path) override {
        log.loaded.push_back(path);
        app().platform().post([this, alive = std::weak_ptr<char>(alive)] {
            if (!alive.expired() && onLoaded)
                onLoaded();
        });
    }
    void                  play() override { log.playing = true; }
    void                  pause() override { log.playing = false; }
    void                  seek(int64_t ms) override { log.pos = log.seekedTo = ms; }
    void                  stop() override { log.playing = false; }
    int64_t               positionMs() const override { return log.pos; }
    int64_t               durationMs() const override { return 3000; }
    Log                  &log;
    std::shared_ptr<char> alive = std::make_shared<char>(0);
};

media::AudioPlayer::State audioState(const media::AudioPlayer &p) {
    return p.status().state;
}

// The voice note in #random (the fixture's slack_audio file) and its card.
struct AudioEnv : Env {
    FakePlayer::Log    log;
    media::AudioPlayer player{app().platform()};
    ConvRef            random = model::kNoConv;
    Ts                 ts     = 0;
    model::File        file;

    AudioEnv() : Env(true) {
        player.playerFactory = [this] { return std::make_unique<FakePlayer>(log); };
        ctx.audio            = &player;
        ctx.window           = win.get();
        random               = conv("C0RANDOM");
        for (const model::Message &m : store.conversation(random).messages)
            for (const model::File &f : m.files())
                if (f.subtype == "slack_audio") {
                    ts   = m.ts;
                    file = f;
                }
        list->showConversation(random);
        pump(10);
    }
    // The cards observe the player: the views go first (Env's destructor
    // would run only after the player is gone).
    ~AudioEnv() { win.reset(); }
    ui::View *card() {
        list->scrollToMessage(ts, false, false);
        pump(6);
        ui::View *r = row(ts);
        return r ? findNamed(r, file.name) : nullptr;
    }
};

} // namespace

TEST("audio: a voice clip is a card: size, transcript line, play / pause / seek") {
    AudioEnv e;
    REQUIRE(e.ts != 0);
    ui::View *card = e.card();
    REQUIRE(card != nullptr);
    // 380 wide (the list is wide enough), 88 + the 26-px transcript line.
    CHECK(card->width() == kAudioCardMaxW);
    CHECK(card->height() == kAudioCardH + kAudioTranscriptH);
    CHECK(findNamed(card, "View transcript") != nullptr);
    CHECK(findByTooltip(card, "Transcribe with AI") != nullptr);

    // Play: a local file plays as it is (no download); then pause, resume.
    auto *play = static_cast<ui::Clickable *>(findNamed(card, "Play"));
    REQUIRE(play != nullptr);
    play->activate();
    CHECK(audioState(e.player) == media::AudioPlayer::State::Loading);
    REQUIRE(until([&] { return audioState(e.player) == media::AudioPlayer::State::Playing; }));
    REQUIRE(e.log.loaded.size() == 1);
    CHECK_STR(e.log.loaded[0], e.file.path);
    CHECK(e.log.playing);
    CHECK(model::jobs().count() == 0);
    card = e.card();
    REQUIRE(card != nullptr);
    CHECK(findNamed(card, "Pause") != nullptr);
    // The position ticks in.
    e.log.pos = 1200;
    REQUIRE(until([&] { return e.player.status().positionMs == 1200; }, 1000));
    // A click anywhere on the card pauses; again resumes.
    static_cast<ui::Clickable *>(card)->activate();
    CHECK(audioState(e.player) == media::AudioPlayer::State::Paused);
    CHECK_FALSE(e.log.playing);
    static_cast<ui::Clickable *>(card)->activate();
    CHECK(audioState(e.player) == media::AudioPlayer::State::Playing);
    // Seek: press on the bar, release; lands where released.
    ui::Event down{ui::EventType::PointerDown};
    down.pos = {18 + 10, 62};
    CHECK(card->onEvent(down));
    ui::Event up{ui::EventType::PointerUp};
    up.pos = {card->width() / 2, 62};
    CHECK(card->onEvent(up));
    CHECK(e.log.seekedTo > 0 && e.log.seekedTo < 3000);
    // Ended → shows the length; a click restarts from 0.
    e.log.playing = false;
    e.player.stop();
    CHECK(audioState(e.player) == media::AudioPlayer::State::Idle);
}

TEST("audio: a remote clip downloads once into the audio cache as a job; one plays at a time") {
    Env                e(false);
    FakePlayer::Log    log;
    media::AudioPlayer player(app().platform());
    player.playerFactory = [&] { return std::make_unique<FakePlayer>(log); };
    e.ctx.audio          = &player;
    model::File a;
    a.id          = "FA1";
    a.name        = "voice-note.mp3";
    a.mime        = "audio/mpeg";
    a.path        = "https://files.test/audio/voice-note.mp3";
    a.durationMs  = 3000;
    model::File b = a;
    b.id          = "FB2";
    toggleAudio(e.ctx, a);
    CHECK(audioState(player) == media::AudioPlayer::State::Loading);
    REQUIRE(model::jobs().count() == 1);
    CHECK_STR(model::jobs().descriptions()[0], "Downloading voice-note.mp3");
    REQUIRE(until([&] { return audioState(player) == media::AudioPlayer::State::Playing; }));
    CHECK(model::jobs().count() == 0);
    REQUIRE(e.backend.asked.size() == 1);
    const std::string cached = e.backend.asked[0].to;
    CHECK(cached.find("/audio/FA1-") != std::string::npos);
    CHECK(str::endsWith(cached, ".mp3"));
    CHECK(file::size(cached) > 0);
    CHECK_STR(log.loaded.back(), cached);
    // Another clip takes over: the first goes back to idle.
    std::vector<std::string> changed;
    const auto obs = player.observe([&](const std::string &k) { changed.push_back(k); });
    toggleAudio(e.ctx, b);
    CHECK(player.isCurrent("FB2"));
    CHECK(std::find(changed.begin(), changed.end(), "FA1") != changed.end());
    REQUIRE(until([&] { return audioState(player) == media::AudioPlayer::State::Playing; }));
    // Back to the first: already on disk, no second download.
    toggleAudio(e.ctx, a);
    REQUIRE(until([&] { return audioState(player) == media::AudioPlayer::State::Playing; }));
    CHECK(e.backend.asked.size() == 2);
    player.unobserve(obs);
    // A failed download says so on the card.
    model::File gone = a;
    gone.id          = "FGONE";
    gone.path        = "https://files.test/nope.mp3";
    toggleAudio(e.ctx, gone);
    REQUIRE(until([&] { return audioState(player) == media::AudioPlayer::State::Error; }));
    CHECK_STR(player.status().error, "Download failed");
    file::remove(cached);
}

TEST("audio: View transcript shows Slack's line; Transcribe with AI replaces it") {
    const std::string &base = fakellm::server();
    if (base.empty()) {
        std::printf("skip: no python3 for the fake AI provider\n");
        return;
    }
    fakellm::ctl(app().platform(), "POST", "/_ctl/reset");
    llm::Service ai(app().platform()); // outlives the cards that observe it
    AudioEnv     e;
    e.ctx.ai       = &ai;
    ui::View *card = e.card();
    REQUIRE(card != nullptr);

    // Slack's transcript (no cues in the fixture): the preview line.
    static_cast<ui::Clickable *>(findNamed(card, "View transcript"))->activate();
    ui::Popup *dlg = e.win->topPopup();
    REQUIRE(dlg != nullptr);
    CHECK(findNamed(dlg, "Transcript (auto-generated)") != nullptr);
    CHECK(findNamed(dlg, "Okay so the queue is about twenty people") != nullptr);
    CHECK(findNamed(dlg, "Ravi") != nullptr); // "Ravi … at 12:48"
    static_cast<ui::Dialog *>(dlg)->reject();
    pump(4);

    // No speech-to-text provider: the dialog says so, nothing is fetched.
    auto *tb = static_cast<ui::Clickable *>(findByTooltip(card, "Transcribe with AI"));
    REQUIRE(tb != nullptr);
    tb->activate();
    dlg = e.win->topPopup();
    REQUIRE(dlg != nullptr);
    CHECK(findNamed(dlg, "Transcription needs an AI provider.") != nullptr);
    static_cast<ui::Dialog *>(dlg)->reject();
    pump(4);
    ai.setProviders({llm::fromSettings("anthropic", "Anthropic", "", "k", "", "")}, "anthropic");
    tb->activate();
    dlg = e.win->topPopup();
    REQUIRE(dlg != nullptr);
    CHECK(findNamed(dlg, "Anthropic does not support speech-to-text.") != nullptr);
    static_cast<ui::Dialog *>(dlg)->reject();
    pump(4);

    // An OpenAI-compatible server beside the Anthropic default transcribes.
    ai.setProviders(
        {llm::fromSettings("anthropic", "Anthropic", "", "k", "", ""),
         llm::fromSettings("custom-1", "Fake", base + "/v1", "", "m", "")},
        "anthropic"
    );
    tb->activate();
    dlg = e.win->topPopup();
    REQUIRE(dlg != nullptr);
    CHECK(findNamed(dlg, "transcribed by Fake") != nullptr);
    CHECK(findNamed(dlg, "Loading") != nullptr);
    REQUIRE(
        until([&] { return findNamed(dlg, "um so the deploy is uh ready") != nullptr; }, 10000)
    );
    CHECK(ai.transcriber().cached(e.file.id) != nullptr);
    // Adopted: the Store keeps it, and the card shows it in Slack's place.
    REQUIRE(e.store.aiTranscript(e.file.id) != nullptr);
    CHECK_STR(e.store.aiTranscript(e.file.id)->by, "Fake");
    static_cast<ui::Dialog *>(dlg)->reject();
    pump(6);
    card = e.card();
    REQUIRE(card != nullptr);
    static_cast<ui::Clickable *>(findNamed(card, "View transcript"))->activate();
    dlg = e.win->topPopup();
    REQUIRE(dlg != nullptr);
    CHECK(findNamed(dlg, "um so the deploy is uh ready") != nullptr);
    CHECK(findNamed(dlg, "transcribed by Fake") != nullptr);
    static_cast<ui::Dialog *>(dlg)->reject();
    pump(4);

    json::Document log;
    REQUIRE(log.parse(fakellm::ctl(app().platform(), "GET", "/_ctl/log").body, nullptr));
    REQUIRE(log.root().size() == 1);
    const std::string body(log.root()[0]["body"].str());
    CHECK(body.find("filename=\"" + e.file.id + ".mp3\"") != std::string::npos);
    CHECK(body.find("Content-Type: audio/mpeg") != std::string::npos);
    CHECK(body.find("whisper-1") != std::string::npos);
}

TEST("audio: WebVTT cues and duration labels") {
    const auto cues = parseVtt(
        "\xEF\xBB\xBFWEBVTT\r\n\r\n1\r\n00:00:01.500 --> 00:00:03.000\r\n- <v Mira>Hello</v>\r\n"
        "there\r\n\r\n01:02.250 --> 01:04.000\n- Second <i>cue</i>\n\nbad --> line\nx\n"
    );
    REQUIRE(cues.size() == 2);
    CHECK(cues[0] == (VttCue{1500, "Hello there"}));
    CHECK(cues[1] == (VttCue{62250, "Second cue"}));
    CHECK_STR(formatDuration(4980), "0:04");
    CHECK_STR(formatDuration(4980, true), "0:05");
    CHECK_STR(formatDuration(754000), "12:34");
    CHECK_STR(formatDuration(3723000), "1:02:03");
    CHECK_STR(media::AudioPlayer::extensionOf("https://f/x/Clip.MP3?t=1"), "mp3");
    CHECK_STR(media::AudioPlayer::extensionOf("voice note"), "");
}

TEST("audio: playback ticks reshape nothing but a changed time label") {
    AudioEnv e;
    REQUIRE(e.ts != 0);
    ui::View *card = e.card();
    REQUIRE(card != nullptr);
    auto *play = static_cast<ui::Clickable *>(findNamed(card, "Play"));
    REQUIRE(play != nullptr);
    play->activate();
    REQUIRE(until([&] { return audioState(e.player) == media::AudioPlayer::State::Playing; }));
    card = e.card();
    REQUIRE(card != nullptr);
    e.log.pos = 1200;
    REQUIRE(until([&] { return e.player.status().positionMs == 1200; }, 1000));
    gfx::Bitmap  bmp(int(card->width()) + 1, int(card->height()) + 1);
    gfx::Painter p(bmp.view(), 1.f);
    card->paint(p);
    const size_t warm = audioCardLayoutBuilds();
    // The same second, painted again and again (the player's 200 ms ticks).
    for (int i = 0; i < 5; ++i)
        card->paint(p);
    CHECK(audioCardLayoutBuilds() == warm);
    // A new second: the time label alone is shaped again (maybe already by
    // the window's own repaint), once.
    e.log.pos = 2200;
    REQUIRE(until([&] { return e.player.status().positionMs == 2200; }, 1000));
    card->paint(p);
    card->paint(p);
    CHECK(audioCardLayoutBuilds() == warm + 1);
    e.log.playing = false;
    e.player.stop();
}

TEST("audio: View transcript opens the dialog and shows the plain transcript") {
    AudioEnv e;
    REQUIRE(e.ts != 0);
    ui::View *card = e.card();
    REQUIRE(card != nullptr);
    auto *link = static_cast<ui::Clickable *>(findNamed(card, "View transcript"));
    REQUIRE(link != nullptr);
    link->activate(); // openTranscript: f.transcriptVtt is empty, the sync setText() path
    pump(2);
    ui::Popup *popup = e.win->topPopup();
    REQUIRE(popup != nullptr);
    ui::View *body = findNamed(popup, e.file.transcript);
    CHECK(body != nullptr);
}

// Regression test: with no window, the dialog's view tree used to be
// freed while _scroll/_copy still pointed into it. Only a context without
// a window takes this path: the shell clears its views before it drops
// ctx.window, so no click reaches it there. ASan catches the regression.
TEST(
    "audio: View transcript with no window keeps its view tree alive instead of "
    "using it after it is freed"
) {
    AudioEnv e;
    REQUIRE(e.ts != 0);
    ui::View *card = e.card();
    REQUIRE(card != nullptr);
    auto *link = static_cast<ui::Clickable *>(findNamed(card, "View transcript"));
    REQUIRE(link != nullptr);
    e.ctx.window = nullptr; // the orphan path
    link->activate();       // openTranscript -> TranscriptDialog::open -> setText -> setBody
    e.ctx.window = e.win.get();
}

TEST("emoji: a new one's name is one both services take, not one already in use") {
    model::Store st;
    st.setCustomEmoji("partyparrot", "https://x/p.gif");
    CHECK(emojiNameProblem(st, "party_cat").empty());
    CHECK(emojiNameProblem(st, "a-b_c9").empty());
    CHECK_FALSE(emojiNameProblem(st, "").empty());
    CHECK_FALSE(emojiNameProblem(st, "Party").empty());     // upper case
    CHECK_FALSE(emojiNameProblem(st, "party cat").empty()); // a space
    CHECK_FALSE(emojiNameProblem(st, "parté").empty());     // not ASCII
    CHECK_FALSE(emojiNameProblem(st, std::string(65, 'a')).empty());
    CHECK(emojiNameProblem(st, std::string(64, 'a')).empty());
    CHECK_FALSE(emojiNameProblem(st, "partyparrot").empty()); // the workspace's
    CHECK_FALSE(emojiNameProblem(st, "tada").empty());        // a standard one
    // From a file's name: lower case, spaces as "-", the rest dropped.
    CHECK_STR(emojiNameFromFile("/tmp/Party Cat!.GIF"), "party-cat");
    CHECK_STR(emojiNameFromFile("C:/pics/blob_dance.png"), "blob_dance");
    CHECK_STR(emojiNameFromFile("/tmp/.hidden"), "hidden");
    CHECK(emojiNameFromFile("/tmp/" + std::string(80, 'x') + ".png").size() == 64);
    // A refusal in words, whichever service's shape it comes in.
    const std::string big = emojiUploadError("api.emoji.create.too_large.app_error");
    CHECK(big.find("too big") != std::string::npos);
    CHECK_STR(emojiUploadError("resized_but_still_too_large"), big); // Slack
    const std::string taken = emojiUploadError("error_name_taken");
    CHECK_STR(taken, "That name is already taken.");
    CHECK_STR(emojiUploadError("api.emoji.create.duplicate.app_error"), taken);
    CHECK(
        emojiUploadError("api.context.permissions.app_error").find("permission") !=
        std::string::npos
    );
#ifdef MSGA_MULTIBACKEND
    CHECK(emojiUploadError("api.emoji.disabled.app_error").find("turned off") != std::string::npos);
#endif
    CHECK(emojiUploadError("model.emoji.name.app_error").find("lowercase") != std::string::npos);
    // Not one it knows: the raw error, so it can still be looked up.
    CHECK(emojiUploadError("something_new").find("something_new") != std::string::npos);
}

TEST("emoji: a new one is a picture of a kind msga shows, its bytes as its name says") {
    CHECK(emojiFileProblem(asset("gifs/bouncing-ball.gif")).empty());
    CHECK(emojiFileProblem(asset("avatars/mira.png")).empty());
    CHECK_FALSE(emojiFileProblem(asset("fixture.json")).empty()); // not a picture
    CHECK_FALSE(emojiFileProblem("/no/such/file.png").empty());
    // Far past what either service takes: refused before it's read whole.
    const std::string dir = base::test::makeTempDir("emoji-file");
    std::string       huge;
    REQUIRE(file::readAll(asset("avatars/mira.png"), &huge));
    huge.resize(17u << 20);
    const std::string big = file::join(dir, "big.png");
    REQUIRE(file::writeAtomic(big, huge));
    CHECK(emojiFileProblem(big).find("too big") != std::string::npos);
    // A GIF named .png: its bytes say otherwise.
    std::string gif;
    REQUIRE(file::readAll(asset("gifs/bouncing-ball.gif"), &gif));
    const std::string renamed = file::join(dir, "ball.png");
    REQUIRE(file::writeAtomic(renamed, gif));
    CHECK_FALSE(emojiFileProblem(renamed).empty());
    // WebP: only where this build decodes it.
#ifdef MSGA_GFX_WEBP
    CHECK(emojiFileProblem(asset("webp/two-frame-anim.webp")).empty());
#else
    CHECK_FALSE(emojiFileProblem(asset("webp/two-frame-anim.webp")).empty());
#endif
    // The dialog says why in place of the preview; Upload stays off.
    Env        e(false);
    ui::Popup *d = showAddEmojiDialog(e.ctx, *e.win, renamed);
    pump(2);
    auto *upload = static_cast<ui::Clickable *>(findNamed(d, "Upload"));
    REQUIRE(upload != nullptr);
    CHECK_FALSE(upload->enabled());
    d->close();
    pump(2);
    file::removeTree(dir);
}

TEST("emoji: the picker offers adding one where the workspace can take one") {
    struct Hidden : fake::FakeBackend {
        using fake::FakeBackend::FakeBackend;
        EmojiUpload emojiUpload() const override { return {}; }
    };
    struct Blocked : fake::FakeBackend {
        using fake::FakeBackend::FakeBackend;
        EmojiUpload emojiUpload() const override { return {true, "turned off here"}; }
    };
    model::Store st;
    ImageCache   images{app().platform()};
    {
        Hidden      be{st, app().platform()};
        Context     ctx{app(), st, be, images};
        EmojiPicker p(ctx, [](const std::string &) {});
        CHECK(p.addEmojiButton() == nullptr);
    }
    {
        Blocked     be{st, app().platform()};
        Context     ctx{app(), st, be, images};
        EmojiPicker p(ctx, [](const std::string &) {});
        REQUIRE(p.addEmojiButton() != nullptr);
        CHECK_FALSE(p.addEmojiButton()->enabled());
        CHECK_STR(p.addEmojiButton()->tooltip(), "turned off here"); // why
    }
    {
        fake::FakeBackend be{st, app().platform()};
        Context           ctx{app(), st, be, images};
        EmojiPicker       p(ctx, [](const std::string &) {});
        REQUIRE(p.addEmojiButton() != nullptr);
        CHECK(p.addEmojiButton()->enabled());
        // An emoji that arrives while the picker is searched for it (Slack's
        // list read again after an upload) shows, selected, as it lands.
        p.search("late_one");
        CHECK(p.cellCount() == 0);
        st.setCustomEmoji("late_one", asset("avatars/mira.png"));
        st.usersChanged(); // what a list reload says
        REQUIRE(p.cellCount() == 1);
        CHECK_STR(p.cellName(0), "late_one");
        CHECK(p.selected() == 0);
    }
}

TEST("emoji: the add dialog names the picture from its file and uploads it") {
    Env               e(false);
    const std::string gif = asset("gifs/bouncing-ball.gif");
    ui::Popup        *d   = showAddEmojiDialog(e.ctx, *e.win, gif);
    pump(2);
    REQUIRE(e.win->topPopup() == d);
    auto *upload = static_cast<ui::Clickable *>(findNamed(d, "Upload"));
    REQUIRE(upload != nullptr);
    CHECK(upload->enabled()); // "bouncing-ball", free
    // Shown as Slack does, ":name:", the colons only around it.
    const auto findEdit = [](auto &&self, ui::View *v) -> ui::TextEdit * {
        // The innermost: the TextField around the edit has the role too.
        for (size_t i = 0; i < v->childCount(); ++i)
            if (ui::TextEdit *t = self(self, v->child(i)))
                return t;
        return v->role() == ui::Role::TextInput ? static_cast<ui::TextEdit *>(v) : nullptr;
    };
    ui::TextEdit *field = findEdit(findEdit, d);
    REQUIRE(field != nullptr);
    CHECK_STR(field->text(), ":bouncing-ball:");
    // The colons stay: one deleted comes back, one typed inside goes, and
    // text typed before the first moves in.
    const auto edited = [&](const char *t) {
        field->setText(t);
        if (field->onChange)
            field->onChange();
        return field->text();
    };
    CHECK_STR(edited(":sdss"), ":sdss:");
    CHECK(field->caret() == 5); // after the name, not past the colon
    CHECK_STR(edited("sdss:"), ":sdss:");
    CHECK_STR(edited(":sd:ss:"), ":sdss:");
    CHECK_STR(edited("x:sdss:"), ":xsdss:");
    CHECK_STR(edited(""), "::");
    CHECK_FALSE(upload->enabled()); // no name yet
    CHECK_STR(edited(":bouncing-ball:"), ":bouncing-ball:");
    upload->activate();
    REQUIRE(until([&] { return !e.store.emojiFor("bouncing-ball").image.empty(); }));
    CHECK_STR(e.store.emojiFor("bouncing-ball").image, gif);
    pump(2);
    CHECK(e.win->topPopup() != d); // closed once added
    // The same name again: taken, so Upload waits for another.
    ui::Popup *again = showAddEmojiDialog(e.ctx, *e.win, gif);
    pump(2);
    auto *up2 = static_cast<ui::Clickable *>(findNamed(again, "Upload"));
    REQUIRE(up2 != nullptr);
    CHECK_FALSE(up2->enabled());
    CHECK(findNamed(again, "That name is already taken.") != nullptr);
    // Another name typed with its colons: they're not part of it.
    ui::TextEdit *field2 = findEdit(findEdit, again);
    REQUIRE(field2 != nullptr);
    field2->setText(":ball_two:");
    if (field2->onChange)
        field2->onChange();
    CHECK(up2->enabled());
    up2->activate();
    REQUIRE(until([&] { return !e.store.emojiFor("ball_two").image.empty(); }));
    CHECK(e.store.emojiFor(":ball_two:").image.empty());
    pump(2);
    // Opened from a picker (a message's reactions, say): once added, the
    // picker is back, the new emoji selected, and picking it reacts.
    std::string  picked;
    PickerReturn back{{200, 300, 30, 30}, [&](const std::string &n) { picked = n; }};
    ui::Popup   *third = showAddEmojiDialog(e.ctx, *e.win, gif, back);
    pump(2);
    ui::TextEdit *field3 = findEdit(findEdit, third);
    REQUIRE(field3 != nullptr);
    field3->setText(":ball_three:");
    if (field3->onChange)
        field3->onChange();
    static_cast<ui::Clickable *>(findNamed(third, "Upload"))->activate();
    REQUIRE(until([&] { return !e.store.emojiFor("ball_three").image.empty(); }));
    pump(4);
    auto *picker = static_cast<EmojiPicker *>(e.win->topPopup());
    REQUIRE(picker != nullptr);
    REQUIRE(picker != third);
    REQUIRE(picker->selected() >= 0);
    CHECK_STR(picker->cellName(size_t(picker->selected())), "ball_three");
    picker->pick(picker->cellName(size_t(picker->selected())));
    pump(2);
    CHECK_STR(picked, "ball_three");
}

TEST(
    "thread: a fixed list shows copies as messages, sized to fit; reacting on one the Store lacks"
) {
    Env                         e(false);
    const int64_t               t0 = sameDayStart(600);
    std::vector<model::Message> ms;
    ms.push_back(msg(0, t0, "in the store"));
    const ConvRef  c         = addConv(e.store, std::move(ms));
    const Ts       inStoreTs = t0 * 1000000;
    // A Threads card's root: far older than the loaded history, a copy only
    // (Mira reacted :wave:).
    const int64_t  oldSecs   = t0 - 30 * 86400;
    model::Message old       = msg(1, oldSecs, "an old root");
    old.reactions.push_back({"wave", 1, {1}});
    const Ts                    oldTs = old.ts;
    std::vector<model::Message> copies;
    copies.push_back(std::move(old));
    copies.push_back(e.store.findMessage(c, inStoreTs)->clone());
    e.list->showFixed(c, std::move(copies));
    pump(3);
    CHECK(e.list->fixed());
    // The copies, no day dividers between a month-old message and today's.
    REQUIRE(e.list->items().size() == 2);
    CHECK(e.list->items()[0].kind == Kind::Message);
    CHECK(e.list->items()[1].kind == Kind::Message);
    REQUIRE(e.list->message(oldTs) != nullptr);
    CHECK_STR(e.list->message(oldTs)->text, "an old root");
    CHECK(e.row(oldTs) != nullptr); // drawn as a message row
    // Nothing hovered yet: no hover toolbar built (built on first hover).
    CHECK(e.list->quickReactionBar() == nullptr);
    CHECK(e.list->replyButton() == nullptr);
    // As tall as its rows: a card holds it, nothing scrolls inside.
    const float h = e.list->measure(800, ui::kInf).h;
    CHECK(h > 0);
    CHECK(h < 400);
    // My reaction on the copy the Store lacks shows at once, and goes again.
    const auto mine = [&](Ts ts, const char *name) {
        for (const model::Reaction &r : e.list->message(ts)->reactions)
            if (r.name == name)
                return std::find(r.users.begin(), r.users.end(), e.store.me) != r.users.end();
        return false;
    };
    e.list->react(oldTs, "wave", true);
    CHECK(mine(oldTs, "wave"));
    CHECK(e.list->message(oldTs)->reactions.front().count == 2);
    e.list->react(oldTs, "wave", false);
    CHECK_FALSE(mine(oldTs, "wave"));
    CHECK(e.list->message(oldTs)->reactions.front().count == 1);
    e.list->react(oldTs, "tada", true);
    CHECK(mine(oldTs, "tada"));
    // One the Store holds follows the Store (the backend's reaction there).
    e.list->react(inStoreTs, "tada", true);
    pump(2);
    CHECK(mine(inStoreTs, "tada"));
}

namespace {
// Older history a page at a time, one request each (newest page first).
struct PagedBackend : DownloadingBackend {
    using DownloadingBackend::DownloadingBackend;
    std::vector<std::vector<model::Message>> older;
    int                                      asked = 0;
    void                                     loadHistory(ConvRef conv, Ts, Done done) override {
        ++asked;
        app().platform().post([this, conv, done = std::move(done)] {
            if (!older.empty()) {
                _store.addPage(conv, std::move(older.front()));
                older.erase(older.begin());
            }
            const bool more = !older.empty();
            _store.updateConversation(conv, [more](model::Conversation &c) {
                c.hasMoreBefore = more;
            });
            if (done)
                done(true, {});
        });
    }
};
} // namespace

TEST("loading: a jump looks back as many history pages as it is given, then gives up") {
    model::Store  store;
    PagedBackend  backend{store, app().platform()};
    ImageCache    images{app().platform()};
    Context       ctx{app(), store, backend, images};
    const int64_t t0   = base::nowSecs() - 3600;
    // The loaded page: 30 messages; three older pages of 30 behind it.
    const auto    page = [&](int from) {
        std::vector<model::Message> p;
        for (int i = 0; i < 30; ++i)
            p.push_back(msg(0, t0 - 60 * (from + 30 - i), "older"));
        return p;
    };
    std::vector<model::Message> latest = page(-30);
    const ConvRef               c      = addConv(store, std::move(latest));
    store.updateConversation(c, [](model::Conversation &x) { x.hasMoreBefore = true; });
    for (int k = 0; k < 3; ++k)
        backend.older.push_back(page(30 * k));
    const Ts         target = (t0 - 60 * (60 + 30)) * 1000000; // the oldest page's first
    plat::WindowDesc d;
    d.size    = {800, 600};
    auto win  = std::make_unique<ui::Window>(d);
    auto list = win->root().add<MessageList>(ctx);
    list->showConversation(c);
    pump(3);
    // Two pages allowed: both asked for, the message not among them.
    bool missing = false;
    list->jumpTo(target, [&] { missing = true; }, 2);
    CHECK(until([&] { return missing; }));
    CHECK(backend.asked == 2);
    // No limit (the Threads page's "Keep looking"): the third page has it;
    // no further request, it's on screen.
    missing = false;
    list->jumpTo(target, [&] { missing = true; }, INT_MAX);
    pump(10);
    CHECK(until([&] { return showsJump(*list, target); }));
    CHECK_FALSE(missing);
    CHECK(backend.asked == 3);
    win.reset();
}

// A thread reply also sent to the channel says so, as in Slack: "Replied to
// a thread:" and the root's first line, which opens the thread.
TEST("thread: a reply also sent to the channel shows the thread it replied to") {
    Env            e(false);
    const int64_t  t0             = sameDayStart(600);
    model::Message root           = msg(1, t0, "happy RCS day\nfor those who celebrate");
    root.replyCount               = 1;
    root.latestReply              = (t0 + 60) * 1000000; // the copy below is its newest reply
    const Ts       rootTs         = root.ts;
    model::Message copy           = msg(0, t0 + 60, "It works it works!");
    copy.extras().subtype         = "thread_broadcast";
    copy.extras().broadcastRoot   = rootTs;
    // A copy whose root isn't loaded: the line without the root's text.
    model::Message orphan         = msg(0, t0 + 120, "older thread");
    orphan.extras().subtype       = "thread_broadcast";
    orphan.extras().broadcastRoot = (t0 - 86400) * 1000000;
    std::vector<model::Message> ms;
    ms.push_back(std::move(root));
    ms.push_back(std::move(copy));
    ms.push_back(std::move(orphan));
    const ConvRef c = addConv(e.store, std::move(ms));
    e.list->showConversation(c);
    pump();
    dump(e, "broadcast");
    ui::View *row = e.row(rootTs + 60 * 1000000);
    REQUIRE(row);
    ui::View *lead = findLeaf(row, "Replied to a thread:");
    REQUIRE(lead);
    CHECK(findLeaf(row, "happy RCS day") != nullptr);
    CHECK(findLeaf(row, "for those who celebrate") == nullptr); // its first line only
    // Clicking the line opens the thread.
    static_cast<ui::Clickable *>(lead->parent())->activate();
    REQUIRE(e.threads.size() == 1);
    CHECK(e.threads[0].second == rootTs);
    // The root's own row has no such line.
    CHECK(findLeaf(e.row(rootTs), "Replied to a thread") == nullptr);
    // "View newer replies" once the thread goes on past the copy, live.
    CHECK(findLeaf(e.row(rootTs + 60 * 1000000), "View newer replies") == nullptr);
    e.store.updateMessage(c, rootTs, [&](model::Message &r) {
        ++r.replyCount;
        r.latestReply = (t0 + 90) * 1000000;
    });
    pump();
    ui::View *more = findLeaf(e.row(rootTs + 60 * 1000000), "View newer replies");
    REQUIRE(more);
    static_cast<ui::Clickable *>(more->parent())->activate();
    REQUIRE(e.threads.size() == 2);
    CHECK(e.threads[1].second == rootTs);
    ui::View *other = e.row(rootTs + 120 * 1000000);
    REQUIRE(other);
    CHECK(findLeaf(other, "Replied to a thread") != nullptr);
    CHECK(findLeaf(other, "Replied to a thread:") == nullptr);
    CHECK(findLeaf(other, "View newer replies") == nullptr); // its root unknown
    dump(e, "broadcast-newer");
}
