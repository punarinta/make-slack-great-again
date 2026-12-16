// Pure functions of model::Store, no ui:: dependency -- so TeammatePage's
// session-filtering rule is testable without a live TeammatePage widget.
#pragma once

#include "model/store.h"

#include <string>

namespace shell {

// agentSessionRole is passed in rather than read from Store, since it's a
// Backend call, not model state.
bool isTeammateConversation(
    const model::Store &store,
    model::ConvRef      conv,
    const std::string  &mateId,
    const std::string  &agentSessionRole
);

} // namespace shell
