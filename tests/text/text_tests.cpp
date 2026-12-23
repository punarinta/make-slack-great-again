// text tests: `text_tests <case>` (ctest runs each case separately), or no
// argument for all of them. Uses the machine's installed fonts; cases that
// need a script the machine has no font for say so and pass.
#include "text/fonts.h"
#include "text/glyph_cache.h"
#include "text/text.h"

#include <hb.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>
#include <string>
#include <vector>

using namespace text;
using text::fonts::FontKey;

namespace {

int g_fail = 0;
#define CHECK(c)                                                                                   \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                             \
            ++g_fail;                                                                              \
        }                                                                                          \
    } while (0)

std::unique_ptr<Layout>
lay(const std::string &s, float maxW = 1e9f, float scale = 1, const Style &st = Style{}) {
    AttributedText t;
    t.append(s, st);
    LayoutOptions o;
    o.maxWidth = maxW;
    return Layout::build(t, o, scale);
}

void wrap() {
    const std::string s = "The quick brown fox jumps over the lazy dog and keeps running far away";
    for (float scale : {1.0f, 1.5f, 2.0f}) {
        auto one = lay(s, 1e9f, scale);
        CHECK(one->lineCount() == 1);
        CHECK(std::fabs(one->width() - measure(s, Style{}, scale)) < 0.01f);
        for (float w : {60.f, 120.f, 200.f, 333.f}) {
            auto l = lay(s, w, scale);
            CHECK(l->lineCount() > 1);
            CHECK(l->width() <= w + 0.01f);
            // Every line starts at a word start (after a space), never mid-word.
            for (int i = 1; i < l->lineCount(); ++i) {
                const uint32_t off = l->hitTest({0, l->baseline(i) - 2}).offset;
                CHECK(off > 0 && s[off - 1] == ' ');
            }
            CHECK(l->height() > one->height() * (l->lineCount() - 0.5f));
        }
    }
    // Newlines are mandatory breaks; a trailing one opens an empty line.
    CHECK(lay("a\nb\n\nc")->lineCount() == 4);
    CHECK(lay("a\n")->lineCount() == 2);
    // Long words / URLs break anywhere when they overflow.
    auto url =
        lay("see https://example.com/a/very/long/path/that/does/not/fit/anywhere/at/all", 150);
    CHECK(url->lineCount() >= 3);
    CHECK(url->width() <= 150.01f);
    // CJK breaks between ideographs.
    auto cjk = lay("日本語のテキストはスペースなしで折り返されます", 80);
    CHECK(cjk->lineCount() > 1);
    CHECK(cjk->width() <= 80.01f);
}

void ellipsis() {
    AttributedText t;
    t.append("A fairly long sentence that certainly does not fit on one short line", Style{});
    LayoutOptions o;
    o.maxWidth = 150;
    o.maxLines = 1;
    o.ellipsis = true;
    auto l     = Layout::build(t, o, 1);
    CHECK(l->lineCount() == 1);
    CHECK(l->truncated());
    CHECK(l->width() <= 150.01f);
    std::printf("  ellipsis width %.1f\n", l->width());
    CHECK(l->width() > 100);
    o.maxLines = 2;
    auto l2    = Layout::build(t, o, 1.5f);
    CHECK(l2->lineCount() == 2);
    CHECK(l2->truncated());
    CHECK(l2->width() <= 150.01f);
    o.maxLines = 5;
    auto l5    = Layout::build(t, o, 1);
    CHECK(!l5->truncated());
    // Fits: nothing is cut.
    AttributedText s;
    s.append("short", Style{});
    o.maxLines = 1;
    CHECK(!Layout::build(s, o, 1)->truncated());
}

void emojiCaret() {
    // a | family (ZWJ) | b | flag | c | thumbs up + skin tone | d | e + combining acute | f
    const std::string fam   = "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91"
                              "\xA7\xE2\x80\x8D\xF0\x9F\x91\xA6";
    const std::string flag  = "\xF0\x9F\x87\xB8\xF0\x9F\x87\xAA";
    const std::string thumb = "\xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD";
    const std::string eacute = "e\xCC\x81";
    const std::string heart  = "\xE2\x9D\xA4\xEF\xB8\x8F"; // ❤️ (VS16)
    const std::string s = "a" + fam + "b" + flag + "c" + thumb + "d" + eacute + "f" + heart + "g";
    auto              l = lay(s);
    std::vector<uint32_t> stops = {0};
    uint32_t              off   = 0;
    for (int i = 0; i < 40 && off < s.size(); ++i) {
        off = l->moveCaret(off, 1, 0);
        stops.push_back(off);
    }
    const std::vector<uint32_t> want = {
        0,
        1,
        uint32_t(1 + fam.size()),
        uint32_t(2 + fam.size()),
        uint32_t(2 + fam.size() + flag.size()),
        uint32_t(3 + fam.size() + flag.size()),
        uint32_t(3 + fam.size() + flag.size() + thumb.size()),
        uint32_t(4 + fam.size() + flag.size() + thumb.size()),
        uint32_t(4 + fam.size() + flag.size() + thumb.size() + eacute.size()),
        uint32_t(5 + fam.size() + flag.size() + thumb.size() + eacute.size()),
        uint32_t(5 + fam.size() + flag.size() + thumb.size() + eacute.size() + heart.size()),
        uint32_t(s.size())
    };
    CHECK(stops == want);
    // And back again.
    std::vector<uint32_t> back;
    off = uint32_t(s.size());
    back.push_back(off);
    while (off > 0)
        back.push_back(off = l->moveCaret(off, -1, 0));
    std::vector<uint32_t> rev(want.rbegin(), want.rend());
    CHECK(back == rev);
    // The family draws as one glyph-sized cluster (a ZWJ ligature), not four.
    const float w1 = lay("a" + fam + "b")->width(), w0 = lay("ab")->width();
    const float oneEmoji = lay("\xF0\x9F\x91\xA8")->width();
    if (fonts::emoji() != fonts::kNoFont)
        CHECK(w1 - w0 < oneEmoji * 1.5f);
    else
        std::printf("  (no colour emoji font installed; width check skipped)\n");
}

void rtl() {
    // "abc שלום def": the Hebrew word reads right-to-left inside an LTR line.
    const std::string heb   = "\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D"; // ש ל ו ם
    const std::string s     = "abc " + heb + " def";
    auto              l     = lay(s);
    const float       xShin = l->caretRect(4).x, xLamed = l->caretRect(6).x;
    const float       xMem = l->caretRect(10).x;
    CHECK(xShin > xLamed);
    CHECK(xLamed > xMem);
    CHECK(l->caretRect(0).x < xMem);   // LTR text before stays left
    CHECK(l->caretRect(13).x > xShin); // "def" stays right
    // A pure Arabic paragraph is RTL: its first character sits at the right.
    const std::string ar = "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 \xD8\xA8\xD9\x83"; // مرحبا بك
    auto              a  = lay(ar);
    CHECK(a->caretRect(0).x > a->caretRect(uint32_t(ar.size())).x);
    CHECK(a->caretRect(0).x > a->width() * 0.8f);
    // Numbers inside RTL keep their LTR order: "שלום 123".
    auto           n  = lay(heb + " 123");
    const uint32_t d1 = uint32_t(heb.size() + 1);
    CHECK(n->caretRect(d1).x < n->caretRect(d1 + 2).x);
    // Hit testing inside the Hebrew word maps back to it.
    const HitResult h = l->hitTest({(xShin + xMem) / 2, l->baseline(0) - 3});
    CHECK(h.offset >= 4 && h.offset <= 12);
}

