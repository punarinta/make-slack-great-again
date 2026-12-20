// Whose status the regular refresh asks for. Mattermost tells a user's
// status changes (status_change) only to that user's own connections, so
// everyone else's come from polling users/status/ids, as the web app does
// every minute (addVisibleUsersInCurrentChannelAndSelfToStatusPoll): the
// peers of my open DMs, who wrote among the open conversation's latest
// messages, and me.
#pragma once

#include "app/model/store.h"

#include <cstddef>
#include <vector>

namespace mattermost {

constexpr size_t kStatusBatch       = 200; // ids per users/status/ids (the web app's)
constexpr size_t kStatusRecentPosts = 30;  // of the open conversation's latest messages

// Unique, in that order (DM peers, recent writers, me); users without an
// id (not known to the server yet) are left out.
std::vector<model::UserRef>
statusPollUsers(const model::Store &s, model::ConvRef open, size_t recent);

} // namespace mattermost
