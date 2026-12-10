// Image decoding: stb_image (PNG, JPEG, GIF) and optionally libwebp, into
// premultiplied ARGB32. The only file that sees decoder types, so the
// Windows/macOS builds can swap it for WIC/ImageIO.
#include "gfx/internal.h"

#include "base/exif.h"
#include "base/file.h"
#include "base/mime.h"

#include "stb/stb_config.h"
#include "stb/stb_image.h"

#ifdef MSGA_GFX_WEBP
#include <webp/decode.h>
#include <webp/demux.h>
#endif

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>

namespace gfx {

namespace {

// One straight RGBA pixel → premultiplied 0xAARRGGBB.
inline uint32_t premultiplied(const uint8_t *s) {
    const uint32_t a = s[3];
    if (a == 255)
        return 0xff000000u | (uint32_t(s[0]) << 16) | (uint32_t(s[1]) << 8) | s[2];
    if (a == 0)
        return 0;
    return (a << 24) | (div255(s[0] * a) << 16) | (div255(s[1] * a) << 8) | div255(s[2] * a);
}

// Straight RGBA bytes → premultiplied 0xAARRGGBB.
void premultiplyRgba(const uint8_t *src, uint32_t *dst, size_t n) {
    for (size_t i = 0; i < n; ++i, src += 4)
        dst[i] = premultiplied(src);
}

// A decoded w×h RGBA image into *out, premultiplied and turned upright by
// its EXIF orientation (exif.h) in the same pass: no second bitmap. Each
// destination row walks the source from `base` by `dx` per pixel, `dy` per
// row (in pixels; negative for a mirror).
void premultiplyUpright(const uint8_t *rgba, int w, int h, int o, Bitmap *out) {
    if (o < 2 || o > 8) {
        *out = Bitmap(w, h);
        premultiplyRgba(rgba, out->pixels(), size_t(w) * size_t(h));
        return;
    }
    const ptrdiff_t W = w, last = ptrdiff_t(h - 1) * W; // the last row's start
    ptrdiff_t       base = 0, dx = 1, dy = W;
    switch (o) {
    case 2: // mirrored left-right
        base = W - 1, dx = -1, dy = W;
        break;
    case 3: // turned 180°
        base = last + W - 1, dx = -1, dy = -W;
        break;
    case 4: // mirrored top-bottom
        base = last, dx = 1, dy = -W;
        break;
    case 5: // transposed
        base = 0, dx = W, dy = 1;
        break;
    case 6: // 90° clockwise
        base = last, dx = -W, dy = 1;
        break;
    case 7: // transversed
        base = last + W - 1, dx = -W, dy = -1;
        break;
    default: // 8: 90° anticlockwise
        base = W - 1, dx = W, dy = -1;
        break;
    }
    const bool swap = exif::swapsSides(o);
    *out            = Bitmap(swap ? h : w, swap ? w : h);
    const int ow = out->width(), oh = out->height();
    uint32_t *dst = out->pixels();
    for (int y = 0; y < oh; ++y) {
        ptrdiff_t i = base + y * dy;
        for (int x = 0; x < ow; ++x, i += dx)
            *dst++ = premultiplied(rgba + i * 4);
    }
}

bool tooBig(int w, int h) {
    return w <= 0 || h <= 0 || int64_t(w) * h > kMaxImagePixels;
}

bool isGif(std::string_view b) {
    return b.size() >= 6 && b.substr(0, 4) == "GIF8";
}

// What the GIF and WebP loops keep of each composited canvas frame (RGBA,
// not premultiplied): premultiplied and cover-resized to the asked size,
// shrunk to fit the canvas (never enlarged: the painter scales up), the
// delay floored, the pixel budget and the frame count checked.
struct FrameSink {
    FrameSink(std::vector<AnimFrame> *o, const AnimOptions &opts, int cw, int ch)
        : out(o), opt(opts) {
        if (opts.width <= 0 || opts.height <= 0)
            return;
        const double k = std::min({1.0, double(cw) / opts.width, double(ch) / opts.height});
        tw             = std::max(1, int(opts.width * k + 0.5));
        th             = std::max(1, int(opts.height * k + 0.5));
    }
    // False: stop decoding.
    bool keep(const uint8_t *rgba, int cw, int ch, int delayMs) {
        const size_t px = size_t(cw) * size_t(ch);
        AnimFrame    f;
        if (tw && (tw != cw || th != ch)) {
            // Shrunk frames go through one canvas-sized scratch, not one each.
            if (scratch.width() != cw || scratch.height() != ch)
                scratch = Bitmap(cw, ch);
            premultiplyRgba(rgba, scratch.pixels(), px);
            f.frame = coverResize(scratch.view(), tw, th);
        } else {
            f.frame = Bitmap(cw, ch);
            premultiplyRgba(rgba, f.frame.pixels(), px);
        }
        // Browsers treat 0 and 10 ms as "unspecified" and play them at
        // 100 ms; anything else is kept, so the effective minimum is 20 ms.
        f.delayMs = delayMs <= 10 ? 100 : delayMs;
        kept += int64_t(f.frame.width()) * f.frame.height();
        if (kept > opt.maxPixels && !out->empty()) {
            over = true; // past the budget: the first frame alone, still
            return false;
        }
        out->push_back(std::move(f));
        return opt.maxFrames <= 0 || out->size() < size_t(opt.maxFrames);
    }
    // Over budget: frame 0 shown still, not a partial replay.
    bool finish() {
        if (over) {
            out->resize(1);
            out->shrink_to_fit();
        }
        return !out->empty();
    }

