# msga's C++ core for PEOS (personal-os), compiled outside the OS: the flags
# and include order every PEOS build of the core gets, against the PEOS C
# library ABI and nothing else of the SDK (personal-os
# docs/toolchain/OTHER-SOFTWARE.md 4). scripts/make-peos-prebuilt.sh drives
# it; the result is what the package peos-research/msga carries in prebuilt/
# and the OS links with its port.
#   cmake -S . -B build-peos-core -G Ninja -DCMAKE_TOOLCHAIN_FILE=src/plat/cmake/peos-core.cmake \
#         -DMSGA_PEOS_CABI=src/plat/peos-c-abi -DMSGA_PEOS_RUNTIME=<runtime> \
#         -DMSGA_PLATFORM=port -DMSGA_PORT_IMPL=none
# MSGA_PEOS_CABI: the C library ABI's headers, include/ and compat/include/
# as an SDK has them: the snapshot in src/plat/peos-c-abi (scripts/
# peos-c-abi.sh), or an SDK itself. MSGA_PEOS_RUNTIME: libc++'s headers (and
# libraries) built for PEOS (scripts/build-peos-runtime.sh).
#
# Nothing is linked here (PEOS's linker, peld, is the OS's): the msga
# executable's "link" (scripts/peos-core-link.sh) writes the objects and
# archives it would have linked, one a line, into <build>/msga.
#
# The target: x86-64 (the baseline: no -march), static non-PIE images, TLS
# variant II at %fs (local-exec), CET shadow stacks (-fcf-protection=return).
# No exceptions anywhere; RTTI only where a target turns it on (Hunspell).
# A PEOS build with the port (the private src/plat/cmake/peos-clang.cmake)
# includes this file with the SDK as MSGA_PEOS_CABI and links with peld.
set(MSGA_PEOS_CABI "" CACHE PATH "PEOS C library ABI headers (src/plat/peos-c-abi, or an SDK)")
set(MSGA_PEOS_RUNTIME "" CACHE PATH "C++ runtime built for PEOS (scripts/build-peos-runtime.sh)")
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES MSGA_PEOS_CABI MSGA_PEOS_RUNTIME)

foreach(dir "${MSGA_PEOS_CABI}/include" "${MSGA_PEOS_CABI}/compat/include"
        "${MSGA_PEOS_RUNTIME}/include/c++/v1")
    if(NOT IS_DIRECTORY "${dir}")
        message(FATAL_ERROR "peos-core.cmake: no ${dir} (MSGA_PEOS_CABI, MSGA_PEOS_RUNTIME)")
    endif()
endforeach()
get_filename_component(MSGA_PEOS_CABI "${MSGA_PEOS_CABI}" ABSOLUTE)
get_filename_component(MSGA_PEOS_RUNTIME "${MSGA_PEOS_RUNTIME}" ABSOLUTE)

# No OS CMake knows: Generic, with UNIX for the POSIX-shaped parts of the
# build scripts (find_package(Threads) finds libcompat's pthread.h).
set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(UNIX 1)
set(MSGA_PEOS ON)

set(_triple x86_64-unknown-none-elf)
set(CMAKE_C_COMPILER clang)
set(CMAKE_CXX_COMPILER clang++)
set(CMAKE_ASM_COMPILER clang)
set(CMAKE_C_COMPILER_TARGET ${_triple})
set(CMAKE_CXX_COMPILER_TARGET ${_triple})
set(CMAKE_ASM_COMPILER_TARGET ${_triple})
find_program(_llvm_ar NAMES llvm-ar llvm-ar-21 ar HINTS /usr/lib/llvm-21/bin REQUIRED)
find_program(_llvm_ranlib NAMES llvm-ranlib llvm-ranlib-21 ranlib HINTS /usr/lib/llvm-21/bin REQUIRED)
set(CMAKE_AR "${_llvm_ar}" CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "${_llvm_ranlib}" CACHE FILEPATH "" FORCE)
# Checks compile, never link: the image needs peld and a layout.
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

# Include order (decided with personal-os, A4): libc++, then libcompat's
# POSIX headers (they #include_next libc's), then libc's, then clang's own.
# The C library's stddef.h, stdint.h, stdarg.h, limits.h, float.h and
# stdbool.h win (they are C++-clean); clang's resource directory only
# supplies what they have not: the intrinsics (immintrin.h ...).
execute_process(COMMAND ${CMAKE_C_COMPILER} -print-resource-dir OUTPUT_VARIABLE _resource
    OUTPUT_STRIP_TRAILING_WHITESPACE)
set(_inc_c "-isystem ${MSGA_PEOS_CABI}/compat/include -isystem ${MSGA_PEOS_CABI}/include -isystem ${_resource}/include")
set(_inc_cxx "-nostdinc++ -isystem ${MSGA_PEOS_RUNTIME}/include/c++/v1 ${_inc_c}")
# The canary: clang reads a global __stack_chk_guard on a target it has no
# OS for (only glibc, Android and Fuchsia triples get %fs:0x28); PEOS's
# start.o defines it (hidden, weak) and copies %fs:0x28 into it before any
# constructor runs.
set(_flags "-nostdinc -fno-pic -fno-pie -ffunction-sections -fdata-sections -fstack-protector-strong -fcf-protection=return -ftls-model=local-exec -fno-plt -fno-asynchronous-unwind-tables -fno-unwind-tables -D__PEOS__=1")
set(CMAKE_C_FLAGS_INIT "${_flags} ${_inc_c}")
set(CMAKE_CXX_FLAGS_INIT "${_flags} -fno-exceptions ${_inc_cxx}")
set(CMAKE_ASM_FLAGS_INIT "${_flags} ${_inc_c}")

# The "link": the inputs written down for scripts/make-peos-prebuilt.sh.
get_filename_component(_core_link "${CMAKE_CURRENT_LIST_DIR}/../../../scripts/peos-core-link.sh" ABSOLUTE)
set(CMAKE_CXX_LINK_EXECUTABLE "sh ${_core_link} -o <TARGET> <OBJECTS> <LINK_LIBRARIES>")
set(CMAKE_C_LINK_EXECUTABLE "sh ${_core_link} -o <TARGET> <OBJECTS> <LINK_LIBRARIES>")

set(CMAKE_FIND_ROOT_PATH "${MSGA_PEOS_CABI}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
