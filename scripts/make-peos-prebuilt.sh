#!/usr/bin/env bash
# msga's C++ core for PEOS (personal-os), compiled outside the OS: the
# prebuilt/ folder of the package peos-research/msga (its CONTRACT.md 3),
# which the OS links with the port it compiles itself. The release CI runs
# this (.github/workflows/release.yml, job peos); so can anyone, on Linux
# with clang 21 (the C++ runtime's LLVM major), llvm-ar, CMake and Ninja.
#
#   scripts/make-peos-prebuilt.sh [--build <dir>] <out>
#     <out>:    the prebuilt/ folder to write: made, or replaced whole when it
#               holds nothing but a prebuilt/'s files
#     --build:  the build directory (default build-peos-core/, kept: a second
#               run is incremental)
#   MSGA_COMMIT     BUILDINFO's msga-commit (default: git rev-parse HEAD,
#                   "-dirty" when the tree has changes)
#   MSGA_BUILD_RUN  BUILDINFO's run (default: "local: scripts/make-peos-prebuilt.sh")
#
# Steps: the C library ABI snapshot checked (scripts/peos-c-abi.sh); the C++
# runtime built against it (scripts/build-peos-runtime.sh, into
# build-peos-core-sysroot/, built once); the core-only build
# (src/plat/cmake/peos-core.cmake, MSGA_PORT_IMPL=none, MinSizeRel), whose
# msga "link" lists main.cpp's object and the libraries the executable links;
# those merged into one archive (llvm-ar -M), checked member for member;
# version, c-abi, BUILDINFO; then the symbol audit (scripts/port-symbol-audit.sh
# against scripts/port-allow-peos.txt). Nothing of PEOS's SDK is read.
set -euo pipefail
export LC_ALL=C

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
NPROC="$(nproc 2>/dev/null || echo 4)"
SNAPSHOT="${PROJECT_ROOT}/src/plat/peos-c-abi"
SYSROOT="${PROJECT_ROOT}/build-peos-core-sysroot"
RUNTIME="${SYSROOT}/runtime"

BUILD_DIR="${PROJECT_ROOT}/build-peos-core"
while [[ $# -gt 0 ]]; do
    case "$1" in
        --build) BUILD_DIR="$2"; shift 2 ;;
        -*) echo "make-peos-prebuilt: unknown option $1" >&2; exit 2 ;;
        *) break ;;
    esac
