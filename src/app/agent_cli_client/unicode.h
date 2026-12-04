#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace cli {

std::string casefold(std::string_view text);
bool        wordCodePoint(uint32_t cp);
bool        ignoredForConfirmationCodePoint(uint32_t cp);
std::string unescapeHtml(std::string_view text);

} // namespace cli
