// Fixed catalog commands available to an authorized workspace CLI request.
#pragma once

#include "app/agent_cli/commands.h"
#include "prim/fn.h"

namespace net {
struct Request;
struct Response;
} // namespace net
namespace model {
class Store;
}
namespace slack {
class SlackBackend;
}

namespace agent_cli {

struct CatalogAccess {
    // Capture on the UI loop so the background request never touches Store.
    std::string                                                     unreads;
    prim::Fn<Result(const std::string &fileId, int timeoutMs)>      downloadFile;
};

bool        isCatalogAction(std::string_view action);
bool        isCatalogMutation(std::string_view action);
bool        isCatalogWriteMethod(std::string_view method);
std::string snapshotUnreads(const model::Store &store, bool includeMessages = false);
Result      executeCatalog(
    json::Value          request,
    const Call          &call,
    std::string_view     authenticatedUser,
    const CatalogAccess &access
);

// The metadata is the result of files.info for the exact requested ID. Tests
// inject a byte transport to exercise real request construction and limits.
using CatalogFetch = prim::Fn<void(net::Request, prim::Fn<void(net::Response)>)>;
void fetchCatalogFile(
    json::Value            file,
    std::string_view       id,
    int                    timeoutMs,
    const CatalogFetch    &fetch,
    prim::Fn<void(Result)> done
);

// The app resolves the ID and performs the bounded download on its own UI loop.
void startCatalogDownload(
    slack::SlackBackend   &backend,
    std::string            fileId,
    int                    timeoutMs,
    prim::Fn<bool()>       requestActive,
    prim::Fn<void(Result)> done
);

} // namespace agent_cli