done
if [[ $# -ne 1 ]]; then
    echo "usage: $0 [--build <dir>] <out>" >&2
    exit 2
fi
OUT="$1"
mkdir -p "$BUILD_DIR"
BUILD_DIR="$(cd "$BUILD_DIR" && pwd)"

# The files a prebuilt/ holds (CONTRACT.md 3); <out> is replaced whole only
# when it holds nothing else.
KNOWN="msga-main.o libmsga-core.a libc++.a libc++abi.a libclang_rt.builtins.a version c-abi BUILDINFO data"
if [[ -e "$OUT" ]]; then
    [[ -d "$OUT" ]] || { echo "make-peos-prebuilt: $OUT is not a folder" >&2; exit 2; }
    for f in "$OUT"/* "$OUT"/.[!.]*; do
        [[ -e "$f" ]] || continue
        if [[ " $KNOWN " != *" $(basename "$f") "* ]]; then
            echo "make-peos-prebuilt: $OUT holds $(basename "$f"), not a prebuilt/ file: not replacing it" >&2
            exit 2
        fi
    done
fi

# LLVM's tools, also where Debian's and apt.llvm.org's llvm-21 put them.
llvm_tool() {
    command -v "$1" || command -v "$1-21" || { [[ -x "/usr/lib/llvm-21/bin/$1" ]] && echo "/usr/lib/llvm-21/bin/$1"; } || true
}
AR="$(llvm_tool llvm-ar)"
[[ -n "$AR" ]] || { echo "make-peos-prebuilt: no llvm-ar" >&2; exit 2; }
NM="$(llvm_tool llvm-nm)"
NM="${NM:-nm}"
LLVM_VERSION="$(sed -n 's/^LLVM_VERSION=//p' "$SCRIPT_DIR/build-peos-runtime.sh")"
have="$(clang --version | sed -n 's/.*clang version \([0-9][0-9.]*\).*/\1/p' | head -1)"
if [[ "${have%%.*}" != "${LLVM_VERSION%%.*}" ]]; then
    echo "make-peos-prebuilt: clang is $have; the core is built with clang ${LLVM_VERSION%%.*} (the runtime's LLVM, $LLVM_VERSION)" >&2
    exit 2
fi

started=$(date +%s)
step() { echo "── make-peos-prebuilt: $* ($(($(date +%s) - started)) s)"; }

# ── The C library ABI snapshot ───────────────────────────────────────────────
step "the C library ABI snapshot"
"$SCRIPT_DIR/peos-c-abi.sh" check "$SNAPSHOT"
C_ABI="$(head -1 "$SNAPSHOT/c-abi")"

# ── The C++ runtime against it ───────────────────────────────────────────────
step "the C++ runtime (LLVM $LLVM_VERSION against $C_ABI)"
"$SCRIPT_DIR/build-peos-runtime.sh" --root "$SYSROOT" "$SNAPSHOT"
for f in libc++.a libc++abi.a libclang_rt.builtins.a; do
    [[ -f "$RUNTIME/lib/$f" ]] || { echo "make-peos-prebuilt: no $RUNTIME/lib/$f" >&2; exit 1; }
done

# ── The core: every library the executable links and main.cpp's object ─────
step "the core (build: $BUILD_DIR)"
cmake -S "$PROJECT_ROOT" -B "$BUILD_DIR" -G Ninja --log-level=WARNING \
    -DCMAKE_TOOLCHAIN_FILE="${PROJECT_ROOT}/src/plat/cmake/peos-core.cmake" \
    -DMSGA_PEOS_CABI="$SNAPSHOT" -DMSGA_PEOS_RUNTIME="$RUNTIME" \
    -DMSGA_PLATFORM=port -DMSGA_PORT_IMPL=none \
    -DCMAKE_BUILD_TYPE=MinSizeRel \
    -DMSGA_BUNDLED_FONT_LIBS=ON -DMSGA_SELF_UPDATE=OFF -DMSGA_INSTALL_LAUNCHER=OFF \
    -DMSGA_SIZE_MAP=OFF -DMSGA_LINK_STRIP=OFF -DMSGA_BUILD_TESTS=OFF -DMSGA_DEMO=OFF >/dev/null
cmake --build "$BUILD_DIR" --parallel "$NPROC" --target msga
LIST="$BUILD_DIR/msga" # the inputs of the link (scripts/peos-core-link.sh)

objects=()
archives=()
while IFS= read -r f; do
    [[ -n "$f" ]] || continue
    [[ "$f" == /* ]] || f="$BUILD_DIR/$f"
    case "$f" in
        *.a) archives+=("$f") ;;
        *) objects+=("$f") ;;
    esac
done <"$LIST"
if [[ ${#objects[@]} -ne 1 || "$(basename "${objects[0]}")" != main.cpp.o* ]]; then # .obj on Generic
    echo "make-peos-prebuilt: the executable's own objects are ${objects[*]:-none}, not main.cpp's alone" >&2
    exit 1
fi
for a in "${archives[@]}"; do
    case "$(basename "$a")" in
        libmsga_port_impl.a | *test* | libmsga_app_fake.a)
            echo "make-peos-prebuilt: the link names $a (the port, a test or the fake backend)" >&2
            exit 1 ;;
    esac
done

# ── prebuilt/ ────────────────────────────────────────────────────────────────
step "prebuilt/ (${#archives[@]} libraries merged)"
stage="$(mktemp -d "${BUILD_DIR}/prebuilt.XXXXXX")"
trap 'rm -rf "$stage"' EXIT
cp "${objects[0]}" "$stage/msga-main.o"
{
    echo "create $stage/libmsga-core.a"
    for a in "${archives[@]}"; do echo "addlib $a"; done
    echo "save"
    echo "end"
} >"$BUILD_DIR/libmsga-core.mri"
"$AR" -M <"$BUILD_DIR/libmsga-core.mri"
# Member for member: exactly the libraries' (no more, none lost, duplicate
# names kept).
for a in "${archives[@]}"; do "$AR" t "$a"; done | sort >"$BUILD_DIR/members-want.txt"
"$AR" t "$stage/libmsga-core.a" | sort >"$BUILD_DIR/members-have.txt"
if ! cmp -s "$BUILD_DIR/members-want.txt" "$BUILD_DIR/members-have.txt"; then
    echo "make-peos-prebuilt: the merged archive's members differ from the libraries':" >&2
    diff "$BUILD_DIR/members-want.txt" "$BUILD_DIR/members-have.txt" | head -20 >&2
    exit 1
fi
for f in libc++.a libc++abi.a libclang_rt.builtins.a; do cp "$RUNTIME/lib/$f" "$stage/$f"; done

version="$(sed -n 's/^set(MSGA_VERSION \([0-9][0-9]*\)).*/\1/p' "$PROJECT_ROOT/version.cmake")"
[[ -n "$version" ]] || { echo "make-peos-prebuilt: no MSGA_VERSION in version.cmake" >&2; exit 1; }
version="${version}.0.0" # as the manifest has it (src/port/peos/manifest.in)
echo "$version" >"$stage/version"
echo "$C_ABI" >"$stage/c-abi"
port_h="$PROJECT_ROOT/src/port/include/port/port.h"
abi_major="$(sed -n 's/^#define PORT_ABI_MAJOR \([0-9][0-9]*\).*/\1/p' "$port_h")"
abi_minor="$(sed -n 's/^#define PORT_ABI_MINOR \([0-9][0-9]*\).*/\1/p' "$port_h")"
commit="${MSGA_COMMIT:-}"
if [[ -z "$commit" ]]; then
    commit="$(git -C "$PROJECT_ROOT" rev-parse HEAD 2>/dev/null || echo unknown)"
    if [[ -n "$(git -C "$PROJECT_ROOT" status --porcelain --untracked-files=no 2>/dev/null)" ]]; then
        commit="${commit}-dirty"
    fi
fi
{
    echo "msga-commit $commit"
    echo "msga-version $version"
    echo "port-abi ${abi_major}.${abi_minor}"
    echo "clang $(clang --version | head -1)"
    echo "llvm $LLVM_VERSION"
    echo "c-abi $C_ABI"
    echo "built $(date -u +%FT%TZ)"
    echo "run ${MSGA_BUILD_RUN:-local: scripts/make-peos-prebuilt.sh}"
} >"$stage/BUILDINFO"

# ── The audit: what the core calls is the port's or the C library's ─────────
step "the symbol audit"
NM="$NM" "$SCRIPT_DIR/port-symbol-audit.sh" --target msga \
    --defined "$stage/libc++.a" --defined "$stage/libc++abi.a" --defined "$stage/libclang_rt.builtins.a" \
    "$BUILD_DIR" "$SCRIPT_DIR/port-allow-peos.txt"

rm -rf "$OUT"
mkdir -p "$(dirname "$OUT")"
mv "$stage" "$OUT"
chmod 755 "$OUT"
trap - EXIT
step "done"
echo "prebuilt/: $OUT"
(cd "$OUT" && ls -l --time-style=+ | awk 'NR > 1 { printf "  %10d  %s\n", $5, $NF }')
sed 's/^/  /' "$OUT/BUILDINFO"
