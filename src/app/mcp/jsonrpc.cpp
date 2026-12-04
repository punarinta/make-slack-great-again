#include "app/mcp/jsonrpc.h"

#include "base/json.h"

namespace mcp::jsonrpc {

std::string success(std::string_view idJson, std::string_view resultJson) {
    std::string out = R"({"jsonrpc":"2.0","id":)";
    out += idJson;
    out += R"(,"result":)";
    out += resultJson;
    out += '}';
    return out;
}

std::string failure(std::string_view idJson, int code, std::string_view message) {
    std::string out = R"({"jsonrpc":"2.0","id":)";
    out += idJson;
    out += R"(,"error":{"code":)";
    out += std::to_string(code);
    out += R"(,"message":)";
    json::escapeString(out, message);
    out += "}}";
    return out;
}

} // namespace mcp::jsonrpc
