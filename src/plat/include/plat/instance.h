#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace plat {

// Deliver background arguments on the existing per-user single-instance
// channel without constructing an App, claiming the key or asking for focus.
// True only when the running primary acknowledged the frame.
bool forwardToInstance(std::string_view key, const std::vector<std::string> &args);

} // namespace plat
