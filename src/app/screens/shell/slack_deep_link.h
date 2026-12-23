#pragma once

#include "app/model/types.h"

#include <string>
#include <string_view>

namespace shell {

struct SlackDeepLink {
    enum class Kind { None, Workspace, Conversation, User, App, File, ShareFile };

    Kind        kind = Kind::None;
    std::string team, host, id, tab;
    model::Ts   message = 0, thread = 0;
    bool        channelName = false;
};

bool          isSlackUrl(std::string_view url);
// Only the workspace host from an HTTPS desktop sign-in handoff.
std::string   slackSigninWorkspace(std::string_view url);
SlackDeepLink parseSlackDeepLink(std::string_view url);

} // namespace shell
