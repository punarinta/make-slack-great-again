#!/usr/bin/env bash
# msga's C++ runtime for PEOS (personal-os): libc++, libc++abi and
# compiler-rt's builtins from LLVM's own sources, the release matching the
# host's clang, built with the flags msga's core gets (src/plat/cmake/
# peos-core.cmake) against PEOS's C library headers.
# Usage:
#   scripts/build-peos-runtime.sh [--root <dir>] <headers>
#     <headers>: personal-os's SDK (build/esp/sdk), or the C library ABI
#                snapshot (src/plat/peos-c-abi: c-abi and the headers it
#                lists, as the package's prebuilt/ is built; scripts/
#                peos-c-abi.sh); only include/ and compat/include/ are read
#     --root:    where the builds, the runtime and the logs go (default
#                build-peos-sysroot/; make-peos-prebuilt.sh uses its own)
# Output, all under the root (gitignored):
#   runtime/   include/c++/v1 (with __config_site), lib/libc++.a, libc++abi.a,
#              libclang_rt.builtins.a, and BUILT-AGAINST: the LLVM release, the
#              headers' c-abi line (or "sdk") and this script's SHA-256; a
#              runtime built against anything else is built again
#   logs/      each step's output; runtime-errors.txt lists every compile
#              error (libc++'s C wrappers against the SDK's headers), for
#              personal-os
# and, shared by every root, under build-peos-sysroot/:
#   dl/        the llvm-project source tarball, checked against its SHA-256
#   src/       what of it the runtimes need (unpacked once)
# libc++ is never patched: what the SDK lacks fails here and is listed.
# Configuration: static only; no exceptions, RTTI, localization, wide
# characters, filesystem, random_device; threads on the pthread API
# (PEOS's libcompat); the monotonic clock; libc++abi without exceptions and
# without LLVM's unwinder; builtins for x86_64 only.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
NPROC="$(nproc 2>/dev/null || echo 4)"

ROOT="${PROJECT_ROOT}/build-peos-sysroot"
if [[ "${1:-}" == --root ]]; then
    [[ -n "${2:-}" ]] || { echo "usage: $0 [--root <dir>] <sdk or c-abi snapshot>" >&2; exit 2; }
    mkdir -p "$2"
    ROOT="$(cd "$2" && pwd)"
    shift 2
fi
SDK="${1:-}"
if [[ -z "$SDK" || ! -d "$SDK/include" || ! -d "$SDK/compat/include" ||
    ! (-f "$SDK/lib/user.layout" || -f "$SDK/c-abi") ]]; then
    echo "usage: $0 [--root <dir>] <headers>   (personal-os's build/esp/sdk, or src/plat/peos-c-abi)" >&2
    exit 2
fi
SDK="$(cd "$SDK" && pwd)"
if [[ -f "$SDK/c-abi" ]]; then
    "$SCRIPT_DIR/peos-c-abi.sh" check "$SDK" >/dev/null || exit 1
    AGAINST="$(head -1 "$SDK/c-abi")"
else
    AGAINST=sdk
fi

# The release that matches the host's clang (21.1.x: the same headers' ABI).
LLVM_VERSION=21.1.8
LLVM_TARBALL="llvm-project-${LLVM_VERSION}.src.tar.xz"
LLVM_URL="https://github.com/llvm/llvm-project/releases/download/llvmorg-${LLVM_VERSION}/${LLVM_TARBALL}"
# The release's own digest (GitHub's release asset record).
LLVM_SHA256=4633a23617fa31a3ea51242586ea7fb1da7140e426bd62fc164261fe036aa142

have="$(clang --version | sed -n 's/.*clang version \([0-9][0-9.]*\).*/\1/p' | head -1)"
if [[ "${have%%.*}" != "${LLVM_VERSION%%.*}" ]]; then
    echo "build-peos-runtime: the host's clang is $have; this script builds LLVM $LLVM_VERSION" >&2
    exit 1
fi

DL="${PROJECT_ROOT}/build-peos-sysroot/dl"
SRC="${PROJECT_ROOT}/build-peos-sysroot/src"
OUT="${ROOT}/runtime"
LOGS="${ROOT}/logs"
mkdir -p "$ROOT" "$LOGS"

