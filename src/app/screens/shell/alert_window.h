// (Multi-window) the app-wide notice's window: an update ready or failed,
// in a small window of its own rather than in any one workspace's window.
#pragma once

#include "screens/shell/own_window.h"

#include <optional>
#include <string>
#include "prim/fn.h"

namespace shell {

class AlertWindow {
public:
    static constexpr plat::Size kSize{440, 150};

    explicit AlertWindow(ui::App &app) : _win(app) {}
    // `text`, then Later and `action` (which runs `act`), or just OK when
    // `act` is null. Replaces one showing. `at`: where (nullopt: the OS
    // places it).
    void show(
        const std::string         &text,
        const std::string         &action,
        prim::Fn<void()>           act,
        std::optional<plat::Point> at
    );
    ui::Window *window() const { return _win.get(); }

private:
    OwnWindow _win;
};

} // namespace shell
