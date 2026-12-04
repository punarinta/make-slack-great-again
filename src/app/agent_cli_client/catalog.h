#pragma once

#include "app/agent_cli_client/client.h"

namespace cli {

struct MessageLink;
std::optional<Reply> capabilities(const Args &arguments);
std::string          catalogHelp(std::string_view action);

// Live directory matches in listing order. An exact ID takes precedence over aliases.
std::vector<json::Value> matchingWorkspaces(
    json::Value listed, std::string_view selector, const MessageLink *link = nullptr
);
std::optional<Reply> requireOneWorkspace(std::vector<json::Value> &rows, bool preferActive);

std::optional<Reply> selectLiveWorkspace(
    Desktop           &desktop,
    std::string_view   selector,
    Deadline           deadline,
    std::string       &team,
    const MessageLink *link = nullptr
);
std::optional<Reply> liveExchange(
    Desktop         &desktop,
    std::string_view team,
    std::string      command,
    Deadline         deadline,
    json::Document  &doc,
    bool             preview = false,
    bool             change  = false
);

std::optional<Command> catalogCommand(const Args &args);
std::optional<Reply>   runCatalog(Desktop &desktop, const Command &command, Deadline deadline);

} // namespace cli
