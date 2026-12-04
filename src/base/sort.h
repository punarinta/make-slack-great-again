#pragma once
// One stable merge sort shared by every list the app orders stably: each
// std::stable_sort instantiation costs about 2 KB of code, this costs a call.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace base {

// The indices [0, count) in the order `less` gives; equal ones keep their order.
std::vector<uint32_t> stableOrder(
    size_t count, bool (*less)(const void *context, uint32_t a, uint32_t b), const void *context
);

// Same result as std::stable_sort(rows.begin(), rows.end(), less).
template <class T, class Less> void stableSort(std::vector<T> &rows, const Less &less) {
    if (rows.size() < 2)
        return;
    struct Context {
        const std::vector<T> &rows;
        const Less           &less;
    } context{rows, less};
    const auto order = stableOrder(
        rows.size(),
        [](const void *c, uint32_t a, uint32_t b) {
            const auto &x = *static_cast<const Context *>(c);
            return bool(x.less(x.rows[a], x.rows[b]));
        },
        &context
    );
    std::vector<T> sorted;
    sorted.reserve(rows.size());
    for (const uint32_t i : order)
        sorted.push_back(std::move(rows[i]));
    rows.swap(sorted);
}

} // namespace base
