#pragma once

#include "app/agent_cli_client/client.h"

namespace cli {

struct MessageLink;
std::optional<Reply> capabilities(const Args &arguments);
std::string          catalogHelp(std::string_view action);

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