    std::vector<AnimFrame> *out;
    const AnimOptions      &opt;
    int                     tw = 0, th = 0; // the size kept (0: the canvas's)
    Bitmap                  scratch;
    int64_t                 kept = 0;
    bool                    over = false;
};

#ifdef MSGA_GFX_WEBP
bool decodeWebp(std::string_view bytes, Bitmap *out) {
    int         w = 0, h = 0;
    const auto *d = reinterpret_cast<const uint8_t *>(bytes.data());
    if (!WebPGetInfo(d, bytes.size(), &w, &h) || tooBig(w, h))
        return false;
    uint8_t *rgba = WebPDecodeRGBA(d, bytes.size(), &w, &h);
    if (!rgba)
        return false;
    *out = Bitmap(w, h);
    premultiplyRgba(rgba, out->pixels(), size_t(w) * size_t(h));
    WebPFree(rgba);
    return true;
}

bool isWebp(std::string_view b) {
    return b.size() >= 12 && b.substr(0, 4) == "RIFF" && b.substr(8, 4) == "WEBP";
}

// Cheap header-only peek
// rejects an oversized or malformed file before the full demux
// same reasoning as decodeWebp's own WebPGetInfo-before-allocate
bool webpFeatures(std::string_view bytes, WebPBitstreamFeatures *f) {
    return WebPGetFeatures(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(), f) ==
           VP8_STATUS_OK;
}

// GIPHY can serve a picked GIF as animated WebP, not GIF
// decodeWebp only handles a still frame -- without this it silently
// shows nothing once posted. The caller has checked the canvas size.
bool decodeAnimatedWebp(std::string_view bytes, std::vector<AnimFrame> *out, const AnimOptions &o) {
    WebPData               data{reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()};
    WebPAnimDecoderOptions opts;
    if (!WebPAnimDecoderOptionsInit(&opts))
        return false;
    opts.color_mode            = MODE_RGBA;
    WebPAnimDecoder *const dec = WebPAnimDecoderNew(&data, &opts);
    if (!dec)
        return false;
    WebPAnimInfo info;
    if (!WebPAnimDecoderGetInfo(dec, &info)) {
        WebPAnimDecoderDelete(dec);
        return false;
    }
    const int cw = int(info.canvas_width), ch = int(info.canvas_height);
    FrameSink sink(out, o, cw, ch);
    int       prevTsMs = 0;
    while (WebPAnimDecoderHasMoreFrames(dec)) {
        uint8_t *buf     = nullptr;
        int      endTsMs = 0;
        if (!WebPAnimDecoderGetNext(dec, &buf, &endTsMs))
            break;
        // endTsMs is cumulative -- the gap from prevTsMs is this frame's delay
        const int delay = endTsMs - prevTsMs;
        prevTsMs        = endTsMs;
        if (!sink.keep(buf, cw, ch, delay))
            break;
    }
    WebPAnimDecoderDelete(dec);
    return sink.finish();
}
#endif

} // namespace

bool canDecodeImage(std::string_view head) {
    const std::string_view m = mime::sniff(head);
    if (m == "image/png" || m == "image/jpeg" || m == "image/gif")
        return true;
#ifdef MSGA_GFX_WEBP
    // Still WebP only: an animated one decodes through decodeAnimation
    // alone, and a long recording's frames would cost too much memory for
    // a preview, so it stays a file card.
    WebPBitstreamFeatures f;
    if (m == "image/webp")
        return webpFeatures(head, &f) && !f.has_animation;
#endif
    return false;
}

bool decodeImage(std::string_view bytes, Bitmap *out) {
    if (bytes.empty() || bytes.size() > 0x7fffffff)
        return false;
#ifdef MSGA_GFX_WEBP
    if (isWebp(bytes))
        return decodeWebp(bytes, out);
#endif
    const auto *d = reinterpret_cast<const stbi_uc *>(bytes.data());
    const int   n = int(bytes.size());
    int         w = 0, h = 0, comp = 0;
    // Check the header first so a decompression bomb never gets allocated.
    if (!stbi_info_from_memory(d, n, &w, &h, &comp) || tooBig(w, h))
        return false;
    stbi_uc *rgba = stbi_load_from_memory(d, n, &w, &h, &comp, 4);
    if (!rgba)
        return false;
    // A phone's photo comes as the sensor saw it, with a tag saying how to
    // turn it upright (a server's preview of it is turned already).
    premultiplyUpright(rgba, w, h, exif::orientation(bytes), out);
    stbi_image_free(rgba);
    return true;
}

bool decodeAnimation(std::string_view bytes, std::vector<AnimFrame> *out, const AnimOptions &o) {
    out->clear();
    const bool fit = o.width > 0 && o.height > 0;
#ifdef MSGA_GFX_WEBP
    // Same decompression-bomb size cap as the paths below
    // checked before the demux, not after
    if (isWebp(bytes) && bytes.size() <= 0x7fffffff) {
        WebPBitstreamFeatures f;
        if (webpFeatures(bytes, &f) && f.has_animation)
            return !tooBig(f.width, f.height) && decodeAnimatedWebp(bytes, out, o);
    }
#endif
    if (!isGif(bytes) || bytes.size() > 0x7fffffff) {
        Bitmap b;
        if (!decodeImage(bytes, &b))
            return false;
        if (fit && (b.width() != o.width || b.height() != o.height))
            b = coverResize(b.view(), o.width, o.height);
        out->push_back({std::move(b)});
        return true;
    }
    const auto *d = reinterpret_cast<const stbi_uc *>(bytes.data());
    int         w = 0, h = 0, comp = 0;
    if (!stbi_info_from_memory(d, int(bytes.size()), &w, &h, &comp) || tooBig(w, h))
        return false;
    // stb composites every frame onto the canvas, honouring the disposal
    // methods (none / background / previous); each is premultiplied (and
    // shrunk) as it comes, so only the kept frames add up.
    FrameSink  sink(out, o, w, h);
    const auto each = [](void *ctx, const unsigned char *rgba, int fw, int fh, int dm) -> int {
        return static_cast<FrameSink *>(ctx)->keep(rgba, fw, fh, dm) ? 1 : 0;
    };
    msga_gif_frames(d, int(bytes.size()), each, &sink);
    if (o.cut)
        *o.cut = sink.over;
    return sink.finish();
}

// ── AnimStream ──────────────────────────────────────────────────────────────

struct AnimStream::Impl {
    // The file through a 64 KB window (stb's callbacks read and skip forward).
    std::string path;
    std::string buf;
    int64_t     bufAt = 0; // the file offset of buf[0]
    size_t      pos   = 0; // the read position in buf
    bool        end   = false;

