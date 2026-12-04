#include "app/mcp/token.h"

#include "base/crypto.h" // crypto::randomHex: the project's random-bytes-as-hex helper

namespace mcp::token {

std::string generate() {
    // randomHex(n) draws n bytes from the OS CSPRNG and returns them as lower
    // case hex, "" only if the OS refused (which callers treat as fatal).
    return crypto::randomHex(32);
}

bool equal(std::string_view a, std::string_view b) {
    // An empty token never matches (it would mean "no auth"); compare every
    // byte regardless of where the first difference is, so timing leaks nothing.
    if (a.empty() || a.size() != b.size())
        return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i)
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    return diff == 0;
}

} // namespace mcp::token
