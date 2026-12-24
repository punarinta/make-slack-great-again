#include "app/agent_cli_client/input.h"

#include "base/file.h"
#include "base/str.h"
#include "base/utf8.h"

#include <cstdio>

namespace cli {

bool optionValue(const Args &args, size_t &i, size_t equals, std::string_view &value) {
    if (equals != std::string_view::npos) {
        value = std::string_view(args[i]).substr(equals + 1);
    } else {
        if (i + 1 == args.size() || (args[i + 1] != "-" && args[i + 1].starts_with('-')))
            return false;
        value = args[++i];
    }
    return true;
}

bool oneOf(std::string_view word, std::string_view list) {
    str::Splitter words(list, ' ');
    for (std::string_view next; words.next(&next);)
        if (next == word)
            return true;
    return false;
}

namespace {
std::optional<Reply>
readBody(std::string_view name, const std::optional<std::string> &input, std::string &body) {
    constexpr size_t limit = 4 * 12000 + 1024;
    if (name.empty())
        return {};
    if (name == "-") {
        if (input)
            body = *input;
        else {
            body.resize(limit + 1);
            const auto count = std::fread(body.data(), 1, body.size(), stdin);
            if (std::ferror(stdin))
                return error(2, "message-file-must-be-readable-utf8");
            body.resize(count);
        }
    } else if (!file::readRange(name, 0, limit + 1, &body))
        return error(2, "message-file-must-be-readable-utf8");
    if (body.empty() || body.size() > limit || body.find('\0') != std::string::npos)
        return error(2, "empty-or-oversized-message");
    if (!utf8::isValid(body))
        return error(2, "message-file-must-be-readable-utf8");
    for (size_t at = 0; (at = body.find("\r\n", at)) != body.npos;)
        body.erase(at, 1);
    return {};
}
} // namespace

std::optional<Reply> Message::read(
    std::string_view textFile, std::string_view blocksFile, const std::optional<std::string> &input
) {
    if (textFile == "-" && blocksFile == "-")
        return error(2, "stdin-used-twice");
    std::string source;
    if (auto failure = readBody(textFile, input, body))
        return failure;
    if (auto failure = readBody(blocksFile, input, source))
        return failure;
    if (source.empty())
        return {};
    if (!file.parse(std::move(source)))
        return error(2, "invalid-blocks-json");
    blocks = file.root();
    if (blocks.isObject()) {
        for (const auto value : blocks)
            if (!oneOf(value.key(), "text blocks"))
                return error(2, "ambiguous-slack-message-input");
        const auto fallback = blocks["text"];
        if (fallback.exists() && !fallback.isString())
            return error(2, "invalid-blocks-fallback-text");
        if (!body.empty() && !fallback.str().empty())
            return error(2, "ambiguous-slack-message-input");
        if (body.empty())
            body = fallback.str();
        blocks = blocks["blocks"];
    }
    bool valid = blocks.isArray() && blocks.size();
    for (const auto value : blocks)
        valid = valid && value.isObject();
    if (!valid)
        return error(2, "blocks-must-be-a-nonempty-array-of-objects");
    return {};
}

} // namespace cli
