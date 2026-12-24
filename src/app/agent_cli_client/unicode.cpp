#include "app/agent_cli_client/unicode.h"

#include "base/utf8.h"

#include <algorithm>
#include <iterator>

namespace cli {
namespace {

struct Expansion {
    uint32_t codePoint, units[3];
};

#include "cli_unicode.inc"

} // namespace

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
        const auto next = std::upper_bound(
            std::begin(foldRanges), std::end(foldRanges), std::min(cp, 0x10FFFFu) << 11 | 0x7FF
        );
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
