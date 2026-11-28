#!/usr/bin/env bash
# The FlatPark package (flatpark.org) for com.nisdos.msga, laid out as its
# registry directory: registry/com.nisdos.msga/ in a checkout of
# github.com/flatpark/flatpark.
#
# FlatPark repackages the official release binary unmodified (extra-data:
# msga-linux-x86_64, fetched on the user's machine at install time), so
# nothing here builds msga. The desktop entry and the icon are the Flatpak's
# own (packaging/flatpak, gfx/).
#
# Usage:
#   stage.sh <dir>                  stage the package into <dir>
#   stage.sh <dir> <binary>         …and run apply_extra.sh on <binary> the way
#                                   an install does
#   stage.sh --pin <tag> <dir>      …pinned to release <tag>'s msga-linux-x86_64
#                                   (URL, sha256 and size from the GitHub API),
#                                   with that release in the metainfo
# Env: GITHUB_TOKEN (optional, for --pin: the API's rate limit)
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${HERE}/../.." && pwd)"
REPO=punarinta/make-slack-great-again
ASSET=msga-linux-x86_64

PIN=""
if [[ "${1:-}" == --pin ]]; then
    PIN="${2:?--pin needs a release tag}"
    shift 2
fi
OUT="${1:?usage: stage.sh [--pin <tag>] <dir> [<msga-linux-x86_64>]}"
BIN="${2:-}"

mkdir -p "$OUT"
cp "$HERE"/{flatpark.yml,com.nisdos.msga.yml,com.nisdos.msga.metainfo.xml} "$OUT/"
install -m755 "$HERE"/{apply_extra.sh,msga-wrapper,resolve-update.sh} "$OUT/"
cp "$ROOT/packaging/flatpak/com.nisdos.msga.desktop" "$OUT/"
cp "$ROOT/gfx/icon_256.png" "$OUT/com.nisdos.msga.png"

# Every file the manifest installs is there.
for f in $(sed -n 's/^ *path: //p' "$OUT/com.nisdos.msga.yml"); do
    [[ -f "$OUT/$f" ]] || { echo "error: the manifest names $f, not staged" >&2; exit 1; }
done

if [[ -n "$PIN" ]]; then
    rel="$(curl -fsSL ${GITHUB_TOKEN:+-H "Authorization: Bearer $GITHUB_TOKEN"} \
        "https://api.github.com/repos/$REPO/releases/tags/$PIN")"
    url="$(jq -r --arg a "$ASSET" '.assets[] | select(.name == $a) | .browser_download_url' <<<"$rel")"
    sha="$(jq -r --arg a "$ASSET" '.assets[] | select(.name == $a) | .digest // "" | ltrimstr("sha256:")' <<<"$rel")"
    size="$(jq -r --arg a "$ASSET" '.assets[] | select(.name == $a) | .size' <<<"$rel")"
    date="$(jq -r '.published_at // .created_at' <<<"$rel" | cut -c1-10)"
    [[ -n "$url" && "$sha" =~ ^[0-9a-f]{64}$ && "$size" =~ ^[0-9]+$ ]] ||
        { echo "error: release $PIN has no $ASSET with a sha256 digest" >&2; exit 1; }
    m="$OUT/com.nisdos.msga.yml"
    sed -i -E -e "s|^( *url: ).*/${ASSET}\$|\1${url}|" \
        -e "s|^( *sha256: ).*|\1${sha}|" -e "s|^( *size: ).*|\1${size}|" "$m"
    grep -q "url: ${url}\$" "$m" && grep -q "sha256: ${sha}\$" "$m" && grep -q "size: ${size}\$" "$m" ||
        { echo "error: the managed extra-data block in $m was not rewritten" >&2; exit 1; }
    # The version FlatPark compares against: the metainfo's newest release.
    sed -i -E "s|<release version=\"[^\"]*\" date=\"[^\"]*\"/>|<release version=\"${PIN}\" date=\"${date}\"/>|" \
        "$OUT/com.nisdos.msga.metainfo.xml"
    grep -q "<release version=\"${PIN}\"" "$OUT/com.nisdos.msga.metainfo.xml" ||
        { echo "error: no <release> written to the metainfo" >&2; exit 1; }
    echo "pinned: $PIN ($url, $size bytes)"
fi

if [[ -n "$BIN" ]]; then
    extra="$(mktemp -d)"
    trap 'rm -rf "$extra"' EXIT
    cp "$BIN" "$extra/$ASSET"
    EXTRA_ROOT="$extra" sh "$OUT/apply_extra.sh"
    [[ -x "$extra/msga" && ! -e "$extra/$ASSET" ]] ||
        { echo "error: apply_extra.sh left no /app/extra/msga" >&2; exit 1; }
    # Static: nothing for the runtime's loader to resolve.
    if command -v file >/dev/null 2>&1 && ! file -L "$extra/msga" | grep -q 'static'; then
        echo "error: $BIN is not a static executable" >&2
        exit 1
    fi
    echo "apply_extra.sh: ok"
fi
echo "staged: $OUT"
