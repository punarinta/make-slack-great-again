#include "prim/sort.h"

#include <algorithm>

namespace prim::detail {

std::unique_ptr<uint32_t[]> sortOrder(size_t n, FnRef<bool(uint32_t, uint32_t)> less) {
    std::unique_ptr<uint32_t[]> all(new uint32_t[2 * n]); // the order, then room for the merges
    uint32_t *const             v    = all.get();
    uint32_t *const             tmp  = v + n;
    // Runs of 8 by insertion, then merged pairwise.
    constexpr size_t            kRun = 8;
    for (size_t i = 0; i < n; ++i) {
        size_t j = i;
        for (; j % kRun && less(uint32_t(i), v[j - 1]); --j)
            v[j] = v[j - 1];
        v[j] = uint32_t(i);
    }
    for (size_t w = kRun; w < n; w *= 2) {
        for (size_t lo = 0; lo + w < n; lo += 2 * w) {
            const size_t mid = lo + w, hi = std::min(mid + w, n);
            if (!less(v[mid], v[mid - 1]))
                continue; // in order already
            std::copy(v + lo, v + mid, tmp);
            size_t a = 0, b = mid, out = lo;
            while (a < w && b < hi)
                v[out++] = less(v[b], tmp[a]) ? v[b++] : tmp[a++];
            std::copy(tmp + a, tmp + w, v + out);
        }
    }
    return all;
}

} // namespace prim::detail
