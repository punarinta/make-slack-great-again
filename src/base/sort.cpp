#include "base/sort.h"

#include <algorithm>

namespace base {

std::vector<uint32_t> stableOrder(
    size_t count, bool (*less)(const void *, uint32_t, uint32_t), const void *context
) {
    std::vector<uint32_t> order(count), other(count);
    for (size_t i = 0; i < count; ++i)
        order[i] = uint32_t(i);
    // Bottom-up merge: the left run wins ties, so equal rows keep their order.
    for (size_t width = 1; width < count; width *= 2) {
        for (size_t from = 0; from < count; from += 2 * width) {
            const size_t middle = std::min(from + width, count), end = std::min(middle + width, count);
            size_t       a = from, b = middle, to = from;
            while (a < middle || b < end)
                other[to++] = b < end && (a == middle || less(context, order[b], order[a])) ? order[b++]
                                                                                           : order[a++];
        }
        order.swap(other);
    }
    return order;
}

} // namespace base
