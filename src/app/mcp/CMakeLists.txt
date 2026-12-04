# msga_app_mcp — the MCP server: a loopback HTTP endpoint over the app's
# signed-in Slack workspaces (see docs/MCP.md).
add_library(msga_app_mcp STATIC
    http.cpp
    jsonrpc.cpp
    workspaces.cpp
    token.cpp
    gates.cpp
    format.cpp
    slack_api.cpp
    tools.cpp
    server.cpp
)
target_include_directories(msga_app_mcp PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(msga_app_mcp PUBLIC
    msga_app_core msga_app_slack msga_net msga_base plat msga_flags)

if(WIN32)
    # Winsock: the MCP listener's loopback HTTP socket.
    target_link_libraries(msga_app_mcp PRIVATE ws2_32)
endif()

# The MCP server's initialize result carries the app version (server.cpp).
include(${CMAKE_CURRENT_SOURCE_DIR}/../../../version.cmake)
set_property(SOURCE server.cpp APPEND PROPERTY COMPILE_DEFINITIONS
    MSGA_MCP_VERSION="${MSGA_VERSION}")
