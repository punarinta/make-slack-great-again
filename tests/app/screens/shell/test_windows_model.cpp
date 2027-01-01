#include "screens/shell/windows_model.h"
#include "support/test.h"

using namespace shell;

namespace {

auth::WorkspaceRecord rec(const char *service, const char *id, const char *name) {
    auth::WorkspaceRecord r;
    r.service     = service;
    r.id          = id;
    r.displayName = name;
    return r;
}

} // namespace

TEST("windows model: the window→workspace setting reads back what it wrote") {
    WindowHomes                    h{{"slack:T1", 2}, {"slack:T2", 1}, {"mattermost:x", 2}};
    const std::vector<std::string> saved = formatWindowHomes(h);
    CHECK(saved == (std::vector<std::string>{"1 slack:T2", "2 mattermost:x", "2 slack:T1"}));
    CHECK(parseWindowHomes(saved, [](const std::string &) { return true; }) == h);
    // Signed out meanwhile, malformed, window 0 or no key: left out.
    const WindowHomes back = parseWindowHomes(
        {"1 slack:T2", "2 gone:1", "nonsense", " slack:T9", "0 slack:T3", "3 "},
        [](const std::string &k) { return k != "gone:1"; }
    );
    CHECK(back == (WindowHomes{{"slack:T2", 1}}));
}

TEST("windows model: which window, the windows in use, the next free one") {
    const WindowHomes h{{"a", 3}, {"b", 1}, {"c", 3}};
    CHECK(windowOf(h, "a") == 3);
    CHECK(windowOf(h, "z") == 0); // not listed: the main window
    CHECK(windowsInUse(h) == (std::vector<uint32_t>{1, 3}));
    CHECK(windowsInUse({}).empty());
    CHECK(lowestFreeWindow({0}) == 1);
    CHECK(lowestFreeWindow({0, 1, 3}) == 2);
    CHECK(lowestFreeWindow({0, 1, 2}) == 3);
}

TEST("windows model: a window's first workspace and its names") {
    const std::vector<auth::WorkspaceRecord> rs{
        rec("slack", "T1", "Acme"),
        rec("other", "X", "Unknown"),
        rec("slack", "T2", ""),
        rec("slack", "T3", "Beta")
    };
    const WindowHomes h{{"other:X", 1}, {"slack:T2", 1}, {"slack:T3", 2}};
    const auto        usable = [](const auth::WorkspaceRecord &r) { return r.service == "slack"; };
    CHECK_STR(firstInWindow(rs, h, 0, usable), "slack:T1");
    CHECK_STR(firstInWindow(rs, h, 1, usable), "slack:T2"); // other:X's service isn't in this build
    CHECK_STR(firstInWindow(rs, h, 1, usable, "slack:T2"), "");
    CHECK_STR(firstInWindow(rs, h, 4, usable), "");
    // In the rail's order; a nameless one by its key.
    CHECK_STR(namesInWindow(rs, h, 1), "Unknown, slack:T2");
    CHECK_STR(namesInWindow(rs, h, 2), "Beta");
    CHECK_STR(namesInWindow(rs, h, 0), "Acme");
}

TEST("windows model: titles and menu labels") {
    CHECK_STR(windowTitle("Acme", 1), "MSGA"); // one window: as ever
    CHECK_STR(windowTitle("", 3), "MSGA");
    CHECK_STR(windowTitle("Acme, Beta", 2), "MSGA \xE2\x80\x94 Acme, Beta");
    CHECK_STR(windowMenuLabel(2, "Acme"), "Window 2: Acme");
}

TEST("windows model: one window's rail reordered keeps the others in place") {
    // Window 1 holds b and d; dragging d above b swaps only those two.
    CHECK(
        mergeWindowOrder({"a", "b", "c", "d", "e"}, {"d", "b"}) ==
        (std::vector<std::string>{"a", "d", "c", "b", "e"})
    );
    CHECK(mergeWindowOrder({"a", "b"}, {}) == (std::vector<std::string>{"a", "b"}));
}

TEST("windows model: the app menu's window") {
    // Another window focused wins.
    CHECK(menuTargetWindow({{true, 5}, {false, 9}, {true, 1}}) == 2);
    // Else the main one when focused.
    CHECK(menuTargetWindow({{true, 1}, {false, 9}}) == 0);
    // Else the one focused last; the main one on a tie.
    CHECK(menuTargetWindow({{false, 1}, {false, 9}, {false, 4}}) == 1);
    CHECK(menuTargetWindow({{false, 9}, {false, 9}}) == 0);
    CHECK(menuTargetWindow({{false, 0}}) == 0);
}

TEST("windows model: where the app's own windows open") {
    const std::vector<plat::Monitor> ms{
        {1, "A", {0, 0, 1920, 1080}, {0, 0, 1920, 1040}, 1.0, 0, false},
        {2, "B", {1920, 0, 1280, 720}, {1920, 0, 1280, 700}, 1.0, 0, true},
    };
    // Over the window in use.
    auto p = ownWindowPosition(plat::Rect{300, 200, 1000, 700}, ms, {440, 150});
    REQUIRE(p.has_value());
    CHECK((p->x == 300 + 280 && p->y == 200 + 183));
    // No window on screen: the primary monitor's work area.
    p = ownWindowPosition(std::nullopt, ms, {440, 150});
    REQUIRE(p.has_value());
    CHECK((p->x == 1920 + 420 && p->y == (700 - 150) / 3));
    // A window smaller than the alert: its corner, not off to the left.
    p = ownWindowPosition(plat::Rect{50, 60, 300, 100}, ms, {440, 150});
    CHECK((p->x == 50 && p->y == 60));
    // Settings: centred both ways.
    p = ownWindowPosition(plat::Rect{0, 0, 1000, 700}, ms, {400, 300}, 2);
    CHECK((p->x == 300 && p->y == 200));
    // Nothing known: the OS places it.
    CHECK_FALSE(ownWindowPosition(std::nullopt, {}, {440, 150}).has_value());
}

TEST("windows model: a window's saved place") {
    const std::string s = formatWindowPlace(2, {-40, 30, 900, 600, true});
    CHECK_STR(s, "2 -40 30 900 600 1");
    const auto p = findWindowPlace({"1 0 0 800 500 0", s}, 2);
    REQUIRE(p.has_value());
    CHECK((p->x == -40 && p->y == 30 && p->w == 900 && p->h == 600 && p->maximized));
    CHECK_FALSE(findWindowPlace({s}, 3).has_value());
    CHECK_FALSE(findWindowPlace({"2 0 0 0 600 0", "2 x"}, 2).has_value()); // no size, garbage
}
