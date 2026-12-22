#pragma once

#include "app/agent_cli_client/client.h"

#include <charconv>

namespace cli {

// Accept --key=value or consume the next argument. A lone "-" can name stdin.
bool optionValue(const Args &args, size_t &i, size_t equals, std::string_view &value);

template <typename Integer>
bool parseInteger(std::string_view text, Integer &value) {
    const auto end    = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

// `word` is one of the space-separated `list`.
bool oneOf(std::string_view word, std::string_view list);

// What a message is made of: a text file, a Block Kit file (an array, or an object with
// "blocks" and a fallback "text"), or both. For the file "-" it is `input`, which a session
// request supplies, or else the caller's standard input.
struct Message {
    std::string    body;
    json::Document file;
    json::Value    blocks;

    std::optional<Reply> read(
        std::string_view                  textFile,
        std::string_view                  blocksFile,
        const std::optional<std::string> &input
    );
};

} // namespace cli
