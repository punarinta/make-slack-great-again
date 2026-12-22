#pragma once

#include "app/agent_cli_client/client.h"

namespace cli {

// `files download`: saves the file as `out`, never over an existing one. Without `out` it
// goes to a private directory in MSGA's cache for a day, and "-" answers it as base64.
Reply download(
    std::string_view team, std::string_view file, const std::string &out, Deadline deadline
);

} // namespace cli
