#pragma once

#include "app/agent_cli_client/client.h"

namespace cli {
std::optional<Reply> help(const Args &args);
}
