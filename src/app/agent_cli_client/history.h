#pragma once

#include "app/agent_cli_client/client.h"

namespace cli {

std::optional<Reply> resolveLiveTarget(
    std::string_view workspace,
    std::string_view query,
    Deadline         deadline,
    std::string     &id,
    std::string     &peer,
    bool             userOnly = false
);

void                   searchSince(Args &args);
std::optional<Command> historyCommand(const Args &args);
Reply                  runHistory(const Command &command, Deadline deadline);

} // namespace cli
