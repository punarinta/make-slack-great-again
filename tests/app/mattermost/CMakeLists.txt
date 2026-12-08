# msga_app_mattermost (Multibackend builds): text conversion, server
# addresses, the workspace record. A suite of msga_app_tests
# (../CMakeLists.txt), ctest test mattermost_convert.
target_link_libraries(msga_app_tests PRIVATE msga_app_mattermost)
# The backend's boot runs against the fake server (msga_llm_testkit), when built.
if(TARGET msga_llm_testkit)
    target_link_libraries(msga_app_tests PRIVATE msga_llm_testkit)
    target_compile_definitions(msga_app_tests PRIVATE MSGA_MM_FAKE_SERVER)
endif()
target_sources(msga_app_tests PRIVATE test_mattermost.cpp)
msga_add_test(mattermost_convert COMMAND msga_app_tests test_mattermost LABELS mattermost)
