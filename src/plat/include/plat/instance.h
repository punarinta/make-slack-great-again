#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace plat {

// Deliver background arguments on the existing per-user single-instance
// channel without constructing an App, claiming the key or asking for focus.
// True only when the running primary acknowledged the frame.
bool forwardToInstance(std::string_view key, const std::vector<std::string> &args);

// True when a primary instance holds `key` now. Creates nothing.
bool instanceRunning(std::string_view key);

// Whether this platform's channel has the request/reply endpoint below.
bool instanceStreams();

// A stream to the primary's request/reply endpoint (App::onInstanceRequest):
// a connected close-on-exec descriptor the caller owns. -1 when no primary
// runs, or where the platform's channel carries forwardToInstance() only
// (macOS, Windows).
int connectToInstance(std::string_view key);

} // namespace plat
