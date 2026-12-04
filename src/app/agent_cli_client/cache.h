#pragma once

#include "app/agent_cli_client/client.h"

namespace cli {

struct MessageLink {
    std::string team, host, channel;
    int64_t     target = 0, root = 0;

    bool  matchesWorkspace(std::string_view id, std::string_view workspaceHost) const;
    Reply open(const std::string &executable, std::string_view url,
               std::string_view workspace) const;
};

int64_t                    slackTimestamp(std::string_view value);
std::string                formatTimestamp(int64_t value);
void                       optionalTimestamp(json::Writer &out, int64_t value);
std::optional<MessageLink> parsePermalink(std::string_view input);
Reply                      unverifiedPermalinkWorkspace();
bool                       isActivity(std::string_view subtype);
std::string                cachedConversation(std::string_view team, std::string_view channel);
// The ID of the one channel the desktop lists under this exact #name, or empty.
std::string                cachedChannelId(std::string_view team, std::string_view name);
int64_t cachedThread(std::string_view team, std::string_view channel, int64_t target);

bool cacheCommand(const Args &words);

// An empty result leaves command handling to the compatibility client.
std::optional<Reply> runCached(const Args &words);

} // namespace cli