std::string lower(std::string s) {
    for (char &c : s)
        c = c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c;
    return s;
}

// The UI family setting: any installed family by name in any case; empty or
// unknown means the default; monospace text keeps its own family.
void uiFamily() {
    const std::vector<std::string> fams = text::uiFamilies();
    const std::string              def  = text::defaultUiFamily();
    const std::string              mono = fonts::familyName(fonts::primary(Style{.mono = true}));
    std::printf("  %zu ui families, default %s\n", fams.size(), def.c_str());
    CHECK(!fams.empty());
    CHECK(fonts::familyName(fonts::primary(Style{})) == lower(def));
    for (size_t i = 1; i < fams.size(); ++i) // sorted, one entry per family
        CHECK(lower(fams[i - 1]) < lower(fams[i]));
    CHECK(std::find(fams.begin(), fams.end(), def) != fams.end());
    std::string other;
    for (const std::string &f : fams)
        if (lower(f) != lower(def) && lower(f) != mono) {
            other = f;
            break;
        }
    if (other.empty()) {
        std::printf("  (one family installed; switching skipped)\n");
    } else {
        CHECK(text::setUiFamily(lower(other))); // any case
        CHECK(fonts::familyName(fonts::primary(Style{})) == lower(other));
        CHECK(fonts::familyName(fonts::primary(Style{.weight = Weight::Bold})) == lower(other));
        CHECK(fonts::familyName(fonts::primary(Style{.mono = true})) == mono);
        CHECK(!text::setUiFamily(other)); // already set
        CHECK(text::setUiFamily({}));
    }
    CHECK(fonts::familyName(fonts::primary(Style{})) == lower(def));
    CHECK(!text::setUiFamily("No Such Font 259")); // uninstalled: stays the default
    CHECK(!text::setUiFamily(mono));               // not a UI candidate
    CHECK(fonts::familyName(fonts::primary(Style{})) == lower(def));
}

void cjkFallback() {
    Style mono;
    mono.mono = true;
    std::printf(
        "  ui=%s mono=%s emoji=%s faces=%zu\n",
        fonts::familyName(fonts::primary(Style{})).c_str(),
        fonts::familyName(fonts::primary(mono)).c_str(),
        fonts::familyName(fonts::emoji()).c_str(),
        fonts::faceCount()
    );
    const FontKey f = fonts::fallback(0x65E5 /* 日 */, Style{});
    if (f == fonts::kNoFont) {
        std::printf("  (no CJK font installed; skipped)\n");
        return;
    }
    const std::string fam = fonts::familyName(f);
    std::printf("  日 → %s\n", fam.c_str());
    CHECK(fonts::hasGlyph(f, 0x65E5) && fonts::hasGlyph(f, 0x8A9E));
    CHECK(
        fam.find("cjk") != std::string::npos || fam.find("droid") != std::string::npos ||
        fam.find("han") != std::string::npos || fam.find("gothic") != std::string::npos
    );
    CHECK(fonts::hasGlyph(fonts::fallback(0x0634, Style{}), 0x0634)); // Arabic
    CHECK(fonts::hasGlyph(fonts::fallback(0x05D0, Style{}), 0x05D0)); // Hebrew
    const FontKey cyr = fonts::primary(Style{});
    CHECK(fonts::hasGlyph(cyr, 0x0416)); // Cyrillic in the UI font
    // Laid out: three ideographs are about three ems wide (no tofu boxes).
    auto l = lay("日本語", 1e9f, 1);
    CHECK(l->width() > 15 * 2.5f && l->width() < 15 * 3.5f);
}

void hitRoundtrip() {
    AttributedText t;
    Style          b;
    b.weight = Weight::Bold;
    t.append("Hello ", Style{});
    t.append("bold world", b);
    t.append(" and a longer tail that wraps over several lines, with ", Style{});
    t.append("\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D", Style{});
    t.append(" and emoji \xF0\x9F\x98\x80 done.", Style{});
    for (float scale : {1.0f, 1.25f, 2.0f}) {
        LayoutOptions o;
        o.maxWidth = 160;
        auto l     = Layout::build(t, o, scale);
        int  bad   = 0;
        for (uint32_t off = 0; off <= t.text.size(); off = l->moveCaret(off, 1, 0)) {
            const gfx::RectF c = l->caretRect(off);
            const HitResult  h = l->hitTest({c.x + 0.01f, c.y + c.h / 2});
            // A caret at a line end and the next line's start share a spot
            // only through the line break; every other offset maps back.
            if (h.offset != off) {
                const gfx::RectF c2 = l->caretRect(h.offset);
                if (std::fabs(c2.x - c.x) > 0.6f || std::fabs(c2.y - c.y) > 0.5f) {
                    std::printf(
                        "  scale %.2f: off %u → caret (%.1f,%.1f) → hit %u\n",
                        scale,
                        off,
                        c.x,
                        c.y,
                        h.offset
                    );
                    ++bad;
                }
            }
            if (off == t.text.size())
                break;
        }
        CHECK(bad == 0);
    }
    // Links report their id only over their glyphs.
    AttributedText lt;
    Style          link;
    link.linkId = 42;
    lt.append("go to ", Style{});
    lt.append("example.com", link);
    auto       l = Layout::build(lt, LayoutOptions{}, 1);
    const auto c = l->caretRect(8);
    CHECK(l->hitTest({c.x, c.y + c.h / 2}).linkId == 42);
    CHECK(l->hitTest({1, c.y + c.h / 2}).linkId == 0);
    CHECK(!l->hitTest({l->width() + 20, c.y + c.h / 2}).inside);
}

void inlineBox() {
    AttributedText t;
    t.append("hi ", Style{});
    Style box;
    box.inlineBoxId = 7;
    box.boxWidth    = 22;
    box.boxHeight   = 22;
    t.append(":custom:", box);
    t.append(" there", Style{});
    auto l = Layout::build(t, LayoutOptions{}, 1);
    CHECK(l->boxes().size() == 1);
    if (l->boxes().empty())
        return;
    const InlineBox &b = l->boxes()[0];
    std::printf(
        "  box %.1f,%.1f %.1fx%.1f; hi=%.1f width %.1f height %.1f baseline %.1f\n",
        b.rect.x,
        b.rect.y,
        b.rect.w,
        b.rect.h,
        measure("hi ", Style{}, 1),
        l->width(),
        l->height(),
        l->baseline(0)
    );
    CHECK(b.id == 7);
    CHECK(std::fabs(b.rect.x - measure("hi ", Style{}, 1)) < 0.6f);
    CHECK(b.rect.w == 22 && b.rect.h == 22);
    CHECK(b.rect.y >= 0 && b.rect.bottom() <= l->height() + 0.01f);
    // Roughly centred on the text: the box straddles the baseline.
    CHECK(b.rect.y < l->baseline(0) && b.rect.bottom() > l->baseline(0));
    CHECK(
        std::fabs(l->width() - (measure("hi ", Style{}, 1) + 22 + measure(" there", Style{}, 1))) <
        0.6f
    );
    // Atomic for the caret: one step over it.
    CHECK(l->moveCaret(3, 1, 0) == 3 + 8);
    CHECK(l->moveCaret(11, -1, 0) == 3);
    // A box too wide for the rest of the line wraps as a unit.
    LayoutOptions o;
    o.maxWidth = measure("hi ", Style{}, 1) + 10;
    auto w     = Layout::build(t, o, 1);
    CHECK(w->lineCount() >= 2);
    CHECK(w->boxes().size() == 1 && w->boxes()[0].rect.x < 0.01f);
}

