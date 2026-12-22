// The names behind <@USER> mentions in cached and live message records.
#pragma once

#include "base/json.h"
#include "prim/fn.h"

#include <algorithm>
#include <vector>

namespace agent_cli {

inline void writeMentions(
    json::Writer                                   &out,
    std::string_view                                text,
    prim::FnRef<std::string_view(std::string_view)> displayName
) {
    std::vector<std::string_view> named;
    for (size_t at = text.find("<@"); at != text.npos; at = text.find("<@", at + 2)) {
        const auto end = text.find_first_of("|>", at);
        if (end == text.npos)
            break;
        const auto id = text.substr(at + 2, end - at - 2);
        if (std::ranges::find(named, id) != named.end())
            continue;
        const auto name = displayName(id);
        if (name.empty())
            continue;
        if (named.empty())
            out.key("mentions").beginObject();
        named.push_back(id);
        out.key(id).value(name);
    }
    if (!named.empty())
        out.endObject();
}

} // namespace agent_cli
