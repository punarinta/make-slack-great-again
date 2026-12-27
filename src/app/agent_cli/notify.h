// What the command line and the desktop agree on: a request is a private directory
// <cache>/agent-cli/<id>, and its ID travels to the running desktop as a launch argument.
#pragma once

#include <string>
#include <string_view>

namespace agent_cli {

inline constexpr std::string_view kNotifyArg  = "--agent-cli-notify=";
inline constexpr std::string_view kAttachment = "attachment.bin"; // a downloaded file
inline constexpr size_t           kMaxRequest = 96 * 1024;

inline bool validRequestId(std::string_view id) {
    return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

// A real directory or file, not a link, that only this user can open.
bool privatePath(const std::string &path, bool directory);

} // namespace agent_cli
