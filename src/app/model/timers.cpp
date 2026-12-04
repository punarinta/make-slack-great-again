#include "app/model/timers.h"

#include <algorithm>
#include <utility>
#include "prim/fn.h"

namespace model {

void OneShotTimers::after(int ms, prim::Fn<void()> fn) {
    auto id = std::make_shared<plat::TimerId>(0);
    *id     = _app.addTimer(std::max(ms, 0), false, [this, id, fn = std::move(fn)] {
        std::erase(_ids, *id);
        fn();
    });
    _ids.push_back(*id);
}

void OneShotTimers::cancelAll() {
    for (plat::TimerId id : std::exchange(_ids, {}))
        _app.cancelTimer(id);
}

void postWhileAlive(plat::App &app, std::shared_ptr<bool> alive, prim::Fn<void()> fn) {
    app.post([alive = std::move(alive), fn = std::move(fn)] {
        if (alive && *alive)
            fn();
    });
}

void postWhileAlive(plat::App &app, std::weak_ptr<void> alive, prim::Fn<void()> fn) {
    app.post([alive = std::move(alive), fn = std::move(fn)] {
        if (!alive.expired())
            fn();
    });
}

} // namespace model
