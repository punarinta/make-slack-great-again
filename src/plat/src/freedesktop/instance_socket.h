// Per-user Unix desktop endpoint. These functions have no window system dependencies.
#pragma once

#include <string>
#include <string_view>
#include <sys/types.h>
#include <sys/un.h>

namespace plat::linux_instance {

inline constexpr int kSecondaryMs = 3000; // send + ack budget for a later launch
bool                 peerUid(int fd, uid_t *uid);
std::string          runtimeSocketDir(const char *rt);
std::string          fallbackDir();
std::string          socketName(std::string_view key);
bool                 makeAddr(const std::string &path, sockaddr_un *address);
// A connected, close-on-exec fd owned by the caller, or -1 if no trusted primary was found.
// Never creates a socket directory or acquires the instance lock.
int                  connectExisting(std::string_view key);

} // namespace plat::linux_instance
