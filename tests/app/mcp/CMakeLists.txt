# The MCP server suites (msga_app_mcp). Suites of msga_app_tests
# (../CMakeLists.txt); ctest test core_mcp_<suite> each.
set(mcp_suites http jsonrpc workspaces format tools server)
target_link_libraries(msga_app_tests PRIVATE msga_app_mcp)
foreach(s ${mcp_suites})
    target_sources(msga_app_tests PRIVATE test_mcp_${s}.cpp)
    msga_add_test(core_mcp_${s} COMMAND msga_app_tests test_mcp_${s} TZ LABELS core mcp)
endforeach()