    msga_gif_stream *gif = nullptr;
    int              w = 0, h = 0; // as asked (0,0: the canvas)
    Bitmap           scratch;      // a frame premultiplied before its resize

    ~Impl() { msga_gif_close(gif); }

    bool fill() {
        bufAt += int64_t(buf.size());
        pos = 0;
        buf.clear();
        if (!end && (!file::readRange(path, bufAt, size_t(1) << 16, &buf) || buf.empty()))
            end = true;
        return !buf.empty();
    }
    static int read(void *user, char *data, int size) {
        auto *s = static_cast<Impl *>(user);
        int   n = 0;
        while (n < size && (s->pos < s->buf.size() || s->fill())) {
            const size_t k = std::min(size_t(size - n), s->buf.size() - s->pos);
            std::memcpy(data + n, s->buf.data() + s->pos, k);
            s->pos += k;
            n += int(k);
        }
        return n;
    }
    static void skip(void *user, int n) {
        auto *s = static_cast<Impl *>(user);
        if (n <= 0)
            return;
        // Past the window: the next fill starts there.
        const int64_t to = s->bufAt + int64_t(s->pos) + n;
        if (to <= s->bufAt + int64_t(s->buf.size())) {
            s->pos = size_t(to - s->bufAt);
        } else {
            s->bufAt = to;
            s->buf.clear();
            s->pos = 0;
        }
    }
    static int eof(void *user) {
        auto *s = static_cast<Impl *>(user);
        return s->pos >= s->buf.size() && !s->fill();
    }
    // From the file's start again (opening, and after the last frame).
    bool rewind() {
        msga_gif_close(gif);
        buf.clear();
        bufAt = 0;
        pos   = 0;
        end   = false;
        gif   = msga_gif_open(&Impl::read, &Impl::skip, &Impl::eof, this);
        return gif != nullptr;
    }
};

std::unique_ptr<AnimStream> AnimStream::open(std::string path, int width, int height) {
    auto impl  = std::make_unique<Impl>();
    impl->path = std::move(path);
    impl->w    = width;
    impl->h    = height;
    if (!impl->rewind())
        return nullptr;
    return std::unique_ptr<AnimStream>(new AnimStream(std::move(impl)));
}

AnimStream::AnimStream(std::unique_ptr<Impl> impl) : _impl(std::move(impl)) {}
AnimStream::~AnimStream() = default;

bool AnimStream::next(AnimFrame *out) {
    Impl                &s  = *_impl;
    int                  cw = 0, ch = 0, delay = 0;
    const unsigned char *rgba = msga_gif_next(s.gif, &cw, &ch, &delay);
    if (!rgba) { // the end: round again (a GIF with none at all fails)
        if (!s.rewind() || !(rgba = msga_gif_next(s.gif, &cw, &ch, &delay)))
            return false;
    }
    if (tooBig(cw, ch))
        return false;
    // As FrameSink keeps them: cover-resized to the ask shrunk to fit the
    // canvas (never enlarged: the painter scales up), the delay floored.
    int tw = cw, th = ch;
    if (s.w > 0 && s.h > 0) {
        const double k = std::min({1.0, double(cw) / s.w, double(ch) / s.h});
        tw             = std::max(1, int(s.w * k + 0.5));
        th             = std::max(1, int(s.h * k + 0.5));
    }
    const size_t px = size_t(cw) * size_t(ch);
    if (tw != cw || th != ch) {
        if (s.scratch.width() != cw || s.scratch.height() != ch)
            s.scratch = Bitmap(cw, ch);
        premultiplyRgba(rgba, s.scratch.pixels(), px);
        out->frame = coverResize(s.scratch.view(), tw, th);
    } else {
        out->frame = Bitmap(cw, ch);
        premultiplyRgba(rgba, out->frame.pixels(), px);
    }
    out->delayMs = delay <= 10 ? 100 : delay;
    return true;
}

} // namespace gfx
