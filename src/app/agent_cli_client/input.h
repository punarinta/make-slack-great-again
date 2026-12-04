#pragma once

#include "app/agent_cli_client/client.h"

namespace cli {

// A JSONL/SSH request supplies its own stdin. A direct command reads the
// caller's stdin only when its file argument is "-".
std::optional<Reply>
readBody(std::string_view name, const std::optional<std::string> &input, std::string &body);

} // namespace cli
