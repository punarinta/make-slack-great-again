// The local CLI runs its fixed operations through the already-open account.
#pragma once

#include "app/agent_cli/catalog.h"
#include "prim/fn.h"

namespace slack {
class SlackBackend;
}

namespace agent_cli {

// Enter on the UI loop after resolving this exact team. The request is copied.
// requestActive and done run only on that loop. An expired request cannot start
// a further Slack call. The caller owns the lifetime of its response channel.
void runLive(
    slack::SlackBackend        &backend,
    std::string_view            exactTeam,
    json::Value                 request,
    prim::Fn<void(Result)>      done,
    prim::Fn<bool()>            requestActive  = {},
    prim::Fn<bool(json::Value)> fileAllowed    = {},
    OpenAttachment              openAttachment = {},
    size_t                      downloadLimit  = defaultDownloadLimit
);

} // namespace agent_cli
