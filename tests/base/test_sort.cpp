// prim::sort (prim/sort.h): the same order as std::stable_sort, for every size
// around its runs and merges, with movable-only and string elements.
#include "prim/sort.h"
#include "support/test.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace {

struct Item {
    uint32_t    key = 0;
    uint32_t    seq = 0;
    std::string name; // long enough to own memory
};

// A small fixed generator: the same lists on every platform.
uint32_t next(uint32_t &state) {
    state = state * 1664525u + 1013904223u;
    return state >> 16;
}

std::vector<Item> list(size_t n, uint32_t keys, uint32_t &state) {
    std::vector<Item> v(n);
    for (size_t i = 0; i < n; ++i) {
        v[i].key  = next(state) % keys;
        v[i].seq  = uint32_t(i);
        v[i].name = "a name that is not stored inline " + std::to_string(i);
    }
    return v;
}

} // namespace

TEST("sort: as std::stable_sort, whatever the size and the ties") {
    const auto byKey = [](const Item &a, const Item &b) { return a.key < b.key; };
    uint32_t   state = 7;
    int        wrong = 0;
    for (size_t n = 0; n < 140; ++n)
        for (const uint32_t keys : {1u, 3u, 1000u}) {
            std::vector<Item> got = list(n, keys, state), want = got;
            prim::sort(got.begin(), got.end(), byKey);
            std::stable_sort(want.begin(), want.end(), byKey);
            for (size_t i = 0; i < n; ++i)
                wrong += got[i].seq != want[i].seq || got[i].name != want[i].name;
        }
    CHECK(wrong == 0);
}

TEST("sort: ordered, reversed and large lists") {
    std::vector<int> up(5000), down(5000);
    for (int i = 0; i < 5000; ++i) {
        up[size_t(i)]   = i;
        down[size_t(i)] = 5000 - i;
    }
    prim::sort(up.begin(), up.end());
    prim::sort(down.begin(), down.end());
    CHECK(std::is_sorted(up.begin(), up.end()));
    CHECK(std::is_sorted(down.begin(), down.end()));
    prim::sort(up.begin(), up.end(), std::greater<>());
    CHECK((up.front() == 4999 && up.back() == 0));
}

TEST("sort: elements that only move") {
    std::vector<std::unique_ptr<int>> v;
    uint32_t                          state = 3;
    for (int i = 0; i < 100; ++i)
        v.push_back(std::make_unique<int>(int(next(state) % 50)));
    prim::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return *a < *b; });
    CHECK(std::all_of(v.begin(), v.end(), [](const auto &p) { return p != nullptr; }));
    CHECK(std::is_sorted(v.begin(), v.end(), [](const auto &a, const auto &b) { return *a < *b; }));
}
