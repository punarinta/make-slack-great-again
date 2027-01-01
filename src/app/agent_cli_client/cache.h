#pragma once

#include "app/agent_cli_client/client.h"

namespace cli {

struct MessageLink {
    std::string team, host, channel;
    int64_t     target = 0, root = 0;

    bool matchesWorkspace(std::string_view id, std::string_view workspaceHost) const;
    Reply
    open(const std::string &executable, std::string_view url, std::string_view workspace) const;
};

int64_t                    slackTimestamp(std::string_view value);
std::string                formatTimestamp(int64_t value);
void                       optionalTimestamp(json::Writer &out, int64_t value);
std::optional<MessageLink> parsePermalink(std::string_view input);
Reply                      unverifiedPermalinkWorkspace();
bool                       isActivity(std::string_view subtype);

// Empty when the command is not a cached read.
std::optional<Reply> runCached(const Args &words);

} // namespace cli
