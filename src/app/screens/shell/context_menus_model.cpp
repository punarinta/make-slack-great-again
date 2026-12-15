#include "screens/shell/context_menus_model.h"

namespace shell {

bool canManageWorkspace(const model::Store &store) {
    return store.me != model::kNoUser &&
           (store.user(store.me).admin || store.user(store.me).owner) &&
           !store.workspaceUrl.empty();
}

} // namespace shell
