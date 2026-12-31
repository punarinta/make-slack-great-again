#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace plat {

// Hands `args` to the running primary, as a second launch does, without an App
// or claiming the key. True once the primary acknowledged them.
bool forwardToInstance(std::string_view key, const std::vector<std::string> &args);

// True when a primary instance holds `key` now. Creates nothing.
bool instanceRunning(std::string_view key);

} // namespace plat
