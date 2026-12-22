#include "base/sort.h"
#include "support/test.h"

#include <algorithm>
#include <memory>
#include <string>

TEST("sort: the shared stable sort gives std::stable_sort's order for every size and tie pattern") {
    struct Row {
        int key, serial;
    };
    uint32_t   seed = 12345;
    const auto next = [&] { return seed = seed * 1664525u + 1013904223u; };
    for (int size = 0; size < 200; ++size)
        for (const int keys : {1, 2, 3, 7, 1000}) {
            std::vector<Row> rows;
            for (int i = 0; i < size; ++i)
                rows.push_back({int((next() >> 8) % uint32_t(keys)), i});
            auto       expected = rows;
            const auto less     = [](const Row &a, const Row &b) { return a.key < b.key; };
            std::stable_sort(expected.begin(), expected.end(), less);
            base::stableSort(rows, less);
            REQUIRE(rows.size() == expected.size());
            for (size_t i = 0; i < rows.size(); ++i) {
                CHECK(rows[i].key == expected[i].key);
                CHECK(rows[i].serial == expected[i].serial);
            }
        }
}

TEST("sort: the shared stable sort moves move-only rows and takes descending comparators") {
    std::vector<std::unique_ptr<std::string>> rows;
    for (const char *text : {"b", "a", "c", "a2", "b2"})
        rows.push_back(std::make_unique<std::string>(text));
    base::stableSort(rows, [](const auto &a, const auto &b) { return a->front() > b->front(); });
    std::string joined;
    for (const auto &row : rows)
        joined += *row + " ";
    CHECK(joined == "c b b2 a a2 ");
}
