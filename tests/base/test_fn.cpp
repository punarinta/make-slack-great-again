#include "support/test.h"
#include "prim/fn.h"

#include <memory>
#include <string>

namespace {
int  g_hits = 0;
void bump() {
    ++g_hits;
}
} // namespace

TEST("fn: empty, null and bool") {
    prim::Fn<void()> f;
    CHECK(!f);
    CHECK(f == nullptr);
    f = [] {};
    CHECK(bool(f));
    f = nullptr;
    CHECK(!f);
    void (*np)()       = nullptr;
    prim::Fn<void()> g = np; // a null function pointer stays empty, as before
    CHECK(!g);
    prim::Fn<void()> h = &bump;
    g_hits             = 0;
    h();
    CHECK((g_hits) == (1));
}

TEST("fn: inline and boxed captures call, move and destroy") {
    int                 x     = 0;
    prim::Fn<void(int)> small = [&x](int v) { x += v; }; // fits inline
    small(2);
    CHECK((x) == (2));

    auto alive = std::make_shared<int>(7);
    {
        std::string        s   = "a long string that does not fit in the small buffer";
        prim::Fn<size_t()> big = [alive, s] { return s.size() + size_t(*alive); };
        CHECK((alive.use_count()) == (2));
        prim::Fn<size_t()> moved = std::move(big);
        CHECK(!big);
        CHECK((moved()) == (s.size() + 7));
        CHECK((alive.use_count()) == (2));
        moved = nullptr; // destroys the box
        CHECK((alive.use_count()) == (1));
        moved = [alive] { return size_t(1); };
        CHECK((alive.use_count()) == (2));
    }
    CHECK((alive.use_count()) == (1));
}

TEST("fn: move-only captures and return values") {
    auto               p = std::make_unique<int>(41);
    prim::Fn<int(int)> f = [p = std::move(p)](int a) { return *p + a; };
    CHECK((f(1)) == (42));
    prim::Fn<void()> outer = [f = std::move(f)] { (void)f(0); };
    CHECK(!f);
    outer();
    // A mutable lambda keeps its state across calls through a const Fn.
    const prim::Fn<int()> counter = [n = 0]() mutable { return ++n; };
    counter();
    CHECK((counter()) == (2));
}

TEST("fn: FnRef calls the referenced callable") {
    int  total  = 0;
    auto add    = [&total](int v) { total += v; };
    auto forAll = [](prim::FnRef<void(int)> f) {
        for (int i = 1; i <= 3; ++i)
            f(i);
    };
    forAll(add);
    forAll([&total](int v) { total += 10 * v; });
    CHECK((total) == (66));
    prim::Fn<void(int)> owned = add;
    forAll(owned);
    CHECK((total) == (72));
}
