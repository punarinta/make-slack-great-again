// What a message record says beyond its text.
#pragma once

#include "app/agent_cli/commands.h"

namespace model {
class Store;
}
namespace agent_cli {

// Safe Slack attachment handles and the other details of a message.
void writeMessageDetails(
    json::Writer &out, json::Value message, std::string_view channel, std::string_view workspaceHost
);

// Called on the app loop after a read. Resolve only the authors present in
// the response, using the existing roster without an extra Slack request.
void resolveMessageAuthors(Result &result, const model::Store &store);

} // namespace agent_cli
