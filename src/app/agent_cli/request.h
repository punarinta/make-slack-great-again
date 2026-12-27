// A short-lived same-user command, announced to the desktop with an opaque ID.
// Its private directory holds bounded JSON and, for a download, the file.
// The caller owns cleanup.
#pragma once

#include "app/agent_cli/commands.h"
#include "app/agent_cli/notify.h"
#include "base/file.h"

#include <memory>
#include <string>

namespace agent_cli {

struct Request {
    std::string    directory;
    json::Document document;
    int64_t        deadline = 0;
    int            lock     = -1; // the request file, which a living caller keeps locked (POSIX)

    Request()                           = default;
    Request(const Request &)            = delete;
    Request &operator=(const Request &) = delete;
    ~Request();

    // A timeout or the caller going away cancels further Slack calls.
    bool        active() const;
    std::string attachment() const { return file::join(directory, std::string(kAttachment)); }
    bool        finish(const Result &result) const;
};

// Claims a request exactly once under <cacheDir>/agent-cli. The ID is never a path.
std::shared_ptr<Request> takeRequest(const std::string &cacheDir, std::string_view id);

} // namespace agent_cli
