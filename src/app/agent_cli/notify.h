#pragma once

#include <string_view>

namespace agent_cli {

inline constexpr std::string_view kNotifyArg = "--agent-cli-notify=";

inline bool isNotifyArg(std::string_view arg) {
    return arg == "--agent-cli-notify" || arg.starts_with(kNotifyArg);
}

inline bool validRequestId(std::string_view id) {
    return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

} // namespace agent_cli
