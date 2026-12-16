// Pure functions of model::Store, no ui:: dependency -- so Shell's context
// menu rules are testable without a live Shell widget.
#pragma once

#include "model/store.h"

namespace shell {

// Workspace admin menu item: shown when the current user is an admin or
// owner of this workspace, and there's a URL to send them to manage it.
bool canManageWorkspace(const model::Store &store);

} // namespace shell
