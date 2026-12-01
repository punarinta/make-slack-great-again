# msga_app_mattermost (Multibackend builds): text conversion, server
# addresses, the workspace record. A suite of msga_app_tests
# (../CMakeLists.txt), ctest test mattermost_convert.
target_link_libraries(msga_app_tests PRIVATE msga_app_mattermost)
target_sources(msga_app_tests PRIVATE test_mattermost.cpp)
msga_add_test(mattermost_convert COMMAND msga_app_tests test_mattermost LABELS mattermost)
