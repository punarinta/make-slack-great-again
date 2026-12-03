// A short-lived same-user command, announced to the desktop with an opaque ID.
// Only this directory and bounded JSON are shared. The caller owns cleanup.
#pragma once

#include "app/agent_cli/commands.h"

#include <memory>
#include <string>

namespace agent_cli {

struct Request {
    std::string    directory;
    json::Document document;
    int64_t        deadline = 0;

    // A timeout or the caller removing its request cancels further Slack calls.
    bool active() const;
    void finish(const Result &result) const;
};

// Claims a request exactly once under <cacheDir>/agent-cli. The ID is never a path.
std::shared_ptr<Request> takeRequest(const std::string &cacheDir, std::string_view id);

// Applied changes require a user-managed grant in the application config directory.
bool permitted(const std::string &configDir, json::Value request);
// Check verified files.info metadata for a download before releasing its bytes.
bool permittedFile(const std::string &configDir, json::Value request, json::Value file);

} // namespace agent_cli
