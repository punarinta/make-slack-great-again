#!/usr/bin/env bash
# Installs com.nisdos.msga from a FlatPark build's repository (as a user
# would, extra-data download and apply_extra included) and starts it in its
# sandbox on a virtual X display. Passes when the window comes up as the
# Flatpak app (WM_CLASS com.nisdos.msga) and msga wrote no launcher entry of
# its own; leaves a screenshot. For the release workflow (flatpark.yml).
#
# Usage: smoke.sh <repo dir> <screenshot.png>
# Needs: flatpak, Xvfb, xwininfo, import (ImageMagick), dbus-run-session.
set -euo pipefail

REPO="$(cd "${1:?usage: smoke.sh <repo dir> <screenshot.png>}" && pwd)"
SHOT="${2:?usage: smoke.sh <repo dir> <screenshot.png>}"
APP=com.nisdos.msga

# A CI container has no login session: flatpak run keeps its instances here.
if [[ -z "${XDG_RUNTIME_DIR:-}" ]]; then
    export XDG_RUNTIME_DIR="/tmp/xdg-runtime-$(id -u)"
    mkdir -p -m 700 "$XDG_RUNTIME_DIR"
fi

flatpak --user remote-add --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
flatpak --user remote-add --if-not-exists --no-gpg-verify msga-smoke "$REPO"
flatpak --user install -y --noninteractive msga-smoke "$APP//stable"
flatpak --user info "$APP//stable" | head -n 8
extra="$(flatpak --user info --show-location "$APP//stable")/files/extra/msga"
[[ -x "$extra" ]] || { echo "error: apply_extra left no $extra" >&2; exit 1; }

export DISPLAY=:91
unset WAYLAND_DISPLAY
Xvfb "$DISPLAY" -nocursor -screen 0 1400x900x24 >/dev/null 2>&1 &
xvfb=$!
trap 'flatpak kill "$APP" 2>/dev/null || true; kill "$xvfb" 2>/dev/null || true' EXIT
sleep 2

log="$(mktemp)"
timeout 40 flatpak --user run "$APP//stable" >"$log" 2>&1 &
cls=""
for _ in $(seq 1 30); do
    sleep 1
    cls="$(xwininfo -root -tree 2>/dev/null | grep -o '("com.nisdos.msga" "MSGA")' || true)"
    [[ -n "$cls" ]] && break
done
sleep 3 # let it paint
import -window root "$SHOT" || true
echo "--- msga output"; cat "$log"; echo "---"

[[ -n "$cls" ]] || { echo "error: no window with WM_CLASS com.nisdos.msga" >&2; xwininfo -root -tree || true; exit 1; }
if grep -q 'installed .*\.desktop' "$log" || [[ -e "$HOME/.var/app/$APP/data/applications/msga.desktop" ]]; then
    echo "error: msga wrote its own launcher entry inside the sandbox" >&2
    exit 1
fi
echo "smoke: ok (window $cls)"
