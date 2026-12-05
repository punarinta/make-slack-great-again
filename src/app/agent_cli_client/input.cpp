#include "app/agent_cli_client/input.h"

#include "base/file.h"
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
    std::string normalized;
    normalized.reserve(body.size());
    bool visible = false;
    for (size_t i = 0; i < body.size();) {
        if (body[i] == '\r' && i + 1 < body.size() && body[i + 1] == '\n')
            ++i;
        const auto start = i;
        const auto cp    = utf8::decode(body, i);
        if ((cp < 32 && cp != '\n' && cp != '\t') || (cp >= 127 && cp <= 159))
            return error(2, "empty-message-or-control-character");
        visible |= !utf8::isSpace(cp);
        normalized.append(body, start, i - start);
    }
    if (!visible)
        return error(2, "empty-message-or-control-character");
    body = std::move(normalized);
    return {};
}

} // namespace cli