void styleBoundary() {
    const std::string s   = "Hello World, AV Ty To";
    const float       w   = lay(s)->width();
    int               bad = 0;
    for (size_t cut = 1; cut < s.size(); ++cut) {
        AttributedText t;
        Style          a, b;
        b.color     = gfx::rgb(0xff0000);
        b.underline = true;
        b.linkId    = 3;
        t.append(s.substr(0, cut), a);
        t.append(s.substr(cut), b);
        const float w2 = Layout::build(t, LayoutOptions{}, 1)->width();
        if (std::fabs(w2 - w) > 0.001f)
            ++bad, std::printf("  cut %zu: %.3f vs %.3f\n", cut, w2, w);
    }
    CHECK(bad == 0);
}

void wordSelect() {
    const std::string s = "hello, world foo_bar  x";
    auto              l = lay(s);
    CHECK(l->wordStart(2) == 0 && l->wordEnd(2) == 5);
    CHECK(l->wordStart(5) == 5 && l->wordEnd(5) == 6); // the comma alone
    CHECK(l->wordStart(9) == 7 && l->wordEnd(9) == 12);
    CHECK(l->wordStart(15) == 13 && l->wordEnd(15) == 20);
    CHECK(l->wordStart(21) == 20 && l->wordEnd(21) == 22); // the double space
    CHECK(l->wordEnd(uint32_t(s.size())) == s.size());
}

// Layout decodes with base's strict utf8::decode: an overlong '/', a UTF-16
// surrogate and a value above U+10FFFF are U+FFFD per byte (as HarfBuzz sees
// them), never a code point the caret skips over in one step.
void malformedUtf8() {
    const std::string     s = "a\xC0\xAF"
                              "b\xED\xA0\x80"
                              "c\xF4\x90\x80\x80"
                              "d";
    auto                  l = lay(s);
    std::vector<uint32_t> stops;
    for (uint32_t off = 0; off < s.size();)
        stops.push_back(off = l->moveCaret(off, 1, 0));
    std::vector<uint32_t> want;
    for (uint32_t i = 1; i <= s.size(); ++i)
        want.push_back(i);
    CHECK(stops == want);
    // A double-click on a malformed byte selects just that byte.
    CHECK(l->wordStart(1) == 1 && l->wordEnd(1) == 2);
}

void glyphCache() {
    gfx::Bitmap  bmp(400, 200);
    gfx::Painter p(bmp.view(), 1.5f);
    p.fillRect({0, 0, 400, 200}, gfx::rgb(0xffffff));
    cache::setBudget(256 * 1024);
    for (int size = 8; size < 60; size += 3) {
        Style st;
        st.size = float(size);
        AttributedText t;
        t.append("The quick brown fox 0123456789 ÅÄÖ ЖЩ", st);
        Layout::build(t, LayoutOptions{}, 1.5f)->paint(p, {0, 0});
    }
    std::printf("  cache: %zu bytes, %zu glyphs\n", cache::bytesUsed(), cache::glyphCount());
    CHECK(cache::bytesUsed() <= 256 * 1024 + 256 * 1024);
    // Something dark was drawn.
    int dark = 0;
    for (int i = 0; i < 400 * 200; ++i)
        dark += (bmp.pixels()[i] & 0xff) < 128;
    CHECK(dark > 200);
    cache::setBudget(8u << 20);
}

// Eviction stress: a budget of a few pages forces constant eviction; every
// glyph the cache hands back (fresh or found again after many evictions)
// must match a direct rasterisation, and the entry count must stay what the
// table really holds.
bool sameAsRaster(FontKey f, uint32_t gid, uint32_t ppem, int phase) {
    const cache::Glyph *g    = cache::get(f, gid, ppem, phase);
    const cache::Glyph  copy = *g;
    fonts::Raster       r;
    const bool          ok = fonts::rasterize(f, gid, ppem, phase, &r) && r.w > 0 && r.h > 0;
    if (!ok)
        return copy.page == 0xFFFF;
    if (copy.page == 0xFFFF || copy.w != r.w || copy.h != r.h || copy.left != r.left ||
        copy.top != r.top || copy.color != r.color)
        return false;
    if (r.color) {
        const gfx::BitmapView v = cache::colorView(copy);
        for (int y = 0; y < r.h; ++y)
            if (std::memcmp(
                    v.pixels + size_t(y) * v.stride, r.argb + size_t(y) * r.pitch, size_t(r.w) * 4
                ))
                return false;
    } else {
        const gfx::Mask8 m = cache::mask(copy);
        for (int y = 0; y < r.h; ++y)
            for (int x = 0; x < r.w; ++x)
                if (m.data[size_t(y) * m.stride + size_t(x)] != r.gamma[r.a8[y * r.pitch + x]])
                    return false;
    }
    return true;
}

void glyphCacheEvict() {
    const FontKey f = fonts::primary(Style{}), emoji = fonts::emoji();
    CHECK(f != fonts::kNoFont);
    cache::setBudget(3 * 64 * 1024);
    int      bad = 0, checks = 0;
    uint32_t seed = 12345;
    auto     rnd  = [&] { return seed = seed * 1103515245u + 12345u, seed >> 8; };
    for (int round = 0; round < 6000; ++round) {
        const uint32_t gid   = 1 + rnd() % 200;
        const uint32_t ppem  = (10 + rnd() % 60) * 64;
        const int      phase = int(rnd() % 4);
        const FontKey  font  = emoji != fonts::kNoFont && round % 50 == 0 ? emoji : f;
        bad += !sameAsRaster(font, gid, ppem, phase);
        // Found again at once: the same entry, no second rasterisation.
        const cache::Glyph *a = cache::get(font, gid, ppem, phase);
        bad += a != cache::get(font, gid, ppem, phase);
        bad += !cache::consistent();
        ++checks;
        if (round % 7 == 0)
            cache::tick();
    }
    std::printf(
        "  %d checks, %zu glyphs, %zu bytes\n", checks, cache::glyphCount(), cache::bytesUsed()
    );
    CHECK(bad == 0);
    CHECK(cache::bytesUsed() <= 512 * 1024);
    cache::setBudget(8u << 20);
}

// inkBounds is the box of what paint() draws from a whole-pixel origin: the
// side bearings and the blank edges of the glyph masks are not in it.
// inkLean: a "1"'s ink mass sits right of its ink box's centre (the flag is
// light), a symmetric "0" has none, and it is per glyph: "11" leans like "1",
// and a "+" after "99" does not pull the string's lean towards it.
void inkLean() {
    CHECK(lay("")->inkLean() == 0);
    for (float scale : {1.0f, 1.5f, 2.0f}) {
        Style st;
        st.size         = 11.7f;
        st.weight       = Weight::Bold;
        const float px  = 1 / scale;
        const float one = lay("1", 1e9f, scale, st)->inkLean();
        CHECK(one > px / 2);
        CHECK(std::fabs(lay("0", 1e9f, scale, st)->inkLean()) < px / 2);
        CHECK(std::fabs(lay("11", 1e9f, scale, st)->inkLean() - one) < px / 2);
        CHECK(std::fabs(lay("99+", 1e9f, scale, st)->inkLean()) < px);
    }
}

