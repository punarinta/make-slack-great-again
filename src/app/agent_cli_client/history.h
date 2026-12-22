#pragma once

#include "app/agent_cli_client/client.h"

namespace cli {

std::optional<Command> historyCommand(const Args &args);
Reply                  runHistory(const Command &command, Deadline deadline);

} // namespace cli
