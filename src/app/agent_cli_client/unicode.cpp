#include "app/agent_cli_client/unicode.h"

#include "base/utf8.h"

#include <algorithm>
#include <iterator>
#include <charconv>

namespace cli {
namespace {

// The low 16 bits of an inclusive range inside one Unicode plane.
struct Range16 {
    uint16_t first, last;
};

struct Expansion {
    uint32_t codePoint, units[3];
};

struct NamedNumeric {
    uint32_t codePoint, replacement;
};

#include "cli_unicode.inc"

// planes[p] .. planes[p + 1] are the rows of plane p.
bool inRanges(uint32_t cp, const Range16 *ranges, const uint16_t *planes) {
    const uint32_t plane = cp >> 16;
    if (plane > 16)
        return false;
    const auto *end   = ranges + planes[plane + 1];
    const auto *range = std::lower_bound(ranges + planes[plane], end, uint16_t(cp),
                                         [](const Range16 &row, uint16_t low) { return row.last < low; });
    return range != end && uint16_t(cp) >= range->first;
}

// Named entities are sorted and stored in blocks of entityBlock names; the
// layout is described in src/tools/cli_unicode.py. Returns the row of `name`
// (given without a semicolon), or entityCount if it is not an entity. `bare`
// tells whether HTML also defines the name without a semicolon.
unsigned entityRow(std::string_view name, bool &bare) {
    const auto byte = [](size_t at) { return uint8_t(entityNames[at]); };
    // The last block whose first name is not after `name`.
    const auto block = std::upper_bound(std::begin(entityBlocks), std::end(entityBlocks), name,
                                        [&](std::string_view wanted, uint16_t at) {
                                            for (const auto c : wanted) {
                                                const uint8_t have = byte(++at);
                                                if ((have & 0x7F) != uint8_t(c))
                                                    return uint8_t(c) < (have & 0x7F);
                                                if (have & 0x80)
                                                    return false;
                                            }
                                            return true;
                                        });
    if (block == std::begin(entityBlocks))
        return entityCount;
    unsigned row     = unsigned(block - 1 - entityBlocks) * entityBlock;
    size_t   at      = block[-1];
    size_t   matched = 0; // leading bytes of the current table name equal to `name`
    for (const unsigned end = std::min(row + entityBlock, entityCount); row < end; ++row) {
        const uint8_t head   = byte(at++);
        const size_t  shared = head & 0x1F;
        bool          last   = false;
        if (shared <= matched) {
            matched = shared;
            while (!last) {
                const uint8_t c = byte(at++);
                last            = c & 0x80;
                if (matched == name.size() || (c & 0x7F) > uint8_t(name[matched]))
                    return entityCount; // this and every later table name sort after `name`
                if ((c & 0x7F) != uint8_t(name[matched]))
                    break;
                ++matched;
                if (last && matched == name.size()) {
                    bare = head & 0x80;
                    return row;
                }
            }
        } // else it differs from `name` where the previous table name did
        while (!last)
            last = byte(at++) & 0x80;
    }
    return entityCount;
}

// Appends the value of the longest named entity that starts `name` and returns
// its length in bytes, 0 if there is none. `name` is the text after '&' up to a
// delimiter; `semicolon` tells whether a ';' follows it. A name that ends
// before the semicolon counts only if HTML defines it without one.
size_t namedEntity(std::string &out, std::string_view name, bool semicolon) {
    for (size_t n = semicolon ? name.size() : std::min<size_t>(name.size(), entityBareMax); n >= 2;
         n        = std::min<size_t>(n - 1, entityBareMax)) {
        bool           bare  = false;
        const unsigned row   = entityRow(name.substr(0, n), bare);
        const bool     whole = semicolon && n == name.size();
        if (row == entityCount || !(whole || bare))
            continue;
        const uint32_t value = entityValues[row];
        if (value - 0xD800 >= 0x800) {
            utf8::append(out, value);
        } else {
            for (const auto cp : entityPairs[value - 0xD800])
                if (cp)
                    utf8::append(out, cp);
        }
        return n + whole;
    }
    return 0;
}

void numericEntity(std::string &out, uint32_t cp) {
    const auto replacement =
        std::ranges::lower_bound(numericReplacements, cp, {}, &NamedNumeric::codePoint);
    if (replacement != std::end(numericReplacements) && replacement->codePoint == cp) {
        if (replacement->replacement)
            utf8::append(out, replacement->replacement);
        return;
    }
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        utf8::append(out, utf8::kReplacement);
    else if (!inRanges(cp, badNumericEntity, badNumericEntityPlanes))
        utf8::append(out, cp);
}

} // namespace

bool wordCodePoint(uint32_t cp) {
    if (cp < 128)
        return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || (cp >= '0' && cp <= '9') ||
               cp == '_';
    return inRanges(cp, wordRanges, wordRangesPlanes);
}

bool ignoredForConfirmationCodePoint(uint32_t cp) {
    return inRanges(cp, ignoredForConfirmation, ignoredForConfirmationPlanes);
}

std::string unescapeHtml(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        if (text[i] != '&' || i + 1 == text.size()) {
            out += text[i++];
            continue;
        }
        const size_t start = i + 1;
        size_t       end   = start;
        if (text[start] == '#') {
            size_t digit = start + 1;
            int    base  = 10;
            if (digit < text.size() && (text[digit] == 'x' || text[digit] == 'X')) {
                ++digit;
                base = 16;
            }
            uint32_t   cp = 0;
            const auto value =
                std::from_chars(text.data() + digit, text.data() + text.size(), cp, base);
            if (value.ptr != text.data() + digit) {
                if (value.ec == std::errc::result_out_of_range)
                    cp = 0x110000;
                numericEntity(out, cp);
                i = size_t(value.ptr - text.data());
                if (i < text.size() && text[i] == ';')
                    ++i;
                continue;
            }
        } else {
            while (end < text.size() && end - start < 32 &&
                   std::string_view("\t\n\f <&#;").find(text[end]) == std::string_view::npos)
                ++end;
            const bool semicolon = end > start && end < text.size() && text[end] == ';';
            if (const size_t length = namedEntity(out, text.substr(start, end - start), semicolon)) {
                i = start + length;
                continue;
            }
        }
        out += text[i++];
    }
    return out;
}

std::string casefold(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        auto cp = utf8::decode(text, i);
        if (cp < 128) {
            out += cp >= 'A' && cp <= 'Z' ? char(cp + ('a' - 'A')) : char(cp);
            continue;
        }
        const auto expansion = std::ranges::lower_bound(expansions, cp, {}, &Expansion::codePoint);
        if (expansion != std::end(expansions) && expansion->codePoint == cp) {
            for (const auto unit : expansion->units)
                if (unit)
                    utf8::append(out, unit);
            continue;
        }
        // A row is first << 11 | (stride - 1) << 10 | strides to the last code point.
        const auto next = std::upper_bound(std::begin(foldRanges), std::end(foldRanges),
                                           std::min(cp, 0x10FFFFu) << 11 | 0x7FF);
        if (next != std::begin(foldRanges)) {
            const uint32_t row = next[-1], offset = cp - (row >> 11), odd = row >> 10 & 1;
            if (offset <= (row & 0x3FF) << odd && !(offset & odd))
                cp = uint32_t(int32_t(cp) + foldDeltas[foldDeltaIndex[next - 1 - foldRanges]]);
        }
        utf8::append(out, cp);
    }
    return out;
}

} // namespace cli