void inkBounds() {
    CHECK(lay("")->inkBounds().w == 0);
    CHECK(lay(" ")->inkBounds().w == 0);
    for (float scale : {1.0f, 1.5f, 2.0f}) {
        for (const char *s : {"1", "5", "99+", "Wg"}) {
            Style st;
            st.size        = 10.1f;
            st.weight      = Weight::Bold;
            st.color       = gfx::rgb(0x000000);
            auto       l   = lay(s, 1e9f, scale, st);
            const auto ink = l->inkBounds();
            CHECK(ink.w > 0 && ink.h > 0);
            CHECK(ink.w <= l->width() + 1 / scale); // the ink, not the advance
            CHECK(ink.y > 0 && ink.bottom() <= l->height());
            gfx::Bitmap  bmp(64, 64);
            gfx::Painter p(bmp.view(), scale);
            p.fillRect({0, 0, 64, 64}, gfx::rgb(0xffffff));
            l->paint(p, {4, 4}); // whole device pixels at every scale here
            // Every clearly dark pixel is inside, and each edge touches ink.
            const int x0     = int(std::lround((4 + ink.x) * scale)),
                      x1     = x0 + int(std::lround(ink.w * scale));
            const int y0     = int(std::lround((4 + ink.y) * scale)),
                      y1     = y0 + int(std::lround(ink.h * scale));
            bool      inside = true, l0 = false, r0 = false, t0 = false, b0 = false;
            for (int y = 0; y < 64; ++y)
                for (int x = 0; x < 64; ++x) {
                    const int v = int(bmp.pixels()[y * 64 + x] & 0xff);
                    if (v < 192 && (x < x0 || x >= x1 || y < y0 || y >= y1))
                        inside = false;
                    if (v < 250) {
                        l0 = l0 || x == x0, r0 = r0 || x == x1 - 1;
                        t0 = t0 || y == y0, b0 = b0 || y == y1 - 1;
                    }
                }
            CHECK(inside && l0 && r0 && t0 && b0);
        }
    }
}

void perf() {
    AttributedText t;
    Style          bold, code, link, it;
    bold.weight     = Weight::Bold;
    code.mono       = true;
    code.background = gfx::rgb(0xf0f0f0);
    link.color      = gfx::rgb(0x1264a3);
    link.linkId     = 1;
    it.italic       = true;
    t.append("Hey ", Style{});
    t.append("@robin", link);
    t.append(", I pushed the fix for ", Style{});
    t.append("layout.cpp", code);
    t.append(" — the wrapping bug was in the ", Style{});
    t.append("greedy line filler", bold);
    t.append(" \xF0\x9F\x8E\x89 and it should now handle long URLs like ", Style{});
    t.append("https://example.com/some/path?q=1", link);
    t.append(" properly. Let me know if ", Style{});
    t.append("anything", it);
    t.append(" looks off \xF0\x9F\x91\x8D", Style{});
    LayoutOptions o;
    o.maxWidth = 520;
    std::printf(
        "  message: %zu bytes, %d lines\n", t.text.size(), Layout::build(t, o, 1)->lineCount()
    );
    gfx::Bitmap  bmp(1100, 300);
    gfx::Painter p(bmp.view(), 2);
    for (int i = 0; i < 50; ++i) // warm caches (fonts, fallback, glyphs)
        Layout::build(t, o, 2)->paint(p, {0, 0});
    // Against shaping the same text once with bare HarfBuzz, in turns: a busy
    // machine slows both, so the ratio holds where microseconds don't.
    hb_font_t   *font   = fonts::hbFont(fonts::primary(Style{}), 0);
    hb_buffer_t *buf    = hb_buffer_create();
    const auto   timeUs = [](int n, auto &&fn) {
        const std::clock_t t0 = std::clock();
        for (int i = 0; i < n; ++i)
            fn();
        return double(std::clock() - t0) * 1e6 / CLOCKS_PER_SEC / n;
    };
    std::vector<double> layouts, ratios;
    for (int round = 0; round < 41; ++round) {
        const double layoutUs = timeUs(100, [&] { Layout::build(t, o, 2); });
        const double shapeUs  = timeUs(400, [&] {
            hb_buffer_reset(buf);
            hb_buffer_add_utf8(buf, t.text.data(), int(t.text.size()), 0, int(t.text.size()));
            hb_buffer_guess_segment_properties(buf);
            hb_shape(font, buf, nullptr, 0);
        });
        layouts.push_back(layoutUs);
        ratios.push_back(layoutUs / std::max(shapeUs, 1e-3));
    }
    hb_buffer_destroy(buf);
    std::sort(layouts.begin(), layouts.end());
    std::sort(ratios.begin(), ratios.end());
    const double ratio   = ratios[ratios.size() / 2];
    const auto   l       = Layout::build(t, o, 2);
    const double paintUs = timeUs(2000, [&] { l->paint(p, {0, 0}); });
    std::printf(
        "  layout %.1f us, %.2fx its shaping (%.2f-%.2f); paint %.1f us (scale 2)\n",
        layouts[layouts.size() / 2],
        ratio,
        ratios.front(),
        ratios.back(),
        paintUs
    );
    CHECK(ratio < 12); // 7-8 in a debug build, less in an optimized one
}

// The colour emoji font renders in colour: CBDT (Noto Color Emoji, Linux),
// sbix (Apple Color Emoji, which also carries placeholder outlines) and COLR
// (Segoe UI Emoji, Windows) all come out as premultiplied ARGB.
void emojiColor() {
    const FontKey k = fonts::emoji();
    if (k == fonts::kNoFont) {
        std::printf("  no colour emoji font installed; skipped\n");
        return;
    }
    std::printf("  emoji font: %s\n", fonts::familyName(k).c_str());
    hb_codepoint_t gid = 0;
    CHECK(hb_font_get_nominal_glyph(fonts::hbFont(k, 0), 0x1F600, &gid)); // 😀
    // 30 and 36 fall between Apple Color Emoji's strikes (20 26 32 40 …).
    for (uint32_t px : {20u, 30u, 36u, 64u}) {
        fonts::Raster r;
        CHECK(fonts::rasterize(k, gid, px * 64, 0, &r));
        CHECK(r.color && r.argb);
        std::printf("  %upx: %dx%d\n", px, r.w, r.h);
        // Sized for the requested pixel size, whatever strike it came from.
        CHECK(r.w >= int(px) * 3 / 4 && r.w <= int(px) * 3 / 2);
        CHECK(r.h >= int(px) * 3 / 4 && r.h <= int(px) * 3 / 2);
        bool tinted = false; // a pixel that is neither grey nor transparent
        for (int y = 0; r.argb && y < r.h; ++y)
            for (int x = 0; x < r.w; ++x) {
                const uint32_t c  = r.argb[size_t(y) * r.pitch + x];
                const int      cr = (c >> 16) & 255, cg = (c >> 8) & 255, cb = c & 255;
                tinted = tinted ||
                         ((c >> 24) > 128 && (std::abs(cr - cg) > 40 || std::abs(cg - cb) > 40));
            }
        CHECK(tinted);
    }
}

