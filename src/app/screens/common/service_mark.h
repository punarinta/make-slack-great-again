// A service's mark (its logo), where the UI stands for the service a
// backend talks to (the emoji picker's custom emoji tab).
// Backend::service() says which service; a new one adds its logo
// (gfx/ui/<name>-mark.svg) and a case here.
#pragma once

#include "gfx/icons_generated.h"
#include "model/backend.h"

#include <optional>

namespace screens {

// None for a service without a mark of its own.
inline std::optional<gfx::Icon> serviceMark(model::Backend::Service s) {
    switch (s) {
    case model::Backend::Service::Slack:
        return gfx::Icon::SlackMark;
    case model::Backend::Service::Mattermost:
        return gfx::Icon::MattermostMark;
    case model::Backend::Service::Other:
        break;
    }
    return std::nullopt;
}

} // namespace screens
