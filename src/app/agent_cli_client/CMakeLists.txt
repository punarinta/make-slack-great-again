# msga_agent_cli_client — the Slack command line inside the msga executable
# (mode.h: `msga-slack …` by name, or `msga slack …`). It needs msga_base and
# plat's instance channel only, and runs before anything of the desktop starts.
add_library(msga_agent_cli_client STATIC main.cpp cache.cpp catalog.cpp history.cpp help.cpp
    input.cpp unicode.cpp desktop.cpp download.cpp environment.cpp io.cpp ssh.cpp)
if(WIN32)
    target_sources(msga_agent_cli_client PRIVATE startup_win.cpp)
else()
    target_sources(msga_agent_cli_client PRIVATE startup_posix.cpp)
endif()
target_link_libraries(msga_agent_cli_client PUBLIC msga_app_core msga_text msga_flags)
