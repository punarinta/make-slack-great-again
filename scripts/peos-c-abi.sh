#!/usr/bin/env bash
# The PEOS C library ABI snapshot (src/plat/peos-c-abi): the headers msga's
# C++ core is compiled against for PEOS, and nothing else of personal-os's
# SDK (personal-os docs/toolchain/OTHER-SOFTWARE.md 4; the package's
# CONTRACT.md 3). The SDK's lib/c-abi is a line `c-abi N`, then
# `SHA256  path` for each header, paths as in the SDK (include/stdio.h,
# compat/include/pthread.h ...); the snapshot is that file, as c-abi, and
# the files it lists, at those paths. Never edited by hand: refreshed from an
# SDK when personal-os raises N or changes a listed header.
#
#   scripts/peos-c-abi.sh check [dir]       every listed file is there with its sum, and
#                                           nothing else is (default dir: the snapshot)
#   scripts/peos-c-abi.sh refresh <sdk>     the snapshot again from an SDK (personal-os's
#                                           build/esp/sdk), then checked
#   scripts/peos-c-abi.sh line [dir]        the first line (`c-abi N`)
# Exit 0 when good, 1 when not (each problem named), 2 on a usage error.
set -euo pipefail
export LC_ALL=C

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SNAPSHOT="$(cd "${SCRIPT_DIR}/.." && pwd)/src/plat/peos-c-abi"

usage() {
    echo "usage: $0 check [dir] | refresh <sdk> | line [dir]" >&2
    exit 2
}

# The listed paths of a c-abi file, one a line.
listed() {
    awk 'NR > 1 && $1 !~ /^#/ && NF == 2 { print $2 }' "$1"
}

check() {
    local dir="$1" bad=0 f
    [[ -f "$dir/c-abi" ]] || { echo "peos-c-abi: no $dir/c-abi" >&2; return 1; }
    head -1 "$dir/c-abi" | grep -qE '^c-abi [0-9]+$' ||
        { echo "peos-c-abi: $dir/c-abi does not start with 'c-abi N'" >&2; return 1; }
    while IFS= read -r f; do
        case "$f" in
            /* | *..*) echo "peos-c-abi: $dir/c-abi lists $f, outside the snapshot" >&2; bad=1 ;;
        esac
    done < <(listed "$dir/c-abi")
    ((bad == 0)) || return 1
    # Every listed file with its sum.
    if ! (cd "$dir" && awk 'NR > 1 && $1 !~ /^#/ && NF == 2' c-abi | sha256sum -c --quiet --strict); then
        echo "peos-c-abi: $dir: a listed header is missing or differs (above)" >&2
        bad=1
    fi
    # Nothing beside them (the snapshot's own README aside).
    while IFS= read -r f; do
        f="${f#./}"
        [[ "$f" == c-abi || "$f" == README.md ]] && continue
        if ! listed "$dir/c-abi" | grep -qxF "$f"; then
            echo "peos-c-abi: $dir/$f is not listed in c-abi" >&2
            bad=1
        fi
    done < <(cd "$dir" && find . -type f | sort)
    ((bad == 0)) || return 1
    echo "peos-c-abi: $dir: $(head -1 "$dir/c-abi"), $(listed "$dir/c-abi" | wc -l) headers, sums good"
}

cmd="${1:-}"
case "$cmd" in
    check)
        [[ $# -le 2 ]] || usage
        check "${2:-$SNAPSHOT}"
        ;;
    line)
        [[ $# -le 2 ]] || usage
        dir="${2:-$SNAPSHOT}"
        [[ -f "$dir/c-abi" ]] || { echo "peos-c-abi: no $dir/c-abi" >&2; exit 1; }
        head -1 "$dir/c-abi"
        ;;
    refresh)
        [[ $# -eq 2 ]] || usage
        sdk="$2"
        [[ -f "$sdk/lib/c-abi" ]] ||
            { echo "peos-c-abi: no $sdk/lib/c-abi (an SDK from before the C library ABI?)" >&2; exit 1; }
        sdk="$(cd "$sdk" && pwd)"
        # The SDK's own files must match its list before they are copied.
        tmp="$(mktemp -d)"
        trap 'rm -rf "$tmp"' EXIT
        cp "$sdk/lib/c-abi" "$tmp/c-abi"
        while IFS= read -r f; do
            [[ -f "$sdk/$f" ]] || { echo "peos-c-abi: $sdk/c-abi lists $f, the SDK has no $sdk/$f" >&2; exit 1; }
            mkdir -p "$tmp/$(dirname "$f")"
            cp "$sdk/$f" "$tmp/$f"
        done < <(listed "$tmp/c-abi")
        [[ -f "$SNAPSHOT/README.md" ]] && cp "$SNAPSHOT/README.md" "$tmp/README.md"
        check "$tmp" >/dev/null || { echo "peos-c-abi: the SDK's headers do not match its lib/c-abi" >&2; exit 1; }
        old="$( [[ -f "$SNAPSHOT/c-abi" ]] && head -1 "$SNAPSHOT/c-abi" || echo none)"
        rm -rf "$SNAPSHOT"
        mkdir -p "$(dirname "$SNAPSHOT")"
        cp -r "$tmp" "$SNAPSHOT"
        chmod -R u+rwX,go+rX "$SNAPSHOT"
        echo "peos-c-abi: refreshed from $sdk (was: $old)"
        check "$SNAPSHOT"
        ;;
    *) usage ;;
esac
