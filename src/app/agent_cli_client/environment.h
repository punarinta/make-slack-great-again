#pragma once

#include <string>

namespace cli {

std::string cacheDirectory();
std::string configDirectory();
std::string desktopExecutable();
bool        desktopRunning();

} // namespace cli
