#pragma once

#include "app/agent_cli_client/client.h"

namespace cli {

// The SSH alias of the computer whose desktop answers, from MSGA_SSH_HOST or else the
// caller's private ssh-host file; empty for this computer.
std::optional<Reply> desktopHost(std::string &host);

// Runs one command there as one line of its `session`. Files named in the arguments are
// this computer's: message files travel as standard input, and a download is copied here.
Reply runOverSsh(
    const std::string &host, Args args, int timeoutSeconds, const std::optional<std::string> &input
);

} // namespace cli