# What this runtime is built against; one built against other headers, by
# another release or another version of this script is built again.
STAMP="LLVM ${LLVM_VERSION}; ${AGAINST}; $(sha256sum "${BASH_SOURCE[0]}" | cut -d' ' -f1)"
if [[ -f "$OUT/BUILT-AGAINST" && "$(cat "$OUT/BUILT-AGAINST")" != "$STAMP" ]]; then
    echo "build-peos-runtime: $OUT was built for $(cat "$OUT/BUILT-AGAINST"); building it again"
    rm -rf "$OUT"
fi

# ── The sources: fetched into an empty directory, checked, unpacked once ─────
if [[ ! -f "$DL/$LLVM_TARBALL" ]]; then
    rm -rf "$DL"
    mkdir -p "$DL"
    curl -fsSL -o "$DL/$LLVM_TARBALL.part" "$LLVM_URL"
    mv "$DL/$LLVM_TARBALL.part" "$DL/$LLVM_TARBALL"
fi
if ! echo "$LLVM_SHA256  $DL/$LLVM_TARBALL" | sha256sum -c --status; then
    echo "build-peos-runtime: $DL/$LLVM_TARBALL does not match its SHA-256; delete it to fetch again" >&2
    exit 1
fi
if [[ ! -f "$SRC/.complete-2" ]]; then
    rm -rf "$SRC"
    mkdir -p "$SRC"
    top="llvm-project-${LLVM_VERSION}.src"
    tar -xJf "$DL/$LLVM_TARBALL" -C "$SRC" --strip-components=1 --no-same-owner \
        "$top/cmake" "$top/llvm/cmake" "$top/llvm/utils/llvm-lit" "$top/runtimes" \
        "$top/libcxx" "$top/libcxxabi" "$top/libunwind" "$top/compiler-rt" "$top/third-party" "$top/libc"
    touch "$SRC/.complete-2"
fi

# ── Flags: those of src/plat/cmake/peos-core.cmake ──────────────────────────
TRIPLE=x86_64-unknown-none-elf
RESOURCE="$(clang -print-resource-dir)"
FLAGS="-nostdinc -fno-pic -fno-pie -ffunction-sections -fdata-sections -fstack-protector-strong"
FLAGS+=" -fcf-protection=return -ftls-model=local-exec -fno-plt -mcmodel=small"
FLAGS+=" -fno-asynchronous-unwind-tables -fno-unwind-tables"
# The C headers after libc++'s (as peos-core.cmake): libcompat's POSIX
# ones, libc's, then clang's own (the intrinsics; the SDK's stddef.h,
# stdint.h ... win).
CINC="-isystem ${SDK}/compat/include -isystem ${SDK}/include -isystem ${RESOURCE}/include"
COMMON=(
    -G Ninja
    -DCMAKE_BUILD_TYPE=MinSizeRel
    -DCMAKE_SYSTEM_NAME=Generic
    -DCMAKE_SYSTEM_PROCESSOR=x86_64
    -DCMAKE_C_COMPILER=clang
    -DCMAKE_CXX_COMPILER=clang++
    -DCMAKE_ASM_COMPILER=clang
    -DCMAKE_C_COMPILER_TARGET=$TRIPLE
    -DCMAKE_CXX_COMPILER_TARGET=$TRIPLE
    -DCMAKE_ASM_COMPILER_TARGET=$TRIPLE
    -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY
    -DCMAKE_AR="$(command -v llvm-ar || command -v llvm-ar-21 || command -v ar)"
    -DCMAKE_RANLIB="$(command -v llvm-ranlib || command -v llvm-ranlib-21 || command -v ranlib)"
    # libc++ and libc++abi always define their shared targets (left out of
    # the build); on Generic, which has no shared libraries, CMake makes them
    # static ones of the same file name, which Ninja refuses. Said to have
    # them, CMake names them apart.
    -DCMAKE_PROJECT_INCLUDE="${ROOT}/shared-libs-named.cmake"
)
echo 'set_property(GLOBAL PROPERTY TARGET_SUPPORTS_SHARED_LIBS TRUE)' >"${ROOT}/shared-libs-named.cmake"

