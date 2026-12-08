#!/usr/bin/env bash
# The Multibackend build (Slack + Claude Code + Mattermost) with release flags
# for this host → build-release-multi/msga (macOS: build-release-multi/msga.app),
# plus the size report. The same as scripts/release.sh --multi.
#
# The shipped Multibackend artifacts come from the release scripts with
# --multi, into dist/ as "-multi" assets:
#   scripts/release-linux-static.sh --multi   dist/msga-linux-x86_64-multi
#   scripts/release-windows.sh --multi        dist/msga-windows-x86_64-multi.exe
#   scripts/release-mac.sh --multi            dist/msga-macos-arm64-multi.dmg (Apple Silicon only)
#   scripts/publish-release.sh --only multi   uploads them
set -euo pipefail
exec "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/release.sh" --multi "$@"
