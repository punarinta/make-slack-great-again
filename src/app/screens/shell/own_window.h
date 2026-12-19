// A window of the app's own beside the main one (Settings, the alert):
// opened on demand, and freed once the event that closed it is through —
// never from inside it (its own button's click, its close request).
#pragma once

#include "ui/ui.h"

#include <memory>
#include <vector>

namespace shell {

class OwnWindow {
public:
    explicit OwnWindow(ui::App &app) : _app(app) {}
    ~OwnWindow() { _app.cancelTimer(_timer); }
    OwnWindow(const OwnWindow &)            = delete;
    OwnWindow &operator=(const OwnWindow &) = delete;

    // A new window; one already there is retired (see closeSoon).
    ui::Window &open(const plat::WindowDesc &d) {
        closeSoon();
        _win = std::make_unique<ui::Window>(d);
        return *_win;
    }
    // Gone at once from get(), freed on the next loop turn.
    void closeSoon() {
        if (!_win)
            return;
        _retired.push_back(std::move(_win));
        if (!_timer)
            _timer = _app.addTimer(0, false, [this] {
                _timer = 0;
                _retired.clear();
            });
    }
    // Freed now (its owner is going).
    void reset() {
        _app.cancelTimer(_timer);
        _timer = 0;
        _retired.clear();
        _win.reset();
    }

    ui::Window *get() const { return _win.get(); }
    ui::Window &operator*() const { return *_win; }
    ui::Window *operator->() const { return _win.get(); }
    explicit    operator bool() const { return bool(_win); }

private:
    ui::App                                 &_app;
    std::unique_ptr<ui::Window>              _win;
    std::vector<std::unique_ptr<ui::Window>> _retired; // closed, freed next turn
    plat::TimerId                            _timer = 0;
};

} // namespace shell
