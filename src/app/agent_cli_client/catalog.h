// The table-driven commands that ask Slack through the running desktop, and the workspaces
// it is signed in to.
#pragma once

#include "app/agent_cli_client/client.h"

namespace cli {

struct MessageLink;

std::string catalogHelp(std::string_view action);

// Those that fit the selector (an ID, name or slug; empty: all) and the link.
// An error when a selector or a link fits none, or a selector several.
std::optional<Reply> listWorkspaces(
    std::string_view          selector,
    const MessageLink        *link,
    Deadline                  deadline,
    json::Document           &listed,
    std::vector<json::Value> &rows
);
// Asks Slack who is signed in to this workspace.
std::optional<Reply> signedIn(std::string_view team, Deadline deadline, json::Document &identity);
// The one workspace a command means: the active one unless the selector or link says more.
std::optional<Reply> selectLiveWorkspace(
    std::string_view   selector,
    Deadline           deadline,
    std::string       &team,
    const MessageLink *link = nullptr
);
// One request about `team`, its answer in `doc`. After a Change that got no clear answer
// the error is 31: it may have reached Slack.
enum class Effect { None, Preview, Change };
std::optional<Reply> liveExchange(
    std::string_view team,
    std::string_view request,
    Deadline         deadline,
    json::Document  &doc,
    Effect           effect = Effect::None
);

// What the grants file lets the command line do in one workspace.
std::optional<Reply>   capabilities(const Args &args);
std::optional<Command> catalogCommand(const Args &args);
Reply                  runCatalog(const Command &command, Deadline deadline);

} // namespace cli
