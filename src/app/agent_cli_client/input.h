#pragma once

#include "app/agent_cli_client/client.h"

#include <charconv>

namespace cli {

// Accept --key=value or consume the next argument. A lone "-" can name stdin.
bool optionValue(const Args &args, size_t &i, size_t equals, std::string_view &value);

template <typename Integer>
bool parseInteger(std::string_view text, Integer &value) {
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

// A JSONL/SSH request supplies its own stdin. A direct command reads the
// caller's stdin only when its file argument is "-".
std::optional<Reply>
readBody(std::string_view name, const std::optional<std::string> &input, std::string &body);

} // namespace cli