// Emoji reach the canvas in colour through the whole pipeline (itemize,
// shape, cache, paint), in the sizes and sequences the app draws: the status
// presets, a VS16 heart, a ZWJ sequence, a flag, a Unicode 14 face.
// MSGA_TEXT_DUMP=<file.ppm> writes the canvas out for a look.
void emojiPaint() {
    if (fonts::emoji() == fonts::kNoFont) {
        std::printf("  no colour emoji font installed; skipped\n");
        return;
    }
    const char *const items[] = {
        "\xF0\x9F\x93\x85",                             // 📅 calendar
        "\xF0\x9F\x9A\x8C",                             // 🚌 bus
        "\xF0\x9F\xA4\x92",                             // 🤒 thermometer
        "\xF0\x9F\x8C\xB4",                             // 🌴 palm tree
        "\xF0\x9F\x8F\xA1",                             // 🏡 house with garden
        "\xE2\x9D\xA4\xEF\xB8\x8F",                     // ❤️ (VS16)
        "\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x92\xBB", // 👩‍💻 (ZWJ)
        "\xF0\x9F\x87\xB8\xF0\x9F\x87\xAA",             // 🇸🇪
        "\xF0\x9F\xAB\xA0", // 🫠 melting face: not in Apple's 40/48/52 strikes
    };
    constexpr int   kItems = int(std::size(items));
    constexpr float kScale = 2, kCell = 40;
    gfx::Bitmap     canvas(int(kCell * kScale * kItems), int(kCell * kScale * 3));
    gfx::Painter    p(canvas.view(), kScale);
    p.fillRect({0, 0, kCell * kItems, kCell * 3}, gfx::rgb(0xffffff));
    int row = 0;
    for (float size : {13.f, 18.f, 22.f}) { // 26, 36, 44 physical px
        for (int i = 0; i < kItems; ++i) {
            Style st;
            st.size = size;
            auto l  = lay(items[i], 1e9f, kScale, st);
            l->paint(p, {kCell * float(i) + 4, kCell * float(row) + 4});
            int tinted = 0;
            for (int y = int(kCell * kScale * row); y < int(kCell * kScale * (row + 1)); ++y)
                for (int x = int(kCell * kScale * i); x < int(kCell * kScale * (i + 1)); ++x) {
                    const uint32_t c  = canvas.view().pixels[size_t(y) * canvas.view().stride + x];
                    const int      cr = (c >> 16) & 255, cg = (c >> 8) & 255, cb = c & 255;
                    tinted += std::abs(cr - cg) > 40 || std::abs(cg - cb) > 40;
                }
            if (tinted < int(size * size) / 4)
                std::printf("  %gpx item %d: %d coloured pixels\n", size, i, tinted);
            CHECK(tinted >= int(size * size) / 4);
        }
        ++row;
    }
    if (const char *dump = std::getenv("MSGA_TEXT_DUMP")) {
        if (FILE *f = std::fopen(dump, "wb")) {
            const gfx::BitmapView v = canvas.view();
            std::fprintf(f, "P6\n%d %d\n255\n", v.width, v.height);
            for (int y = 0; y < v.height; ++y)
                for (int x = 0; x < v.width; ++x) {
                    const uint32_t c      = v.pixels[size_t(y) * v.stride + x];
                    const uint8_t  rgb[3] = {uint8_t(c >> 16), uint8_t(c >> 8), uint8_t(c)};
                    std::fwrite(rgb, 1, 3, f);
                }
            std::fclose(f);
        }
    }
}

// A colour emoji sits where the native renderers put it: its ink centred
// about 3/8 em above the baseline, near the middle of a digit beside it.
// Apple Color Emoji's sbix strikes start at the baseline, which drawn as
// stored leaves the face 1/8 em too high (issue #99: reaction pills).
void emojiVertical() {
    if (fonts::emoji() == fonts::kNoFont) {
        std::printf("  no colour emoji font installed; skipped\n");
        return;
    }
    for (float scale : {1.f, 2.f})
        for (float size : {13.f, 15.f, 18.f, 24.f, 32.f}) {
            Style st;
            st.size            = size;
            auto        l      = lay("\xF0\x9F\x98\x84", 1e9f, scale, st); // 😄
            const auto  ink    = l->inkBounds();
            const float centre = l->baseline(0) - (ink.y + ink.h / 2);
            std::printf(
                "  %gpx @%gx: ink centre %.2f em above the baseline\n", size, scale, centre / size
            );
            CHECK(centre > 0.30f * size && centre < 0.45f * size);
        }
}

// COLRv1 paint graphs (Noto Color Emoji as Fedora ships it, issue #102) on
// assets/fonts/colrv1-test.ttf: each glyph sampled at points whose colour
// follows from its paints (see make_colrv1_test.py). ctest points the font
// index at that font alone; run elsewhere, the case skips.
void colrV1() {
    const FontKey k = fonts::fallback(0xE000, Style{});
    if (k == fonts::kNoFont || fonts::familyName(k) != "msga colrv1 test") {
        std::printf("  MSGA_NEXT_FONT_DIRS is not tests/assets/fonts; skipped\n");
        return;
    }
    constexpr float kPpem = 100, kScale = kPpem / 1000; // the font has 1000 units per em
    struct Probe {
        uint32_t cp;
        float    x, y;      // font units
        uint32_t want;      // premultiplied 0xAARRGGBB
        int      tolerance; // per channel
    };
    const Probe probes[] = {
        {0xE000, 200, 0, 0xffff0000, 24},    // linear: p0 red
        {0xE000, 335, -45, 0xffffd900, 24},  // halfway, turned by p2: yellow
        {0xE000, 470, -90, 0xff0000ff, 24},  // p1 projected: blue
        {0xE000, 605, -135, 0xffffd900, 32}, // reflect: back to yellow
        {0xE001, 400, 250, 0xffff2b00, 40},  // radial inside the start circle, repeat
        {0xE002, 350, 450, 0xff009900, 24},  // sweep at 135°: green
        {0xE002, 650, 326, 0xffff0000, 8},   // before the start angle: padded red
        {0xE003, 500, 300, 0xffff0000, 8},   // rotated box
        {0xE003, 150, 700, 0xffffd900, 8},   // backdrop
        {0xE004, 500, 300, 0x00000000, 8},   // dest-out hole
        {0xE004, 100, 700, 0xff0000ff, 160}, // outside the disc: the gradient, opaque
        {0xE005, 640, 600, 0xff4cc84c, 110}, // 70 % green over the reused gradient
        {0xE006, 300, 300, 0xffc6c6ff, 12},  // hue of blue on yellow
        {0xE006, 750, 500, 0xffff0099, 12},  // screen: red on purple
        {0xE006, 750, 50, 0xff9a00af, 12},   // soft light: half white on purple
        {0xE006, 880, 380, 0xff800099, 12},  // purple backdrop alone
        {0xE007, 200, 600, 0x80800000, 8},   // red at alpha 0.5
        {0xE007, 500, 300, 0xff000000, 8},   // foreground colour: black
    };
    for (const Probe &pr : probes) {
        hb_codepoint_t gid = 0;
        CHECK(hb_font_get_nominal_glyph(fonts::hbFont(k, 0), pr.cp, &gid));
        fonts::Raster r;
        CHECK(fonts::rasterize(k, gid, uint32_t(kPpem * 64), 0, &r));
        CHECK(r.color && r.argb);
        if (!r.argb)
            continue;
        const int u   = int(std::floor(pr.x * kScale)) - r.left;
        const int v   = r.top - 1 - int(std::floor(pr.y * kScale));
        uint32_t  got = 0;
        if (u >= 0 && v >= 0 && u < r.w && v < r.h)
            got = r.argb[size_t(v) * r.pitch + u];
        bool ok = true;
        for (int s = 0; s < 32; s += 8)
            ok = ok && std::abs(int((got >> s) & 255) - int((pr.want >> s) & 255)) <= pr.tolerance;
        if (!ok)
            std::printf("  U+%04X at (%g, %g): %08x, want %08x\n", pr.cp, pr.x, pr.y, got, pr.want);
        CHECK(ok);
    }
}

