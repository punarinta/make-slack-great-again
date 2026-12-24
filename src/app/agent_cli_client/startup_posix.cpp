#include "app/agent_cli_client/client.h"

#include <csignal>

namespace cli {

Args startCommandLine(int argc, char **argv, int first) {
    signal(SIGPIPE, SIG_IGN);
    return Args(argv + first, argv + argc);
}

} // namespace cli
