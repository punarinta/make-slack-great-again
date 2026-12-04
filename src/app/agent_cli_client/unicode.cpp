#include "app/agent_cli_client/unicode.h"

#include "base/utf8.h"

#include <algorithm>
#include <iterator>
#include <charconv>

namespace cli {
namespace {

struct WordRange {
    uint32_t first, last;
};

struct FoldRange {
    uint32_t first, last;
    int32_t  delta;
    uint8_t  stride;
};

struct Expansion {
    uint32_t codePoint, units[3];
};

struct NamedNumeric {
    uint32_t codePoint, replacement;
};

struct NamedEntity {
    uint16_t offset;
    uint8_t  length;
    uint32_t units[2];
};

#include "cli_unicode.inc"

bool inRanges(uint32_t cp, const auto &ranges) {
    const auto range = std::ranges::lower_bound(ranges, cp, {}, &WordRange::last);
    return range != std::end(ranges) && cp >= range->first;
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
    else if (!inRanges(cp, badNumericEntity))
        utf8::append(out, cp);
}

} // namespace

bool wordCodePoint(uint32_t cp) {
    if (cp < 128)
        return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || (cp >= '0' && cp <= '9') ||
               cp == '_';
    return inRanges(cp, wordRanges);
}

bool ignoredForConfirmationCodePoint(uint32_t cp) {
    return inRanges(cp, ignoredForConfirmation);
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
            if (end > start && end < text.size() && text[end] == ';')
                ++end;
            for (size_t n = end - start; n >= 2; --n) {
                const auto name       = text.substr(start, n);
                const auto entityName = [](const NamedEntity &entry) {
                    return std::string_view(entityNames + entry.offset, entry.length);
                };
                const auto match = std::ranges::lower_bound(namedEntities, name, {}, entityName);
                if (match != std::end(namedEntities) && entityName(*match) == name) {
                    for (const auto cp : match->units)
                        if (cp)
                            utf8::append(out, cp);
                    i   = start + n;
                    end = 0;
                    break;
                }
            }
            if (end == 0)
                continue;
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
        const auto range = std::ranges::lower_bound(foldRanges, cp, {}, &FoldRange::last);
        if (range != std::end(foldRanges) && cp >= range->first &&
            (cp - range->first) % range->stride == 0)
            cp = uint32_t(int32_t(cp) + range->delta);
        utf8::append(out, cp);
    }
    return out;
}

} // namespace cli
