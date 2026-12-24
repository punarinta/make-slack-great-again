// Sorting without a copy of std::sort or std::stable_sort per element type and
// comparator (0.6 to 3 KB each): one sort of indices for the whole binary, and
// per type only the moves into place. Stable. For a list of small keys sorted
// many times a second, std::sort's inlined comparisons are faster.
#pragma once

#include "prim/fn.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

namespace prim {

namespace detail {
// The indices 0..n-1 in sorted order; less(a, b) compares the elements at a and
// b. The array has room for more than n: only the first n count.
std::unique_ptr<uint32_t[]> sortOrder(size_t n, FnRef<bool(uint32_t, uint32_t)> less);
} // namespace detail

template <class It, class Less = std::less<>>
void sort(It first, It last, Less less = {}) {
    const size_t n = size_t(last - first);
    if (n < 2)
        return;
    const auto order = detail::sortOrder(n, [&](uint32_t a, uint32_t b) {
        return bool(less(first[a], first[b]));
    });
    // Each cycle of the permutation in turn, one element held aside.
    for (uint32_t i = 0; i < n; ++i) {
        if (order[i] == i)
            continue;
        auto     held = std::move(first[i]);
        uint32_t to   = i;
        while (order[to] != i) {
            const uint32_t from = order[to];
            first[to]           = std::move(first[from]);
            order[to]           = to;
            to                  = from;
        }
        first[to] = std::move(held);
        order[to] = to;
    }
}

} // namespace prim
