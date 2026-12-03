# The MCP server suites (msga_app_mcp). Suites of msga_app_tests
# (../CMakeLists.txt); ctest test core_mcp_<suite> each.
set(mcp_suites http jsonrpc workspaces format)
# The tool and server suites drive the fake Slack, whose runner is POSIX-only
# (support/fake_slack_server.cpp), so they are not built on Windows. The
# listener and framing suites above are platform-neutral and do run there.
if(NOT WIN32)
    list(APPEND mcp_suites tools server)
endif()
target_link_libraries(msga_app_tests PRIVATE msga_app_mcp)
foreach(s ${mcp_suites})
    target_sources(msga_app_tests PRIVATE test_mcp_${s}.cpp)
    msga_add_test(core_mcp_${s} COMMAND msga_app_tests test_mcp_${s} TZ LABELS core mcp)
endforeach()
