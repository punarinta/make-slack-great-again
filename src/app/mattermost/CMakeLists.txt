# msga_app_mattermost — the Mattermost workspace: one team of a server over
# its REST API v4 and WebSocket. Built only with -DMSGA_MULTIBACKEND=ON.
add_library(msga_app_mattermost STATIC
    api.cpp
    convert.cpp
    backend.cpp
    session.cpp
    status_poll.cpp
)
# Posts are Markdown: Claude Code's renderer turns them into mrkdwn.
target_link_libraries(msga_app_mattermost PUBLIC msga_app_core msga_net msga_flags PRIVATE msga_app_claude)
