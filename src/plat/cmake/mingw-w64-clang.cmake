# mingw-w64.cmake with clang and lld in place of GCC and ld.bfd: what
# scripts/release-windows.sh ships. Everything else is still the mingw-w64
# package's: headers, CRT, windres, and GCC's libstdc++, libgcc and winpthread.
# The GCC toolchain file stays the one for everyday Windows builds.
include(${CMAKE_CURRENT_LIST_DIR}/mingw-w64.cmake)

# Where the package keeps GCC's own libraries and the libstdc++ headers. Clang
# doesn't look there by itself: Debian names the folder "13-posix", not "13".
execute_process(
    COMMAND ${PLAT_MINGW_PREFIX}-gcc-posix -print-libgcc-file-name
    OUTPUT_VARIABLE _libgcc OUTPUT_STRIP_TRAILING_WHITESPACE)
get_filename_component(_gcc_dir "${_libgcc}" DIRECTORY)
if(NOT EXISTS "${_gcc_dir}/include/c++")
    message(FATAL_ERROR "No libstdc++ headers beside ${PLAT_MINGW_PREFIX}-gcc-posix's libgcc (${_libgcc})")
endif()

set(CMAKE_C_COMPILER clang)
set(CMAKE_CXX_COMPILER clang++)
set(CMAKE_C_COMPILER_TARGET ${PLAT_MINGW_PREFIX})
set(CMAKE_CXX_COMPILER_TARGET ${PLAT_MINGW_PREFIX})
set(CMAKE_CXX_FLAGS_INIT
    "-nostdinc++ -isystem ${_gcc_dir}/include/c++ -isystem ${_gcc_dir}/include/c++/${PLAT_MINGW_PREFIX}")
# -pthread: libstdc++ needs winpthread, which only the GCC driver adds unasked.
# --stack: 2 MB for every thread, as ld.bfd makes it; lld's default is 1 MB.
set(CMAKE_EXE_LINKER_FLAGS_INIT
    "-fuse-ld=lld -pthread -Wl,--stack,2097152 -L${_gcc_dir} -B${_gcc_dir}")
# lld's mingw driver has no --dependency-file, which CMake passes to it.
set(CMAKE_LINK_DEPENDS_USE_LINKER OFF)