# Every error line of a log, for the list that goes to personal-os.
collect_errors() {
    grep -E "error:|undefined|FAILED:" "$1" | sed "s|${SDK}/|<sdk>/|g; s|${SRC}/|<llvm>/|g" | sort -u
}

status=0

# ── compiler-rt builtins ─────────────────────────────────────────────────────
BUILTINS="${ROOT}/build-builtins"
if [[ ! -f "$OUT/lib/libclang_rt.builtins.a" ]]; then
    rm -rf "$BUILTINS"
    # Through the runtimes build: alone, compiler-rt looks for an installed
    # LLVM's CMake package and finds the host's.
    cmake -S "$SRC/runtimes" -B "$BUILTINS" "${COMMON[@]}" \
        -DLLVM_ENABLE_RUNTIMES=compiler-rt \
        -DLLVM_INCLUDE_TESTS=OFF \
        -DCMAKE_C_FLAGS="$FLAGS $CINC" \
        -DCMAKE_CXX_FLAGS="$FLAGS $CINC" \
        -DCMAKE_ASM_FLAGS="$FLAGS $CINC" \
        -DCOMPILER_RT_BUILD_BUILTINS=ON \
        -DCOMPILER_RT_BUILD_CRT=OFF \
        -DCOMPILER_RT_BUILD_SANITIZERS=OFF \
        -DCOMPILER_RT_BUILD_XRAY=OFF \
        -DCOMPILER_RT_BUILD_LIBFUZZER=OFF \
        -DCOMPILER_RT_BUILD_PROFILE=OFF \
        -DCOMPILER_RT_BUILD_MEMPROF=OFF \
        -DCOMPILER_RT_BUILD_ORC=OFF \
        -DCOMPILER_RT_BUILD_CTX_PROFILE=OFF \
        -DCOMPILER_RT_BUILD_GWP_ASAN=OFF \
        -DCOMPILER_RT_INCLUDE_TESTS=OFF \
        -DCOMPILER_RT_BAREMETAL_BUILD=ON \
        -DCOMPILER_RT_DEFAULT_TARGET_ONLY=ON \
        -DCOMPILER_RT_BUILTINS_HIDE_SYMBOLS=OFF \
        -DCOMPILER_RT_EXCLUDE_ATOMIC_BUILTIN=OFF \
        -DCMAKE_INSTALL_PREFIX="$BUILTINS/install" \
        >"$LOGS/builtins-configure.log" 2>&1 || { echo "builtins: configure failed (logs/builtins-configure.log)"; status=1; }
    if [[ $status -eq 0 ]]; then
        if ninja -C "$BUILTINS" -k 0 >"$LOGS/builtins-build.log" 2>&1; then
            mkdir -p "$OUT/lib"
            cp "$(find "$BUILTINS" -name 'libclang_rt.builtins*.a' | head -1)" "$OUT/lib/libclang_rt.builtins.a"
        else
            echo "builtins: build failed (logs/builtins-build.log)"
            status=1
        fi
    fi
fi

