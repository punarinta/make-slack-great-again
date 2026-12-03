// Fixed, workspace-scoped operations. The desktop supplies the Slack client.
// Callers cannot choose an API method, URL or credentials.
#pragma once

#include "base/json.h"
#include "prim/fn.h"

#include <functional>
#include <map>
#include <string>
#include <string_view>

namespace agent_cli {

struct CatalogAccess;

using Call = prim::Fn<
    std::string(std::string_view method, std::string form, json::Document &answer, int timeoutMs)>;

using DmChannels = std::map<std::string, std::string, std::less<>>; // peer ID to its DM channel

struct Result {
    int         code;
    std::string json;
};

Result error(int code, std::string_view reason);
// One live operation. The exact workspace comes from the running application.
Result execute(
    json::Value          request,
    std::string_view     workspace,
    const Call          &call,
    const DmChannels    &dmChannels = {},
    const CatalogAccess *catalog    = nullptr
);

} // namespace agent_cli
