#include "app/screens/messages/image_cache.h"

#include "app/model/image_size.h"
#include "app/screens/common/remote_images.h"
#include "base/file.h"
#include "base/i18n.h"
#include "base/thread.h"
#include "base/time.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include "prim/fn.h"

namespace screens {

using i18n::tr;

namespace {

// naturalSize's memo stays this small (it is cleared when full).
constexpr size_t  kMaxSizeMemos  = 4096;
// How long "a URL not on disk yet" is believed without a new look.
constexpr int64_t kMissingMemoMs = 5000;
// Failed entries kept (each answers failed() and stops a retry storm); the
// oldest beyond go, so a long session's dead links don't pile up.
constexpr size_t  kMaxFailed     = 256;
// A picture delivered to waiting views counts as in use this long, until
// they paint and take it (a frame, give or take a busy loop).
constexpr int64_t kFreshMs       = 1000;

} // namespace

ImageCache::Key ImageCache::keyOf(const Ref &r, bool animated) {
    return {
        r.path,
        r.width,
        r.height,
        r.shape == Shape::Rounded ? int(r.radius * 4) : 0,
        uint8_t(r.shape),
        animated
    };
}

size_t ImageCache::KeyHash::operator()(const Key &k) const {
    size_t h = std::hash<std::string_view>{}(k.path);
    for (const uint64_t v :
         {uint64_t(uint32_t(k.width)) << 32 | uint32_t(k.height),
          uint64_t(uint32_t(k.radius4)) << 16 | uint64_t(k.shape) << 1 | uint64_t(k.animated)})
        h ^= std::hash<uint64_t>{}(v) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

struct ImageCache::Entry {
    std::string             path; // the Key's view points here
    int                     width = 0, height = 0;
    float                   radius = 0;
    Shape                   shape  = Shape::Square;
    Bitmap                  still;
    Frames                  frames;
    std::string             streamFrom; // a GIF cut to its first frame: its file
    std::vector<ui::View *> waiters;
    size_t                  bytes = 0;
    uint64_t                id    = 0;
    int64_t                 fresh = 0; // ms delivered to waiters, until one asks again
    int64_t                 used  = 0; // ms last seen in use, or asked for
    Entry                  *prev = nullptr, *next = nullptr; // the LRU list (Ready only)
    bool                    retry = false; // a failed download: ask again once RemoteImages would
    bool unkept = false; // asked for without a handle: may be on screen with nobody holding it
    enum : uint8_t { Loading, Ready, Failed } state = Loading;
    bool animated                                   = false;
    bool inLru                                      = false;

    Key     key() const { return keyOf(Ref{path, width, height, shape, radius}, animated); }
    Request request() const { return {path, width, height, shape, radius}; }
    // Whether something besides the cache keeps the pixels: a view painting
    // them (CachedImage holds them between lookups), or one they were just
    // delivered to and that hasn't taken them yet.
    bool    inUse(int64_t now) const {
        return (animated ? frames.use_count() : still.use_count()) > 1 ||
               (fresh && now - fresh < kFreshMs);
    }
};

// ── Worker ──────────────────────────────────────────────────────────────────

struct ImageCache::Impl {
    struct Result {
        std::vector<gfx::AnimFrame> frames;
        int                         naturalW = 0, naturalH = 0;
        bool                        ok = false, sized = false;
        bool                        cut = false; // a GIF cut to its first frame
    };
    // One thread decodes, in order (urgent ones first); it ends when idle.
    base::WorkerPool worker{{.maxWorkers = 1, .maxParked = 1}};
    plat::App       *app      = nullptr;
    ImageCache      *owner    = nullptr; // UI thread only; null once destroyed
    size_t           inflight = 0;       // UI thread: queued, decoding or posted

    // maxPixels: what an animation's frames may take together (a share of
    // the cache's budget); past it the first frame shows still.
    static void work(const Request &r, bool animated, int64_t maxPixels, Result &out) {
        std::string data;
        if (!file::readAll(r.path, &data))
            return;
        // naturalSize's answer for it, while the file is at hand.
        if (int32_t nw = 0, nh = 0; model::imageSize(r.path, &nw, &nh)) {
            out.sized    = true;
            out.naturalW = nw;
            out.naturalH = nh;
        }
        auto &frames = out.frames;
        bool  ok     = false;
        if (animated) {
            // Each frame is shrunk as it is decoded (never enlarged: the
            // view scales up), under the frame budget.
            gfx::AnimOptions o;
            o.width     = r.width;
            o.height    = r.height;
            o.maxPixels = maxPixels;
            o.cut       = &out.cut; // past it: played from the file (FrameStream)
            ok          = gfx::decodeAnimation(data, &frames, o) && !frames.empty();
        } else {
            gfx::AnimFrame f;
            ok = gfx::decodeImage(data, &f.frame);
            if (ok) {
                frames.push_back(std::move(f));
            } else { // an animated WebP shown still: its first frame
                gfx::AnimOptions o;
                o.maxFrames = 1;
                ok          = gfx::decodeAnimation(data, &frames, o) && !frames.empty();
            }
        }
        // An SVG (the Claude Code teammates' glyph tiles): rendered to cover
        // the requested size, as the shell's avatars are.
        if (gfx::AnimFrame f; !ok && gfx::renderSvgCover(data, r.width, r.height, &f.frame)) {
            ok = true;
            frames.clear();
            frames.push_back(std::move(f));
        }
        data = {};
        if (!ok) {
            frames.clear();
            return;
        }
        for (gfx::AnimFrame &f : frames) {
            // An animation's frames come smaller than asked when the source
            // is: kept so (the view scales them up), the corner scaled along.
            const bool small = animated && frames.size() > 1 && f.frame.width() <= r.width &&
                               f.frame.height() <= r.height;
            if (r.width > 0 && r.height > 0 && !small &&
                (r.width != f.frame.width() || r.height != f.frame.height()))
                f.frame = gfx::coverResize(f.frame.view(), r.width, r.height);
            maskShape(f.frame, r);
        }
        out.ok = true;
    }

    // The request's corners on a picture made for it (the radius scaled
    // along when it came smaller than asked).
    static void maskShape(gfx::Bitmap &b, const Request &r) {
        if (r.shape == Shape::Circle)
            gfx::maskRoundedRect(b, 1e9f);
        else if (r.shape == Shape::Rounded)
            gfx::maskRoundedRect(b, r.width > 0 ? r.radius * b.width() / r.width : r.radius);
    }

    // Worker thread.
    static void run(
        const std::shared_ptr<Impl> &self, uint64_t id, Request &r, bool animated, int64_t maxPixels
    ) {
        auto res = std::make_shared<Result>();
        work(r, animated, maxPixels, *res);
        self->app->post([self, id, path = std::move(r.path), res] {
            ImageCache *owner = self->owner;
            if (!owner)
                return;
            if (res->sized) { // under the path asked for (a URL, not its local copy)
                const auto it = owner->_loading.find(id);
                owner->noteSize(
                    it != owner->_loading.end() ? it->second->path : path,
                    res->naturalW,
                    res->naturalH,
                    true
                );
            }
            // A GIF cut short: its file (the local copy) is what streams.
            owner->deliver(
                id, std::move(res->frames), res->ok, false, res->cut ? path : std::string()
            );
        });
    }
};

ImageCache::ImageCache(plat::App &app, size_t budget)
    : _app(app), _impl(std::make_shared<Impl>()), _budget(budget) {
    _impl->app   = &app;
    _impl->owner = this;
}

ImageCache::~ImageCache() {
    _app.cancelTimer(_idleTimer);
    _impl->owner = nullptr; // results still in the post queue are dropped
    _impl->worker.stop();   // and queued decodes
}

void ImageCache::lruUnlink(Entry &e) {
    if (!e.inLru)
        return;
    if (e.prev)
        e.prev->next = e.next;
    else
        _lruHead = e.next;
    if (e.next)
        e.next->prev = e.prev;
    else
        _lruTail = e.prev;
    e.prev = e.next = nullptr;
    e.inLru         = false;
}

void ImageCache::lruPushFront(Entry &e) {
    e.prev = nullptr;
    e.next = _lruHead;
    if (_lruHead)
        _lruHead->prev = &e;
    _lruHead = &e;
    if (!_lruTail)
        _lruTail = &e;
    e.inLru = true;
}

ImageCache::Entry *
ImageCache::lookup(const Ref &r, bool animated, ui::View *waiter, const Handle *held) {
    if (r.path.empty())
        return nullptr;
    if (const auto it = _entries.find(keyOf(r, animated)); it != _entries.end()) {
        Entry &e = *it->second;
        // Asked again: a view holds it from here, or doesn't.
        e.fresh  = 0;
        e.used   = base::monotonicMs();
        e.unkept |= !held;
        if (held) // the one it takes the place of (another size) may be shown no more
            dropIdleSoon();
        if (e.inLru && _lruHead != &e) { // now the most recently used
            lruUnlink(e);
            lruPushFront(e);
        }
        // Its cool-down is RemoteImages' (which a sign-in also ends).
        if (e.state == Entry::Failed && e.retry && _remote && !_remote->failedRecently(e.path)) {
            e.state = Entry::Loading;
            e.retry = false;
            load(e);
        }
        if (e.state == Entry::Loading && waiter &&
            std::find(e.waiters.begin(), e.waiters.end(), waiter) == e.waiters.end()) {
            e.waiters.push_back(waiter);
            _waited.insert(&e);
        }
        return &e;
    }
    auto e      = std::make_shared<Entry>();
    e->path     = std::string(r.path);
    e->width    = r.width;
    e->height   = r.height;
    e->shape    = r.shape;
    e->radius   = r.radius;
    e->id       = _nextId++;
    e->animated = animated;
    e->unkept   = !held;
    if (waiter) {
        e->waiters.push_back(waiter);
        _waited.insert(e.get());
    }
    Entry *raw = e.get();
    _entries.emplace(raw->key(), std::move(e));
    load(*raw);
    return raw;
}

void ImageCache::load(Entry &e) {
    ++_impl->inflight; // until deliver(), whichever way the bytes come
    _loading[e.id]    = &e;
    const uint64_t id = e.id;
    const bool     an = e.animated;
    if (!RemoteImages::isRemote(e.path)) {
        decode(id, e.request(), an);
        return;
    }
    if (!_remote) {
        _app.post([impl = _impl, id] {
            if (impl->owner)
                impl->owner->deliver(id, {}, false);
        });
        return;
    }
    if (std::string local = _remote->cachedPath(e.path); !local.empty()) {
        Request lr = e.request();
        lr.path    = std::move(local);
        decode(id, std::move(lr), an);
        return;
    }
    _remote->fetch(e.path, [impl = _impl, id, r = e.request(), an](const std::string &path) {
        if (!impl->owner)
            return;
        // What naturalSize remembered about it not being here is over.
        impl->owner->_sizes.erase(r.path);
        if (path.empty()) {
            impl->owner->deliver(id, {}, false, true);
            return;
        }
        Request lr = r;
        lr.path    = path;
        impl->owner->decode(id, std::move(lr), an);
    });
}

void ImageCache::decode(uint64_t id, Request r, bool animated, bool urgent) {
    // One animation's frames take half the budget at most (they don't
    // count against it while shown); a longer one shows its first frame.
    const int64_t maxPixels = int64_t(_budget / 2 / 4);
    _impl->worker.post(
        [impl = _impl, id, r = std::move(r), animated, maxPixels]() mutable {
            Impl::run(impl, id, r, animated, maxPixels);
        },
        urgent
    );
}

void ImageCache::decodeOnce(Request r, prim::Fn<void(gfx::Bitmap)> done, bool urgent) {
    ++_impl->inflight; // until deliver()
    const uint64_t id = _nextId++;
    _once.emplace(id, std::move(done));
    decode(id, std::move(r), false, urgent);
}

ImageCache::Bitmap ImageCache::get(const Ref &r, ui::View *waiter, Handle *held) {
    Entry *e = lookup(r, false, waiter, held);
    if (!e || e->state != Entry::Ready)
        return nullptr;
    if (held)
        held->_e = _entries.find(e->key())->second;
    return e->still;
}

ImageCache::Frames ImageCache::frames(const Ref &r, ui::View *waiter, Handle *held) {
    Entry *e = lookup(r, true, waiter, held);
    if (!e || e->state != Entry::Ready)
        return nullptr;
    if (held)
        held->_e = _entries.find(e->key())->second;
    return e->frames;
}

bool ImageCache::touch(const Handle &h) {
    const std::shared_ptr<Entry> e = h._e.lock();
    if (!e || !e->inLru)
        return false;
    if (_lruHead != e.get()) {
        lruUnlink(*e);
        lruPushFront(*e);
    }
    return true;
}

bool ImageCache::failed(const Ref &r) const {
    for (const bool animated : {false, true})
        if (const auto it = _entries.find(keyOf(r, animated));
            it != _entries.end() && it->second->state == Entry::Failed)
            return true;
    return false;
}

void ImageCache::forget(ui::View *waiter) {
    dropIdleSoon(); // what it showed may be shown no more
    // Only loading entries have waiters.
    for (auto it = _waited.begin(); it != _waited.end();) {
        auto &ws = (*it)->waiters;
        ws.erase(std::remove(ws.begin(), ws.end(), waiter), ws.end());
        it = ws.empty() ? _waited.erase(it) : std::next(it);
    }
}

void ImageCache::deliver(
    uint64_t id, std::vector<gfx::AnimFrame> frames, bool ok, bool transient, std::string streamFrom
) {
    --_impl->inflight;
    if (const auto once = _once.find(id); once != _once.end()) {
        auto done = std::move(once->second);
        _once.erase(once);
        done(ok && !frames.empty() ? std::move(frames.front().frame) : gfx::Bitmap());
        return;
    }
    const auto it = _loading.find(id);
    if (it == _loading.end())
        return;
    Entry *e = it->second;
    _loading.erase(it);
    if (ok) {
        e->state = Entry::Ready;
        e->bytes = 0;
        for (const gfx::AnimFrame &f : frames)
            e->bytes += size_t(f.frame.width()) * size_t(f.frame.height()) * 4;
        if (e->animated) {
            e->frames     = std::make_shared<const std::vector<gfx::AnimFrame>>(std::move(frames));
            e->streamFrom = std::move(streamFrom);
        } else {
            e->still = std::make_shared<const gfx::Bitmap>(std::move(frames.front().frame));
        }
        _bytes += e->bytes;
        e->used = base::monotonicMs();
        lruPushFront(*e);
        dropIdleSoon();
        if (!e->waiters.empty())
            e->fresh = base::monotonicMs();
    } else {
        e->state = Entry::Failed;
        e->retry = transient; // the download failed, not the decode: ask again later
        _failed.push_back(_entries.find(e->key())->second);
    }
    std::vector<ui::View *> waiters = std::move(e->waiters);
    e->waiters.clear();
    _waited.erase(e);
    for (ui::View *v : waiters)
        v->update();
    evict();
}

void ImageCache::remove(Entry &e) {
    lruUnlink(e);
    _bytes -= e.bytes;
    _entries.erase(e.key()); // destroys it; held handles expire
}

void ImageCache::evict() {
    // Pictures in use stay whatever goes, so they don't count against the
    // budget (one bigger than all of it neither goes nor pushes the rest
    // out); of the others, the least recently used goes first. A walk over
    // the ready entries, only while over budget.
    if (_bytes > _budget) {
        const int64_t now  = base::monotonicMs();
        size_t        held = 0;
        for (const Entry *e = _lruHead; e; e = e->next)
            if (e->inUse(now))
                held += e->bytes;
        for (Entry *e = _lruTail; e && _bytes - held > _budget;) {
            Entry *const prev = e->prev;
            if (!e->inUse(now))
                remove(*e);
            e = prev;
        }
    }
    // Failed ones, oldest first (one asked for again since is not failed now).
    if (_failed.size() <= kMaxFailed)
        return;
    const size_t drop = _failed.size() - kMaxFailed;
    for (size_t i = 0; i < drop; ++i)
        if (const std::shared_ptr<Entry> e = _failed[i].lock(); e && e->state == Entry::Failed)
            _entries.erase(e->key());
    _failed.erase(_failed.begin(), _failed.begin() + ptrdiff_t(drop));
}

void ImageCache::released(const Handle &h) {
    // Shown until now, however long ago it was asked for.
    if (const std::shared_ptr<Entry> e = h._e.lock())
        e->used = base::monotonicMs();
    dropIdleSoon();
}

void ImageCache::dropIdleSoon() {
    if (!_idleTimer && _lruHead)
        _idleTimer = _app.addTimer(kLargeIdleMs, false, [this] {
            _idleTimer = 0;
            dropIdle(base::monotonicMs());
        });
}

void ImageCache::dropIdle(int64_t nowMs) {
    bool waiting = false; // some are unused, but not for long enough
    for (Entry *e = _lruTail; e;) {
        Entry *const prev = e->prev;
        if (e->inUse(nowMs)) {
            e->used = nowMs;
        } else if (e->unkept) {
            // Emoji in a text: on screen or not, only the budget drops it.
        } else if (nowMs - e->used >= (e->bytes >= kLargeBytes ? kLargeIdleMs : kIdleMs)) {
            remove(*e);
        } else {
            waiting = true;
        }
        e = prev;
    }
    // With all of them shown there is nothing to wait for: a view that goes
    // (forget) starts this again.
    if (waiting)
        dropIdleSoon();
}

void ImageCache::setBudget(size_t b) {
    _budget = b;
    evict();
}

// ── FrameStream ─────────────────────────────────────────────────────────────

struct FrameStream::State {
    std::shared_ptr<ImageCache::Impl> impl;
    ImageCache::Request               req; // the GIF's file; the size and shape asked
    // The cache's worker thread only (its jobs run one at a time).
    std::unique_ptr<gfx::AnimStream>  decoder;
    // The UI thread only.
    gfx::AnimFrame                    cur, next;
    bool      haveCur = false, haveNext = false, asking = false, failed = false;
    bool      alive  = true; // the FrameStream still there
    int       shown  = 0;
    ui::View *waiter = nullptr;

    // The next frame decoded on the worker, unless one is on its way or
    // waiting to be shown.
    static void ask(const std::shared_ptr<State> &s) {
        if (s->asking || s->haveNext || s->failed || !s->alive)
            return;
        s->asking = true;
        s->impl->worker.post(
            [s] {
                auto f  = std::make_shared<gfx::AnimFrame>();
                bool ok = false;
                if (!s->decoder)
                    s->decoder = gfx::AnimStream::open(s->req.path, s->req.width, s->req.height);
                if (s->decoder && s->decoder->next(f.get())) {
                    ImageCache::Impl::maskShape(f->frame, s->req);
                    ok = true;
                } else {
                    s->decoder.reset(); // it stops: its canvases go now
                }
                s->impl->app->post([s, f, ok] {
                    s->asking = false;
                    if (!s->alive)
                        return;
                    if (!ok) { // the file gone or broken: the last frame stays
                        s->failed = true;
                        if (s->waiter)
                            s->waiter->update(); // to say so
                        return;
                    }
                    if (s->haveCur) {
                        s->next     = std::move(*f);
                        s->haveNext = true;
                        return;
                    }
                    s->cur     = std::move(*f);
                    s->haveCur = true;
                    ++s->shown;
                    if (s->waiter)
                        s->waiter->update();
                    ask(s);
                });
            },
            false
        );
    }
};

FrameStream::FrameStream(std::shared_ptr<State> s) : _s(std::move(s)) {}

FrameStream::~FrameStream() {
    _s->alive = false; // a frame still decoding is dropped when it lands
}

const gfx::AnimFrame *FrameStream::current() const {
    return _s->haveCur ? &_s->cur : nullptr;
}

bool FrameStream::advance() {
    if (!_s->haveNext) {
        State::ask(_s);
        return false;
    }
    _s->cur      = std::move(_s->next);
    _s->haveNext = false;
    ++_s->shown;
    State::ask(_s);
    return true;
}

int FrameStream::shown() const {
    return _s->shown;
}

bool FrameStream::failed() const {
    return _s->failed;
}

bool ImageCache::streamable(const Handle &held) const {
    const std::shared_ptr<Entry> e = held._e.lock();
    return e && !e->streamFrom.empty();
}

std::unique_ptr<FrameStream> ImageCache::openStream(const Handle &held, ui::View *waiter) {
    const std::shared_ptr<Entry> e = held._e.lock();
    if (!_playLarge || !e || e->streamFrom.empty())
        return nullptr;
    auto s    = std::make_shared<FrameStream::State>();
    s->impl   = _impl;
    s->req    = {e->streamFrom, e->width, e->height, e->shape, e->radius};
    s->waiter = waiter;
    FrameStream::State::ask(s);
    return std::unique_ptr<FrameStream>(new FrameStream(std::move(s)));
}

size_t ImageCache::cachedBytes() const {
    const int64_t now = base::monotonicMs();
    size_t        n   = 0;
    for (const Entry *e = _lruHead; e; e = e->next)
        if (!e->inUse(now))
            n += e->bytes;
    return n;
}

size_t ImageCache::entryCount() const {
    return _entries.size();
}
size_t ImageCache::pending() const {
    return _impl->inflight;
}

void ImageCache::noteSize(const std::string &path, int w, int h, bool ok) {
    if (_sizes.size() >= kMaxSizeMemos && !_sizes.count(path))
        _sizes.clear(); // a bound, not a policy: an answer is cheap to find again
    _sizes[path] = {w, h, ok, false, 0};
}

bool ImageCache::naturalSize(const std::string &path, int *w, int *h) {
    *w = *h = 0;
    if (const auto it = _sizes.find(path); it != _sizes.end()) {
        const SizeMemo &m = it->second;
        if (!m.missing) {
            *w = m.w;
            *h = m.h;
            return m.ok;
        }
        if (base::monotonicMs() - m.at < kMissingMemoMs)
            return false;
        _sizes.erase(it); // look again
    }
    ++_sizeProbes;
    std::string file = path;
    if (RemoteImages::isRemote(path)) {
        // Only once it is on disk; until then the caller has its own guess.
        file = _remote ? _remote->cachedPath(path) : std::string();
        if (file.empty()) {
            if (_sizes.size() >= kMaxSizeMemos)
                _sizes.clear();
            _sizes[path] = {0, 0, false, true, base::monotonicMs()};
            return false;
        }
    }
    // The header only (a few KB), no decode.
    int32_t    iw = 0, ih = 0;
    const bool ok = model::imageSize(file, &iw, &ih);
    noteSize(path, iw, ih, ok);
    *w = iw;
    *h = ih;
    return ok;
}

// ── CachedImage ─────────────────────────────────────────────────────────────

CachedImage::CachedImage(ImageCache &cache, std::string path, ImageCache::Shape shape, float radius)
    : _cache(cache), _path(std::move(path)), _radius(radius), _shape(shape) {
    setRole(ui::Role::Image);
}

CachedImage::~CachedImage() {
    ui::app()->cancelTimer(_timer);
    ui::app()->cancelTimer(_settle);
    if (_waiter) // only then can a pending request name it
        _cache.forget(this);
    drop();
}

void CachedImage::setPath(std::string path) {
    if (path == _path)
        return;
    _path = std::move(path);
    drop();
    _frame = 0;
    update();
}

void CachedImage::setLoadingText(std::string text, ui::C color) {
    _loadingText  = std::move(text);
    _loadingColor = color;
    _loadingLayout.reset();
    update();
}

void CachedImage::styleChanged() {
    _loadingLayout.reset(); // theme or text size changed
    _stillNoteLayout.reset();
    View::styleChanged();
}

void CachedImage::paintPlaceholder(gfx::Painter &p, ui::RectF r, float radius) {
    if (_placeholder == ui::C::None)
        return;
    if (radius > 0)
        p.fillRoundRect(r, radius, ui::color(_placeholder));
    else
        p.fillRect(r, ui::color(_placeholder));
}

void CachedImage::setShape(ImageCache::Shape s, float radius) {
    if (s != _shape || radius != _radius)
        drop();
    _shape  = s;
    _radius = radius;
    update();
}

void CachedImage::setAnimated(bool on, bool emoji) {
    _animated = on;
    _emoji    = emoji;
    drop();
    update();
}

void CachedImage::drop() {
    if (_still || _frames)
        _cache.released(_held);
    _frames.reset();
    _stream.reset();
    _streamAsked = false;
    _still.reset();
    _held.reset();
    _heldW = _heldH = 0;
    _askW = _askH = 0;
}

ImageCache::Ref CachedImage::ref() const {
    const float s = windowScale();
    return {
        _path, int(std::lround(width() * s)), int(std::lround(height() * s)), _shape, _radius * s
    };
}

void CachedImage::windowChanged() {
    if (!window()) {
        ui::app()->cancelTimer(_timer);
        ui::app()->cancelTimer(_settle);
        _timer = _settle = 0;
    }
}

bool CachedImage::askNow(int w, int h) {
    // Asked already: looked up until it lands (no new decode).
    if (w == _askW && h == _askH)
        return true;
    // Moved by more than a tenth since last asked: at once (a drag asks
    // every tenth of the way, not every pixel).
    const auto far = [](int a, int b) { return std::abs(a - b) * 10 > b; };
    if (far(w, _askW) || far(h, _askH))
        return true;
    // A few pixels: once the size has held still.
    if (w == _settleW && h == _settleH)
        return !_settle;
    _settleW = w;
    _settleH = h;
    ui::app()->cancelTimer(_settle);
    _settle = ui::app()->addTimer(200, false, [this] {
        _settle = 0;
        update();
    });
    return false;
}

bool CachedImage::animating() const {
    return _animated && !ui::app()->reducedMotion() &&
           (_emoji ? _cache.animateEmoji() : _cache.animate());
}

// The frame clock: armed by a paint, it re-arms itself after each step.
// Steps that find no paint since the one before (a few, so a late paint is
// not taken for none) mean the view isn't drawn any more: a row scrolled
// away and pooled, the window hidden to the tray. The frames go back to the
// cache then, which counts them against its budget again, and the clock
// stops; the next paint asks for them anew.
void CachedImage::scheduleFrame() {
    if (_timer || !_frames || (_frames->size() < 2 && (!_stream || _stream->failed())) ||
        !window() || !animating())
        return;
    // A streamed GIF: its frame's own delay (the first one's until it is in).
    const gfx::AnimFrame *cur   = _stream ? _stream->current() : nullptr;
    const int             delay = std::max(
        20,
        _stream ? (cur ? cur->delayMs : 100) : (*_frames)[size_t(_frame) % _frames->size()].delayMs
    );
    _timer = ui::app()->addTimer(delay, false, [this] {
        _timer = 0;
        if (_painted) {
            _painted        = false;
            _unpaintedSteps = 0;
            if (_stream) {
                // Not decoded yet: this frame stays a step longer, still
                // shown (not taken for a view scrolled away).
                if (_stream->advance())
                    update();
                else
                    _painted = true;
            } else {
                _frame = int(size_t(_frame + 1) % _frames->size());
                update();
            }
        } else if (++_unpaintedSteps >= 3) {
            _unpaintedSteps = 0;
            drop(); // a stream's decoder and frames go too; a paint opens it again
            return;
        }
        scheduleFrame();
    });
}

void CachedImage::paint(gfx::Painter &p) {
    View::paint(p);
    if (width() <= 0 || height() <= 0)
        return;
    const gfx::Bitmap    *bmp  = nullptr;
    const ImageCache::Ref q    = ref();
    // Animation off (Settings, or the system's reduced motion): the first
    // frame alone, as a still, not every frame held to paint one.
    const bool            anim = animating();
    if (anim ? bool(_still) : bool(_frames))
        drop(); // the setting moved since
    // Once ready, the picture is kept and painted without a lookup; the
    // cache only hears that it is still in use (its LRU). A new size asks
    // again, the old picture painted scaled until it is there (no
    // placeholder flash while a window is resized).
    const bool have = anim ? bool(_frames) : bool(_still);
    if (have && q.width == _heldW && q.height == _heldH) {
        _cache.touch(_held);
    } else if (!have || askNow(q.width, q.height)) {
        _askW = q.width;
        _askH = q.height;
        if (anim) {
            if (auto f = _cache.frames(q, this, &_held)) {
                _frames = std::move(f), _heldW = q.width, _heldH = q.height;
                _stream.reset(); // made for the size before: asked again below
                _streamAsked = false;
            } else
                _waiter = true;
        } else if (auto b = _cache.get(q, this, &_held)) {
            _still = std::move(b), _heldW = q.width, _heldH = q.height;
        } else {
            _waiter = true;
        }
    }
    if (anim && _frames) {
        // One frame: a still, or a GIF the cache cut short, which then plays
        // from its file (its first frame shown until the stream's is in).
        if (_frames->size() == 1 && !_streamAsked) {
            _streamAsked = true;
            _stream      = _cache.openStream(_held, this);
        }
        // A large GIF left still says why: the setting is off, or its file
        // couldn't be played.
        const char *note = nullptr;
        if (_frames->size() == 1) {
            if (_stream && _stream->failed())
                note = tr("Couldn't play this GIF");
            else if (!_stream && !_cache.playLarge() && _cache.streamable(_held))
                note = tr("Large GIF: turn on Play large GIFs to play it");
        }
        if ((note ? std::string_view(note) : std::string_view()) != _stillNote) {
            _stillNote = note ? note : "";
            _stillNoteLayout.reset();
        }
        const gfx::AnimFrame *streamed = _stream ? _stream->current() : nullptr;
        bmp = streamed ? &streamed->frame : &(*_frames)[size_t(_frame) % _frames->size()].frame;
        _painted = true;
        scheduleFrame();
    } else if (!anim) {
        bmp = _still.get();
    }
    const ui::RectF r      = bounds();
    const float     radius = _shape == ImageCache::Shape::Circle    ? std::min(r.w, r.h) / 2
                             : _shape == ImageCache::Shape::Rounded ? _radius
                                                                    : 0;
    if (!bmp) {
        paintPlaceholder(p, r, radius);
        if (_loadingText.empty())
            return;
        if (!_loadingLayout) // one line ("Loading image…")
            _loadingLayout = text::layoutPlain(
                _loadingText, ui::font(ui::Font::Body, _loadingColor), windowScale()
            );
        const text::Layout &l = *_loadingLayout;
        p.save();
        p.clipRect(r);
        l.paint(p, snapPx({std::floor((r.w - l.width()) / 2), std::floor((r.h - l.height()) / 2)}));
        p.restore();
        return;
    }
    // Scaled and masked for exactly this size: a 1:1 blit (resampled while
    // another size is on its way, and for an animation smaller than shown).
    p.drawBitmap(
        bmp->view(),
        r,
        bmp->width() == q.width && bmp->height() == q.height ? gfx::Sampling::Nearest
                                                             : gfx::Sampling::Bilinear
    );
    // Why it's still: a small dark pill over the picture's foot (a line under
    // it would move the list once the GIF is in). Only where it fits.
    if (_stillNote.empty() || r.w < 160 || r.h < 60)
        return;
    if (!_stillNoteLayout)
        _stillNoteLayout = text::layoutPlain(
            _stillNote, ui::font(ui::Font::Small, ui::C::TooltipText), windowScale()
        );
    const text::Layout &l  = *_stillNoteLayout;
    const float         pw = std::min(r.w - 16, std::ceil(l.width()) + 16);
    const float         ph = std::ceil(l.height()) + 6;
    const ui::RectF     pill{r.x + 8, r.y + r.h - 8 - ph, pw, ph};
    p.fillRoundRect(pill, ph / 2, 0xb3000000U);
    p.save();
    p.clipRect(pill);
    l.paint(p, snapPx({pill.x + 8, pill.y + 3}));
    p.restore();
}

} // namespace screens
