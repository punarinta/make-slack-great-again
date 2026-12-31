#!/usr/bin/env bash
# Build msga as WebAssembly, to run in a browser: the app drawn on a canvas,
# with the demo workspace (it can't sign in to Slack from a browser yet).
# Linux and macOS; on Windows use WSL.
# Usage:
#   scripts/build-wasm.sh            # desktop and phone layouts → build-wasm/site/
#   scripts/build-wasm.sh --desktop  # one of them only
#   scripts/build-wasm.sh --mobile
#   scripts/build-wasm.sh --setup    # first download Emscripten into build-wasm/emsdk
#                                    #   (about 1.7 GB; not needed if emcc is on the PATH)
#   scripts/build-wasm.sh --serve    # after building, serve it on http://localhost:8080
# The options combine. The first run also downloads the fonts the page carries.
set -euo pipefail

EMSDK_VERSION=7.0.5 # what msga is built and tested with
NOTO=https://raw.githubusercontent.com/notofonts/notofonts.github.io/5b8d3fe826672e27798b74bb5216d58eb9cb554a/fonts
EMOJI=https://raw.githubusercontent.com/googlefonts/noto-emoji/v2026-09-24-unicode18_0/2D/fonts
FONTS=(
    "$NOTO/NotoSans/hinted/ttf/NotoSans-Regular.ttf 478c558ea716033cd60c03438f628dfa75694dcf6b5f6d505a2f05fd2b4f3823"
    "$NOTO/NotoSans/hinted/ttf/NotoSans-Bold.ttf 1df075a380fc7cb898acf64c1f7b3b4dd780de3caa860178bf929de35817a913"
    "$NOTO/NotoSansMono/hinted/ttf/NotoSansMono-Regular.ttf db4d43374dcaf3d613296f6305c98b6c6a6a479fafa0c59fc4b5f3d3fafbf7d0"
    "$EMOJI/NotoColorEmoji.ttf 15671215ab769fdc7162a045d56fd7d7e477c51b04e6b3c761d914d8fdd6cc44"
)

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="$ROOT/build-wasm"
SITE="$OUT/site"
JOBS="${JOBS:-$(nproc 2>/dev/null || sysctl -n hw.ncpu)}"

VARIANTS=()
SETUP=0
SERVE=0
for arg in "$@"; do
    case "$arg" in
        --desktop | --mobile) VARIANTS+=("${arg#--}") ;;
        --setup) SETUP=1 ;;
        --serve) SERVE=1 ;;
        *) echo "unknown argument: $arg" >&2; exit 2 ;;
    esac