# ── libc++ and libc++abi ─────────────────────────────────────────────────────
RUNTIMES="${ROOT}/build-runtimes"
if [[ ! -f "$OUT/lib/libc++.a" || ! -f "$OUT/lib/libc++abi.a" ]]; then
    rm -rf "$RUNTIMES"
    cmake -S "$SRC/runtimes" -B "$RUNTIMES" "${COMMON[@]}" \
        -DLLVM_ENABLE_RUNTIMES="libcxx;libcxxabi" \
        -DUNIX=ON `# libc++abi builds __cxa_thread_atexit (thread_local destructors) only on UNIX: Generic is not` \
        -DCMAKE_C_FLAGS="$FLAGS $CINC" \
        -DCMAKE_CXX_FLAGS="$FLAGS -nostdinc++ $CINC -ferror-limit=0 -D_LIBCPP_HAS_CLOCK_GETTIME" `# chrono.cpp: clock_gettime(CLOCK_MONOTONIC) is libcompat's; PEOS defines no _POSIX_TIMERS (it would claim timer_create)` \
        -DCMAKE_INSTALL_PREFIX="$OUT" \
        -DLLVM_INCLUDE_TESTS=OFF \
        -DLLVM_INCLUDE_DOCS=OFF \
        -DLIBCXX_INCLUDE_TESTS=OFF \
        -DLIBCXX_INCLUDE_BENCHMARKS=OFF \
        -DLIBCXXABI_INCLUDE_TESTS=OFF \
        -DLIBCXX_ENABLE_SHARED=OFF \
        -DLIBCXX_ENABLE_STATIC=ON \
        -DLIBCXX_ENABLE_EXCEPTIONS=OFF \
        -DLIBCXX_ENABLE_RTTI=OFF \
        -DLIBCXX_ENABLE_LOCALIZATION=OFF \
        -DLIBCXX_ENABLE_WIDE_CHARACTERS=OFF \
        -DLIBCXX_ENABLE_FILESYSTEM=OFF \
        -DLIBCXX_ENABLE_RANDOM_DEVICE=OFF \
        -DLIBCXX_ENABLE_THREADS=ON \
        -DLIBCXX_HAS_PTHREAD_API=ON \
        -DLIBCXX_ENABLE_MONOTONIC_CLOCK=ON \
        -DLIBCXX_ENABLE_TIME_ZONE_DATABASE=OFF \
        -DLIBCXX_ENABLE_UNICODE=ON \
        -DLIBCXX_HAS_MUSL_LIBC=OFF \
        -DLIBCXX_ENABLE_STATIC_ABI_LIBRARY=OFF \
        -DLIBCXX_CXX_ABI=libcxxabi \
        -DLIBCXX_USE_COMPILER_RT=ON \
        -DLIBCXX_HARDENING_MODE=none \
        -DLIBCXXABI_ENABLE_SHARED=OFF \
        -DLIBCXXABI_ENABLE_STATIC=ON \
        -DLIBCXXABI_ENABLE_EXCEPTIONS=OFF \
        -DLIBCXXABI_ENABLE_THREADS=ON \
        -DLIBCXXABI_HAS_PTHREAD_API=ON \
        -DLIBCXXABI_HAS_CXA_THREAD_ATEXIT_IMPL=OFF `# the checks only compile: PEOS has no such function` \
        -DLIBCXXABI_USE_LLVM_UNWINDER=OFF \
        -DLIBCXXABI_USE_COMPILER_RT=ON \
        -DLIBCXXABI_ENABLE_STATIC_UNWINDER=OFF \
        -DLIBCXXABI_BAREMETAL=OFF \
        >"$LOGS/runtimes-configure.log" 2>&1 || { echo "runtimes: configure failed (logs/runtimes-configure.log)"; status=1; }
    if [[ -f "$RUNTIMES/build.ninja" ]]; then
        # The headers whatever the libraries do: msga's core compiles against
        # them, so its own errors show up too.
        ninja -C "$RUNTIMES" install-cxx-headers install-cxxabi-headers \
            >"$LOGS/runtimes-install.log" 2>&1 || true
        # -k 0: every error, not the first.
        if ninja -C "$RUNTIMES" -k 0 cxx_static cxxabi_static >"$LOGS/runtimes-build.log" 2>&1; then
            mkdir -p "$OUT/lib"
            cp "$RUNTIMES/lib/libc++.a" "$RUNTIMES/lib/libc++abi.a" "$OUT/lib/"
        else
            echo "runtimes: build failed (logs/runtimes-build.log)"
            status=1
        fi
    fi
fi

{
    echo "# Compile errors building msga's C++ runtime (LLVM $LLVM_VERSION) against $SDK"
    for log in "$LOGS"/builtins-build.log "$LOGS"/runtimes-build.log; do
        if [[ -f "$log" ]]; then collect_errors "$log" || true; fi
    done
} >"$LOGS/runtime-errors.txt"
if [[ $status -eq 0 ]]; then echo "$STAMP" >"$OUT/BUILT-AGAINST"; fi
echo "C++ runtime: $OUT ($(grep -vc '^#' "$LOGS/runtime-errors.txt" || true) error lines in logs/runtime-errors.txt)"
exit $status
