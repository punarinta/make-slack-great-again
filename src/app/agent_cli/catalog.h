// Fixed catalog commands available to an authorized workspace CLI request.
#pragma once

#include "app/agent_cli/commands.h"
#include "prim/fn.h"

#include <memory>

namespace model {
class Store;
}
namespace net {
struct Request;
struct Response;
} // namespace net
namespace agent_cli {

struct CatalogDirectory;
struct CatalogAccess {
    std::shared_ptr<const CatalogDirectory> directory;
    prim::Fn<Result(json::Value file)>      downloadFile;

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
bool                                    isCatalogMutation(std::string_view action);
bool                                    isCatalogWriteMethod(std::string_view method);
std::string snapshotUnreads(const model::Store &store, bool includeMessages = false);
Result      executeCatalog(
    json::Value          request,
    const Call          &call,
    std::string_view     authenticatedUser,
    const CatalogAccess &access,
    std::string_view     workspaceHost = {},
    bool                 enterprise    = false
);

// Where the bytes of a download go and what the user's grants say about it.
struct DownloadAccess {
    std::string                 path;
    int64_t                     limit = 0;
    prim::Fn<bool(json::Value)> allowed; // asked about Slack's own description of the file
};
// A file may take 30 s plus 1 s per MiB: about 18 minutes for 1 GiB.
constexpr int downloadMs(int64_t bytes) {
    return 30000 + int(bytes / 1024);
}

// Fetches the file that files.info described; `fetch` adds the credentials and sends.
using CatalogFetch = prim::Fn<void(net::Request, prim::Fn<void(net::Response)>)>;
void fetchCatalogFile(
    json::Value                           file,
    const CatalogFetch                   &fetch,
    std::shared_ptr<const DownloadAccess> access,
    prim::Fn<void(Result)>                done
);

} // namespace agent_cli