// The pixels a layout paints at `scale` on a fixed backdrop (paintAs `as`).
std::vector<uint32_t> pixels(const Layout &l, float scale, const gfx::Color *as = nullptr) {
    gfx::Bitmap  bmp(320, 80);
    gfx::Painter p(bmp.view(), scale);
    p.fillRect({0, 0, 320 / scale, 80 / scale}, 0xff336699);
    if (as)
        l.paintAs(p, {3.25f, 4}, *as);
    else
        l.paint(p, {3.25f, 4});
    return {bmp.pixels(), bmp.pixels() + 320 * 80};
}

// M6: a colour change recolours the shaped text (setColor), and a selection
// paints white from the same shaping (paintAs): both pixel-identical to a
// layout built in that colour, and neither builds a layout.
// Layout::build from an rvalue takes the text over: the same layout as from
// a copy, pixel for pixel.
void buildMove() {
    AttributedText t;
    Style          bold, code;
    bold.weight     = Weight::Bold;
    code.mono       = true;
    code.background = gfx::rgb(0xf0f0f0);
    t.append("Move or copy: ", Style{});
    t.append("the same", bold);
    t.append(" layout.cpp \xF0\x9F\x8E\x89 wraps here and there", code);
    LayoutOptions o;
    o.maxWidth           = 120;
    auto           a     = Layout::build(t, o, 1.5f);
    AttributedText moved = t;
    auto           b     = Layout::build(std::move(moved), o, 1.5f);
    CHECK(
        a->lineCount() == b->lineCount() && a->width() == b->width() && a->height() == b->height()
    );
    for (uint32_t off = 0; off <= t.text.size(); ++off) {
        const gfx::RectF ca = a->caretRect(off), cb = b->caretRect(off);
        CHECK(ca.x == cb.x && ca.y == cb.y && ca.h == cb.h);
        CHECK(a->moveCaret(off, 1, 0) == b->moveCaret(off, 1, 0));
        CHECK(a->wordEnd(off) == b->wordEnd(off));
    }
    gfx::Bitmap  pa(300, 200), pb(300, 200);
    gfx::Painter qa(pa.view(), 1.5f), qb(pb.view(), 1.5f);
    a->paint(qa, {3, 4});
    b->paint(qb, {3, 4});
    CHECK(std::memcmp(pa.pixels(), pb.pixels(), 300 * 200 * 4) == 0);
    CHECK(layoutPlain("plain", Style{}, 1)->width() == measure("plain", Style{}, 1));
}

void recolor() {
    for (float scale : {1.f, 1.5f}) {
        Style a;
        a.size          = 14;
        a.color         = 0xff1d1c1d;
        Style link      = a;
        link.color      = 0xff1264a3;
        link.underline  = true;
        Style code      = a;
        code.mono       = true;
        code.background = 0xffeeeeee;
        AttributedText t;
        t.append("Hello ", a);
        t.append("link", link);
        t.append(" and code ", a);
        t.append("x()", code);
        t.append(" \xF0\x9F\x98\x80 done", a);
        LayoutOptions  o;
        auto           l = Layout::build(t, o, scale);
        // The selected look as Label built it: every span white, fills clear.
        AttributedText w = t;
        for (Span &sp : w.spans) {
            sp.style.color = 0xffffffff;
            if (sp.style.background)
                sp.style.background = 0x00ffffff;
        }
        auto             white = Layout::build(w, o, scale);
        const gfx::Color wc    = 0xffffffff;
        CHECK(pixels(*l, scale, &wc) == pixels(*white, scale));
        CHECK(pixels(*l, scale) != pixels(*white, scale));
        // One colour for the whole text (a plain label's hover colour).
        Style hov = a;
        hov.color = 0xffd1d2d3;
        AttributedText plain, plain2;
        plain.append("Sidebar row \xE2\x80\x94 general", a);
        plain2.append("Sidebar row \xE2\x80\x94 general", hov);
        auto         pl     = Layout::build(plain, o, scale);
        const auto   want   = pixels(*Layout::build(plain2, o, scale), scale);
        const size_t n0     = layoutBuilds();
        const auto   before = pixels(*pl, scale);
        pl->setColor(hov.color);
        CHECK(before != want);
        CHECK(pixels(*pl, scale) == want);
        CHECK(pixels(*l, scale, &wc) == pixels(*white, scale));
        CHECK(layoutBuilds() == n0);
    }
}

// M8: measure() answers what a layout of the same text would: another size,
// weight, scale or text is another answer; colour changes nothing.
void measureCache() {
    Style s;
    s.size                = 13;
    const std::string txt = "measure-cache-" + std::to_string(std::rand());
    const float       w1  = measure(txt, s, 1.25f);
    CHECK(measure(txt, s, 1.25f) == w1);
    Style red = s;
    red.color = 0xffff0000; // colour doesn't shape
    CHECK(measure(txt, red, 1.25f) == w1);
    CHECK(w1 == lay(txt, 1e9f, 1.25f, s)->width());
    Style bold  = s;
    bold.weight = Weight::Bold;
    CHECK(measure(txt, bold, 1.25f) == lay(txt, 1e9f, 1.25f, bold)->width());
    CHECK(measure(txt, s, 2.f) == lay(txt, 1e9f, 2.f, s)->width());
    CHECK(measure(txt + "x", s, 1.25f) == lay(txt + "x", 1e9f, 1.25f, s)->width());
    CHECK(measure(txt, bold, 1.25f) != w1);
}

// A hovered link's underline is paint-time only: setUnderlinedLink paints
// exactly what a layout built with that span underlined paints, and 0 (or
// another id) paints the plain text again.
void underlineLink() {
    Style a, link;
    link.color  = 0xff1264a3;
    link.linkId = 7;
    AttributedText t;
    t.append("see the ", a);
    t.append("docs", link);
    t.append(" here", a);
    AttributedText u = t;
    for (Span &sp : u.spans)
        if (sp.style.linkId == 7)
            sp.style.underline = true;
    for (float scale : {1.f, 1.5f}) {
        auto         l     = Layout::build(t, {}, scale);
        const auto   plain = pixels(*l, scale);
        const size_t n0    = layoutBuilds();
        l->setUnderlinedLink(7);
        const auto under = pixels(*l, scale);
        CHECK(under != plain);
        CHECK(under == pixels(*Layout::build(u, {}, scale), scale));
        const gfx::Color white = 0xffffffff;
        CHECK(pixels(*l, scale, &white) == pixels(*Layout::build(u, {}, scale), scale, &white));
        l->setUnderlinedLink(8);
        CHECK(pixels(*l, scale) == plain);
        l->setUnderlinedLink(0);
        CHECK(pixels(*l, scale) == plain);
        CHECK(layoutBuilds() == n0 + 2); // only the two reference layouts
    }
}