done
[[ ${#VARIANTS[@]} -gt 0 ]] || VARIANTS=(desktop mobile)

for tool in cmake ninja python3 curl; do
    command -v "$tool" >/dev/null || {
        echo "$tool is missing: run scripts/configure-linux.sh (or configure-mac.sh), or install it" >&2
        exit 1
    }
done

# ── Emscripten ───────────────────────────────────────────────────────────────
if [[ "$SETUP" == 1 && ! -f "$OUT/emsdk/.msga-$EMSDK_VERSION" ]]; then
    command -v git >/dev/null || { echo "git is missing: --setup needs it" >&2; exit 1; }
    rm -rf "$OUT/emsdk"
    mkdir -p "$OUT"
    git clone -q --depth 1 -b "$EMSDK_VERSION" https://github.com/emscripten-core/emsdk.git "$OUT/emsdk"
    "$OUT/emsdk/emsdk" install "$EMSDK_VERSION"
    "$OUT/emsdk/emsdk" activate "$EMSDK_VERSION"
    touch "$OUT/emsdk/.msga-$EMSDK_VERSION"
fi
if [[ -f "$OUT/emsdk/.msga-$EMSDK_VERSION" ]]; then
    # shellcheck disable=SC1091
    source "$OUT/emsdk/emsdk_env.sh" >/dev/null 2>&1
fi
if ! command -v emcc >/dev/null; then
    echo "Emscripten (emcc) is missing. Either run:  scripts/build-wasm.sh --setup" >&2
    echo "(about 1.7 GB, kept inside build-wasm/), or put your own $EMSDK_VERSION on the PATH." >&2
    exit 1
fi
HAVE="$(emcc -dumpversion)"
[[ "$HAVE" == "$EMSDK_VERSION" ]] ||
    echo "note: msga is tested with Emscripten $EMSDK_VERSION, this is $HAVE" >&2

# ── Fonts: a page can't read the computer's own, so it carries these ─────────
sha256() { if command -v sha256sum >/dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1; }
mkdir -p "$OUT/fonts"
for f in "${FONTS[@]}"; do
    url="${f% *}" want="${f#* }"
    file="$OUT/fonts/${url##*/}"
    [[ -f "$file" && "$(sha256 "$file")" == "$want" ]] && continue
    echo "downloading ${url##*/}"
    curl -fL --retry 3 -sS -o "$file.part" "$url"
    [[ "$(sha256 "$file.part")" == "$want" ]] || {
        echo "${url##*/}: not the expected file (checksum differs), nothing built" >&2
        rm -f "$file.part"
        exit 1
    }
    mv "$file.part" "$file"
done

# ── The app ──────────────────────────────────────────────────────────────────
# Threads need shared memory; SIMD needs Safari 16.4, Chrome 91, Firefox 89.
FLAGS="-pthread -msimd128"
LINK="-pthread -sPROXY_TO_PTHREAD -sEXIT_RUNTIME=0 -sALLOW_MEMORY_GROWTH -sINITIAL_MEMORY=64MB"
LINK+=" -sMAXIMUM_MEMORY=512MB -sSTACK_SIZE=1MB -sDEFAULT_PTHREAD_STACK_SIZE=1MB"
LINK+=" -sPTHREAD_POOL_SIZE=12 -sENVIRONMENT=web,worker"
# On the page's own link only: CMake's compiler checks link too.
PAGE="-sEXPORTED_FUNCTIONS=_main,_web_push,_web_scale,_web_text_input,_web_text_after,_web_caret_x"
PAGE+=",_web_files,_web_times,_web_vsync,_web_http_done,_malloc,_free"
PAGE+=" -sEXPORTED_RUNTIME_METHODS=ENV,FS,HEAPU8,lengthBytesUTF8,stringToUTF8,addRunDependency,removeRunDependency"
PAGE+=" --shell-file '$ROOT/web/shell.html' --pre-js '$ROOT/web/net.js' --preload-file '$OUT/fonts@/usr/share/fonts'"
PAGE+=" --preload-file '$ROOT/demo/fixture.json@/demo/fixture.json'"
PAGE+=" --preload-file '$ROOT/demo/assets@/demo/assets'"

for v in "${VARIANTS[@]}"; do
    B="$OUT/$v"
    [[ "$v" == mobile ]] && MOBILE=ON || MOBILE=OFF
    echo "configuring $v"
    emcmake cmake -S "$ROOT" -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=MinSizeRel -DMSGA_MOBILE=$MOBILE \
        -DMSGA_PLATFORM=port -DMSGA_BUNDLED_FONT_LIBS=ON -DMSGA_SELF_UPDATE=OFF -DMSGA_DEMO=ON \
        -DMSGA_INSTALL_LAUNCHER=OFF -DMSGA_SIZE_MAP=OFF -DMSGA_LINK_STRIP=OFF -DMSGA_BUILD_TESTS=OFF \
        "-DCMAKE_C_FLAGS=$FLAGS" "-DCMAKE_CXX_FLAGS=$FLAGS" "-DCMAKE_EXE_LINKER_FLAGS=$LINK" >"$B.log" 2>&1 ||
        { cat "$B.log" >&2; exit 1; }
    ninja -C "$B" -j "$JOBS" msga
    # The page is msga's own link line once more, with the page's options.
    CMD="$(ninja -C "$B" -t commands msga | grep -- ' -o msga.js ' | tail -1 | sed 's/^: && //; s/ && :$//')"
    [[ -n "$CMD" ]] || { echo "$v: msga's link line wasn't found" >&2; exit 1; }
    rm -rf "${SITE:?}/$v"
    mkdir -p "$SITE/$v"
    (cd "$B" && eval "${CMD/ -o msga.js / $PAGE -o '$SITE/$v/index.html' }")
    # This computer's folder names have no place in a published page.
    python3 - "$ROOT" "$SITE/$v/index.js" <<'PY'
import sys

root, path = sys.argv[1:]
with open(path, encoding="utf-8") as f:
    js = f.read()
with open(path, "w", encoding="utf-8") as f:
    f.write(js.replace(root + "/", ""))
PY
done
cp "$ROOT/web/index.html" "$SITE/index.html"
du -sh "$SITE"/*/

if [[ "$SERVE" == 1 ]]; then
    exec python3 "$ROOT/web/serve.py" "$SITE"
fi
echo "Built into build-wasm/site. To open it: python3 web/serve.py"
echo "(Opening index.html as a file doesn't work: the page needs a server.)"
