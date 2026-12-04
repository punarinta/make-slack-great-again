set(_plat_src "${CMAKE_CURRENT_SOURCE_DIR}/../../plat/src")
add_executable(msga-slack main.cpp desktop.cpp download.cpp io.cpp remote.cpp
    "${_plat_src}/freedesktop/instance_socket.cpp")
target_include_directories(msga-slack PRIVATE "${_plat_src}")
target_link_libraries(msga-slack PRIVATE msga_base)
set_target_properties(msga-slack PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

# Use only the needed parts of libstdc++ when its archive is available. Minimal
# Linux development installations often ship only the shared C++ runtime.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND NOT MSGA_STATIC)
    find_file(MSGA_CLI_STATIC_CXX NAMES libstdc++.a HINTS ${CMAKE_CXX_IMPLICIT_LINK_DIRECTORIES})
    if(MSGA_CLI_STATIC_CXX)
        get_filename_component(_runtime_dir "${MSGA_CLI_STATIC_CXX}" DIRECTORY)
        target_link_directories(msga-slack PRIVATE "${_runtime_dir}")
        target_link_options(msga-slack PRIVATE -static-libstdc++ -static-libgcc LINKER:--as-needed)
    endif()
endif()

file(RELATIVE_PATH _helper "${CMAKE_INSTALL_FULL_BINDIR}" "${CMAKE_INSTALL_FULL_LIBEXECDIR}/msga/msga-slack.py")
target_compile_definitions(msga-slack PRIVATE MSGA_HELPER_RELATIVE="${_helper}")
# Both the build tree and a relocated install prefix have a matching portable helper.
configure_file("${_agent_script}" "${CMAKE_BINARY_DIR}/libexec/msga/msga-slack.py" COPYONLY)
install(TARGETS msga-slack RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(PROGRAMS "${_agent_script}" DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/msga" RENAME msga-slack.py)