// Selection rects come out left to right with adjacent graphemes merged,
// also inside a right-to-left ligature (lam-alef: two graphemes, one glyph)
// and when wrapped; selecting from a later line skips the earlier ones.
void selectionOrder() {
    const std::string la = "\xD9\x84\xD8\xA7"; // لا
    auto              l  = lay(la + " " + la);
    const auto        r1 = l->selectionRects(0, 2), r2 = l->selectionRects(2, 4);
    const auto        both = l->selectionRects(0, 4);
    CHECK(r1.size() == 1 && r2.size() == 1);
    if (r1.size() != 1 || r2.size() != 1)
        return;
    CHECK(both.size() == 1);
    const float x0 = std::min(r1[0].x, r2[0].x);
    const float x1 = std::max(r1[0].x + r1[0].w, r2[0].x + r2[0].w);
    CHECK(std::fabs(both[0].x - x0) < 0.01f && std::fabs(both[0].x + both[0].w - x1) < 0.01f);
    // Mixed text, wrapped: per line, rects ascend and don't overlap.
    const std::string heb = "\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D";
    std::string       s;
    for (int i = 0; i < 12; ++i)
        s += "word " + heb + " " + la + " 123 ";
    auto w = lay(s, 160);
    CHECK(w->lineCount() > 3);
    for (uint32_t from : {0u, 7u, uint32_t(s.size() / 2)}) {
        const auto rs = w->selectionRects(from, uint32_t(s.size()));
        CHECK(!rs.empty());
        for (size_t i = 1; i < rs.size(); ++i)
            if (rs[i].y == rs[i - 1].y)
                CHECK(rs[i].x >= rs[i - 1].x + rs[i - 1].w - 0.01f);
            else
                CHECK(rs[i].y > rs[i - 1].y);
        // The first rect is the line the selection starts on: it spans the
        // caret, and nothing above. (A line can be taller than its caret
        // when a fallback font is.)
        const gfx::RectF c = w->caretRect(from);
        CHECK(rs.front().y <= c.y + 0.5f && rs.front().y + rs.front().h >= c.y + c.h - 0.5f);
    }
}

// Long lines: stepping back (prevGrapheme) and word starts land where
// stepping forward does, wrapped or not, through clusters of every kind and
// right-to-left runs.
void caretLongLine() {
    const std::string flag   = "\xF0\x9F\x87\xB8\xF0\x9F\x87\xAA";
    const std::string eacute = "e\xCC\x81";
    const std::string zwj    = "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9";
    const std::string hebrew = "\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D";
    std::string       s;
    for (int i = 0; i < 150; ++i)
        s += "word " + flag + eacute + " " + hebrew + " " + zwj + "x, ";
    for (float maxW : {1e9f, 180.f}) {
        auto                  l = lay(s, maxW);
        std::vector<uint32_t> fwd{0};
        for (uint32_t off = 0; off < s.size();) {
            const uint32_t next = l->moveCaret(off, 1, 0);
            if (next <= off)
                break;
            fwd.push_back(off = next);
        }
        CHECK(fwd.back() == s.size());
        std::vector<uint32_t> back{uint32_t(s.size())};
        for (uint32_t off = uint32_t(s.size()); off > 0;) {
            const uint32_t prev = l->moveCaret(off, -1, 0);
            if (prev >= off)
                break;
            back.push_back(off = prev);
        }
        CHECK(std::vector<uint32_t>(back.rbegin(), back.rend()) == fwd);
        // A caret inside a cluster steps back to the cluster's start.
        const uint32_t inFlag = uint32_t(s.find(flag) + 4);
        CHECK(l->moveCaret(inFlag, -1, 0) == s.find(flag));
    }
    // One long word: its start is found from its end.
    const std::string word(4000, 'a');
    auto              w = lay("x " + word);
    CHECK(w->wordStart(uint32_t(2 + word.size())) == 2);
    CHECK(w->wordStart(1000) == 2);
}

// Optical size and tracking (macOS): San Francisco's opsz follows the point
// size, clamped to its axis (17..96, default 28), and HarfBuzz gets one font
// per point size for trak instead of a shared font changed while shaping.
// Elsewhere keys and fonts don't depend on the size.
// Two layouts of the same text that must be the same in everything a
// caller can see: size, lines, boxes, hits, carets, selections, words.
bool sameLayout(const Layout &a, const Layout &b, const std::string &text, const char *what) {
    int        bad  = 0;
    const auto near = [](float x, float y) { return std::fabs(x - y) < 0.001f; };
    const auto rect = [&](const gfx::RectF &x, const gfx::RectF &y) {
        return near(x.x, y.x) && near(x.y, y.y) && near(x.w, y.w) && near(x.h, y.h);
    };
    if (!near(a.width(), b.width()) || !near(a.height(), b.height()) ||
        a.lineCount() != b.lineCount() || a.truncated() != b.truncated())
        ++bad;
    for (int i = 0; !bad && i < a.lineCount(); ++i)
        if (!near(a.baseline(i), b.baseline(i)) || !rect(a.lineRect(i), b.lineRect(i)))
            ++bad;
    if (a.boxes().size() != b.boxes().size())
        ++bad;
    for (size_t i = 0; !bad && i < a.boxes().size(); ++i)
        if (a.boxes()[i].id != b.boxes()[i].id || !rect(a.boxes()[i].rect, b.boxes()[i].rect))
            ++bad;
    for (float y = -2; !bad && y < a.height() + 4; y += 3.5f)
        for (float x = -3; !bad && x < a.width() + 6; x += 4.25f) {
            const HitResult h = a.hitTest({x, y}), k = b.hitTest({x, y});
            if (h.offset != k.offset || h.linkId != k.linkId || h.inside != k.inside)
                ++bad;
        }
    for (uint32_t off = 0; !bad && off <= text.size(); ++off) {
        if (!rect(a.caretRect(off), b.caretRect(off)))
            ++bad;
        for (int dy : {-1, 1})
            if (a.moveCaret(off, 0, dy) != b.moveCaret(off, 0, dy))
                ++bad;
        if (a.wordStart(off) != b.wordStart(off) || a.wordEnd(off) != b.wordEnd(off))
            ++bad;
    }
    for (uint32_t from = 0; !bad && from < text.size(); from += 5) {
        const auto x = a.selectionRects(from, uint32_t(text.size()) - from / 2);
        const auto y = b.selectionRects(from, uint32_t(text.size()) - from / 2);
        if (x.size() != y.size())
            ++bad;
        for (size_t i = 0; !bad && i < x.size(); ++i)
            if (!rect(x[i], y[i]))
                ++bad;
    }
    if (bad)
        std::printf("  differs: %s\n", what);
    return !bad;
}

