// Fixed catalog commands available to an authorized workspace CLI request.
#pragma once

#include "app/agent_cli/commands.h"
#include "prim/fn.h"

#include <memory>

namespace model {
class Store;
}
namespace agent_cli {

struct CatalogDirectory;
struct CatalogAccess {
    std::shared_ptr<const CatalogDirectory> directory;

    // Capture on the UI loop so the background request never touches Store.
    std::string unreads;
};

// Safe Slack attachment handles shared by history, permalink, and catalog readers.
void writeMessageDetails(
    json::Writer &out, json::Value message, std::string_view channel, std::string_view workspaceHost
);

// Called on the app loop after a read. Resolve only the authors present in
// the response, using the existing roster without an extra Slack request.
void resolveMessageAuthors(Result &result, const model::Store &store);

bool                                    needsCatalogDirectory(json::Value request);
std::shared_ptr<const CatalogDirectory> snapshotCatalogDirectory(const model::Store &store);
bool                                    isCatalogAction(std::string_view action);
std::string snapshotUnreads(const model::Store &store, bool includeMessages = false);
Result      executeCatalog(
    json::Value          request,
    const Call          &call,
    std::string_view     authenticatedUser,
    const CatalogAccess &access,
    std::string_view     workspaceHost = {},
    bool                 enterprise    = false
);

} // namespace agent_cli
