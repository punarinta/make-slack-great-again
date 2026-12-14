// A short-lived same-user command, announced to the desktop with an opaque ID.
// Its private directory holds bounded JSON and, for a download, the file bytes.
// The caller owns cleanup.
#pragma once

#include "app/agent_cli/commands.h"

#include <memory>
#include <string>

namespace agent_cli {

class AttachmentSpool;

struct Request {
    std::string    directory;
    json::Document document;
    int64_t        deadline = 0;

    // A timeout or the caller removing its request cancels further Slack calls.
    bool active() const;
    // Exact binary-download job only. Bytes can be published only under its
    // own private directory, never to a path supplied by a CLI argument.
    std::shared_ptr<AttachmentSpool> openAttachment() const;
    bool                             finish(const Result &result) const;

private:
    class Attachment;
    mutable std::shared_ptr<Attachment> _attachment;
};

// Claims a request exactly once under <cacheDir>/agent-cli. The ID is never a path.
std::shared_ptr<Request> takeRequest(const std::string &cacheDir, std::string_view id);

// Applied changes require a user-managed grant in the application config directory.
bool permitted(const std::string &configDir, json::Value request);
// Check verified files.info metadata for a download before releasing its bytes.
bool permittedFile(const std::string &configDir, json::Value request, json::Value file);
// The user's attachment size limit for the request's workspace, in bytes:
// "download_limit_mib" there or under "*", 1 to 1024; otherwise 5 MiB.
size_t downloadLimit(const std::string &configDir, json::Value request);

} // namespace agent_cli
