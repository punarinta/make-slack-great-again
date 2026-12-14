// Fixed catalog commands available to an authorized workspace CLI request.
#pragma once

#include "app/agent_cli/commands.h"
#include "prim/fn.h"

#include <memory>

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

// Receives the transport's chunks without accumulating them in memory. Only
// commit() publishes the verified file; destruction abandons the partial.
class AttachmentSpool {
public:
    virtual ~AttachmentSpool()                          = default;
    virtual bool write(const char *bytes, size_t count) = 0;
    virtual bool commit()                               = 0;
};
using OpenAttachment = prim::Fn<std::shared_ptr<AttachmentSpool>()>;

// Attachment size bounds. A base64 answer is held in memory and travels in the
// JSON reply, so it never exceeds the inline limit. A spooled download streams
// to a private file; the user's grants file may raise its limit (default 5 MiB)
// up to Slack's own 1 GiB per-file limit.
constexpr size_t inlineDownloadLimit  = 5u * 1024 * 1024;
constexpr size_t defaultDownloadLimit = 5u * 1024 * 1024;
constexpr size_t maxDownloadLimit     = size_t(1) << 30;
constexpr int    inlineDownloadMs     = 15000;
// A spooled GET may take 30 s plus 1 s per MiB (at least 1 MiB/s): ~18 min for 1 GiB.
constexpr int    spoolDeadlineMs(size_t bytes) {
    return 30000 + int(bytes / 1024);
}
constexpr int spoolDownloadMs = spoolDeadlineMs(maxDownloadLimit) + inlineDownloadMs;

struct CatalogDirectory;
struct CatalogAccess {
    std::shared_ptr<const CatalogDirectory> directory;

    // Capture on the UI loop so the background request never touches Store.
    std::string                                                     unreads;
    prim::Fn<Result(const std::string &fileId, int timeoutMs, bool binary)> downloadFile;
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

// The metadata is the result of files.info for the exact requested ID. Tests
// inject a byte transport to exercise real request construction and limits.
using CatalogFetch = prim::Fn<void(net::Request, prim::Fn<void(net::Response)>)>;
void fetchCatalogFile(
    json::Value            file,
    std::string_view       id,
    int                    timeoutMs,
    const CatalogFetch    &fetch,
    prim::Fn<bool()>       fileAllowed,
    prim::Fn<void(Result)> done,
    OpenAttachment         openAttachment = {},
    size_t                 limit          = defaultDownloadLimit
);

// The app resolves the ID and performs the bounded download on its own UI loop.
void startCatalogDownload(
    slack::SlackBackend        &backend,
    std::string                 fileId,
    int                         timeoutMs,
    prim::Fn<bool()>            requestActive,
    prim::Fn<bool(json::Value)> fileAllowed,
    prim::Fn<void(Result)>      done,
    OpenAttachment              openAttachment = {},
    size_t                      limit          = defaultDownloadLimit
);

} // namespace agent_cli
