// The MCP server's view of the app's signed-in Slack workspaces. shell::Accounts
// implements it; the server only reads.
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace model {
class Store;
}
namespace slack {
struct Auth;
}

namespace mcp {

struct Workspace {
    std::string         key;    // "slack:T0123"
    std::string         teamId; // "T0123"
    std::string         slug;   // "acme"
    std::string         name;   // display name
    const slack::Auth  *auth   = nullptr;
    const model::Store *store  = nullptr; // live directory (loop thread)
    bool                active = false;
};

class Workspaces {
public:
    virtual ~Workspaces()                                                = default;
    virtual std::vector<Workspace> list() const                          = 0;
    virtual const Workspace       *find(std::string_view selector) const = 0;
};

// Matches key or team id exactly, then slug or name case-insensitively; null
// for an empty selector or when nothing matches.
const Workspace *matchWorkspace(const std::vector<Workspace> &all, std::string_view selector);

// The host label of a workspace URL: "https://acme.slack.com/" → "acme"; "" if none.
std::string slugFromUrl(std::string_view workspaceUrl);

} // namespace mcp
