// The MCP endpoint's local bearer token. Generated once, kept in the OS secret
// store by the caller (Settings); this unit is only generation and comparison.
#pragma once

#include <string>
#include <string_view>

namespace mcp::token {

// 32 random bytes, lowercase hex (64 chars).
std::string generate();
// Constant-time equality (both must be non-empty to match).
bool        equal(std::string_view a, std::string_view b);

} // namespace mcp::token