void rewrap() {
    // A width change keeps the shaping and redoes only the lines: whatever it
    // gives must be what a fresh build at that width gives.
    struct Case {
        const char    *name;
        AttributedText text;
        LayoutOptions  opts;
    };
    std::vector<Case> cases;
    const auto        plain = [&](const char *name, std::string s, LayoutOptions o = {}) {
        AttributedText t;
        t.append(s, Style{});
        cases.push_back({name, std::move(t), o});
    };
    plain(
        "latin",
        "The quick brown fox jumps over the lazy dog and keeps running far away, "
        "past the river and the hills, until the evening comes."
    );
    plain(
        "newlines",
        "first line\nsecond line that is a good deal longer than the first\n\n"
        "after an empty one\r\nand a CRLF\n"
    );
    plain(
        "bidi",
        "English then \xD7\xA2\xD7\x91\xD7\xA8\xD7\x99\xD7\xAA \xD7\x9B\xD7\x90\xD7\x9F "
        "and \xD8\xB9\xD8\xB1\xD8\xA8\xD9\x8A then back to English words here"
    );
    plain(
        "emoji",
        "Party \xF0\x9F\x8E\x89 time \xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD with "
        "\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7 "
        "family and flags \xF0\x9F\x87\xB8\xF0\x9F\x87\xAA everywhere"
    );
    plain(
        "cjk",
        "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\xE3\x81\xAE\xE6\x96\x87\xE7\xAB\xA0"
        "\xE3\x81\xAF\xE5\x8D\x98\xE8\xAA\x9E\xE3\x81\xAE\xE9\x96\x93\xE3\x81\xA7"
        "\xE6\x8A\x98\xE3\x82\x8A\xE8\xBF\x94\xE3\x81\x99 mixed with English"
    );
    plain("long word", "a supercalifragilisticexpialidocious-and-then-some-more word breaks");
    {
        LayoutOptions o;
        o.align = LayoutOptions::Align::Center;
        plain("centred", "Centred text that wraps over a few lines at narrow widths", o);
        o.align = LayoutOptions::Align::Right;
        plain("right", "Right-aligned text that wraps over a few lines at narrow widths", o);
        o          = {};
        o.maxLines = 2;
        o.ellipsis = true;
        plain("ellipsis", "Two lines at most, then an ellipsis cuts the rest of this long text", o);
        o.ellipsis = false;
        plain("max lines", "Two lines at most, then the rest of this long text is just cut off", o);
        o            = {};
        o.lineHeight = 1.8f;
        plain(
            "line height", "Taller lines with some words to wrap across them at narrow widths", o
        );
    }
    {
        AttributedText t;
        Style          bold, mono, link, box;
        bold.weight     = Weight::Bold;
        mono.mono       = true;
        mono.background = gfx::rgb(0xEEEEEE);
        link.linkId     = 3;
        link.underline  = true;
        box.inlineBoxId = 9;
        box.boxWidth    = 20;
        box.boxHeight   = 20;
        t.append("Some ", Style{});
        t.append("bold words", bold);
        t.append(" and ", Style{});
        t.append("inline code", mono);
        t.append(" with a ", Style{});
        t.append("link here", link);
        t.append(" and a box ", Style{});
        t.append(":e:", box);
        t.append(" at the end of the rich text", Style{});
        cases.push_back({"rich", std::move(t), LayoutOptions{}});
    }
    for (Case &c : cases)
        for (float scale : {1.0f, 1.5f}) {
            LayoutOptions o = c.opts;
            o.maxWidth      = 1e9f;
            auto l          = Layout::build(c.text, o, scale);
            for (float w : {400.f, 37.f, 90.f, 150.f, 1e9f, 61.f, 250.f, 12.f, 400.f}) {
                l->rewrap(w);
                o.maxWidth = w;
                auto fresh = Layout::build(c.text, o, scale);
                char what[96];
                std::snprintf(what, sizeof what, "%s at %.0f (scale %.1f)", c.name, w, scale);
                CHECK(sameLayout(*l, *fresh, c.text.text, what));
            }
        }
    // The comparison can tell: a rewrap to one width is not a build at another.
    {
        auto l = lay("The quick brown fox jumps over the lazy dog and keeps running", 1e9f);
        l->rewrap(90);
        auto other = lay("The quick brown fox jumps over the lazy dog and keeps running", 150);
        std::printf("  (the next line is the control, expected)\n");
        CHECK(!sameLayout(*l, *other, "The quick brown fox", "control"));
    }
    // Paint-time state stays: a recolour and an underlined link survive.
    {
        AttributedText t;
        Style          link;
        link.linkId = 4;
        t.append("a link that wraps over lines ", link);
        auto l = Layout::build(t, LayoutOptions{}, 1);
        l->setUnderlinedLink(4);
        l->rewrap(60);
        CHECK(l->lineCount() > 1);
    }
    // No reshaping: a rewrap is not a build.
    {
        auto         l      = lay("words to wrap at several widths, again and again", 1e9f);
        const size_t builds = layoutBuilds();
        for (float w : {50.f, 80.f, 120.f})
            l->rewrap(w);
        CHECK(layoutBuilds() == builds);
    }
}

void opticalSize() {
    auto key = [](float size) {
        Style st;
        st.size = size;
        return fonts::primary(st);
    };
    const FontKey k13 = key(13), k15 = key(15), k20 = key(20), k28 = key(28);
    const bool    sf = fonts::familyName(k13) == "system font";
    std::printf("  ui font: %s\n", fonts::familyName(k13).c_str());
    CHECK(fonts::faceOf(k13) == fonts::faceOf(k28));
    CHECK(k13 == k15); // both at or below the axis minimum, or not sized
#ifdef __APPLE__
    if (sf) {
        CHECK(fonts::opszOf(k13) != 0);
        CHECK(fonts::opszOf(k20) != 0 && k20 != k13);
        CHECK(fonts::opszOf(k28) == 0); // the axis default: no variation
    }
#else
    CHECK(fonts::opszOf(k13) == 0 && k13 == k20 && k13 == k28);
#endif
    hb_font_t *f13 = fonts::hbFont(k13, 13);
    CHECK(f13 && fonts::hbFont(k13, 13) == f13);
    hb_font_t *f15 = fonts::hbFont(k13, 15);
    auto       w   = [](float size) {
        Style st;
        st.size = size;
        return lay("Hamburgefonstiv 0123456789", 1e9f, 1, st)->width() / size;
    };
    const float em12 = w(12), em24 = w(24);
    std::printf("  width per em: 12 px %.4f, 24 px %.4f\n", em12, em24);
#ifdef __APPLE__
    if (sf) {
        CHECK(f15 != f13);
        CHECK(hb_font_get_ptem(f13) == 13 && hb_font_get_ptem(f15) == 15);
        CHECK(std::fabs(em12 - em24) > 0.01f); // trak and opsz depend on the size
    }
#else
    CHECK(f15 == f13);
    CHECK(std::fabs(em12 - em24) < 0.01f);
#endif
    (void)sf;
}

struct Case {
    const char *name;
    void (*fn)();
};
constexpr Case kCases[] = {
    {"wrap", wrap},
    {"ellipsis", ellipsis},
    {"emoji_caret", emojiCaret},
    {"emoji_color", emojiColor},
    {"emoji_paint", emojiPaint},
    {"emoji_vertical", emojiVertical},
    {"colrv1", colrV1},
    {"rtl", rtl},
    {"cjk_fallback", cjkFallback},
    {"ui_family", uiFamily},
    {"hit_roundtrip", hitRoundtrip},
    {"inline_box", inlineBox},
    {"style_boundary", styleBoundary},
    {"word_select", wordSelect},
    {"malformed_utf8", malformedUtf8},
    {"glyph_cache", glyphCache},
    {"glyph_cache_evict", glyphCacheEvict},
    {"ink_bounds", inkBounds},
    {"ink_lean", inkLean},
    {"perf", perf},
    {"recolor", recolor},
    {"build_move", buildMove},
    {"measure_cache", measureCache},
    {"caret_long_line", caretLongLine},
    {"underline_link", underlineLink},
    {"selection_order", selectionOrder},
    {"optical_size", opticalSize},
    {"rewrap", rewrap},
};

} // namespace

int main(int argc, char **argv) {
    std::string err;
    if (!text::init(&err)) {
        std::printf("text::init failed: %s\n", err.c_str());
        return 1;
    }
    int ran = 0;
    for (auto &c : kCases) {
        if (argc > 1 && std::strcmp(argv[1], c.name) != 0)
            continue;
        std::printf("%s\n", c.name);
        c.fn();
        ++ran;
    }
    if (!ran) {
        std::printf("unknown case\n");
        return 2;
    }
    std::printf(g_fail ? "%d failure(s)\n" : "ok\n", g_fail);
    return g_fail ? 1 : 0;
}
