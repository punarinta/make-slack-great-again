// JSON-RPC 2.0 framing (the subset MCP needs).
#pragma once

#include <string>
#include <string_view>

namespace mcp::jsonrpc {

inline constexpr int kParseError       = -32700;
inline constexpr int kInvalidRequest   = -32600;
inline constexpr int kMethodNotFound   = -32601;
inline constexpr int kInvalidParams    = -32602;
inline constexpr int kInternal         = -32603;
inline constexpr int kResourceNotFound = -32002;

// {"jsonrpc":"2.0","id":<idJson>,"result":<resultJson>}
std::string success(std::string_view idJson, std::string_view resultJson);
// {"jsonrpc":"2.0","id":<idJson>,"error":{"code":<code>,"message":<message>}}
std::string failure(std::string_view idJson, int code, std::string_view message);

} // namespace mcp::jsonrpc
