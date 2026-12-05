#pragma once

#include "app/agent_cli_client/client.h"

namespace cli {

// Opens an existing private regular file without following its final link.
Fd                         openPrivateFile(const std::string &path);
std::optional<std::string> privateSnapshot(int fd, size_t limit);
bool                       privateDirectory(const std::string &path);

#ifdef _WIN32
Fd   openNewFile(const std::string &path);
bool publishNewFile(const std::string &staging, const std::string &output, bool &exists);
#endif

} // namespace cli
