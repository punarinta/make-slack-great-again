#!/usr/bin/env bash
# Opens (or brings up to date) the PR that lists com.nisdos.msga on FlatPark:
# github.com/flatpark/flatpark, from the token owner's fork, branch
# add/com.nisdos.msga, one commit: the staged registry directory, marked
# developer-approved, with its row in docs/reference/upstream-approvals.md
# citing the PR itself (FlatPark's evidence when the developer submits).
# Re-running it on a later release re-pins the open PR. Once the app is
# listed, FlatPark updates it by itself and this is no longer used.
#
# Usage: submit.sh <staged dir> <tag> <PR body file>
# Env:   TOKEN  a classic token of the developer's account with public_repo
#               (forks flatpark/flatpark, pushes to the fork, opens the PR)
set -euo pipefail

STAGED="$(cd "${1:?usage: submit.sh <staged dir> <tag> <body file>}" && pwd)"
TAG="${2:?tag}"
BODY="${3:?body file}"
: "${TOKEN:?TOKEN is not set}"
export GH_TOKEN="$TOKEN"

APP=com.nisdos.msga
UPSTREAM=flatpark/flatpark
BRANCH="add/$APP"
TITLE="feat(msga): add MSGA, a native Slack client ($APP)"

user="$(gh api user --jq .login)"
fork="$user/flatpark"

# The fork: made once, then kept.
if ! gh api "repos/$fork" >/dev/null 2>&1; then
    gh api -X POST "repos/$UPSTREAM/forks" >/dev/null
    for _ in $(seq 1 30); do
        gh api "repos/$fork" >/dev/null 2>&1 && break
        sleep 5
    done
fi

# The fork's main follows upstream's (the PR branch starts from it).
gh api -X POST "repos/$fork/merge-upstream" -f branch=main >/dev/null 2>&1 || true

# Full history (a shallow clone can't push to the fork), blobs on demand.
work="$(mktemp -d)/flatpark"
git clone -q --filter=blob:none "https://github.com/$UPSTREAM.git" "$work"
git -C "$work" remote add fork "https://x-access-token:${TOKEN}@github.com/$fork.git"

# Commits the package on a fresh branch from upstream's main; with a PR URL,
# also the developer approval that cites it.
commit() {
    local pr_url="${1:-}"
    git -C "$work" checkout -q -B "$BRANCH" origin/HEAD
    rm -rf "$work/registry/$APP"
    cp -r "$STAGED" "$work/registry/$APP"
    if [[ -n "$pr_url" ]]; then
        local n="${pr_url##*/}"
        sed -i -E 's/^(catalog:)$/\1\n  upstream_approved: true/' "$work/registry/$APP/flatpark.yml"
        grep -q 'upstream_approved: true' "$work/registry/$APP/flatpark.yml" ||
            { echo "error: could not mark $APP developer-approved" >&2; exit 1; }
        # The new row goes after the last row of the Approved table.
        local doc="$work/docs/reference/upstream-approvals.md"
        local row="| MSGA | \`$APP\` | Submitted by its developer in [flatpark#$n]($pr_url) | $(date -u +%F) |"
        awk -v row="$row" '
            /^## Approved/ { inside = 1 }
            inside && /^\|/ { last = NR }
            inside && /^## / && !/^## Approved/ { inside = 0 }
            { lines[NR] = $0 }
            END { for (i = 1; i <= NR; i++) { print lines[i]; if (i == last) print row } }
        ' "$doc" >"$doc.new" && mv "$doc.new" "$doc"
        grep -qF "$row" "$doc" || { echo "error: no approval row added to $doc" >&2; exit 1; }
    fi
    git -C "$work" add -A "registry/$APP" docs/reference/upstream-approvals.md
    git -C "$work" commit -q -m "$TITLE" \
        -m "MSGA's Linux release build ($TAG), unmodified, as extra-data. Submitted by the MSGA developer from MSGA's release workflow."
    git -C "$work" push -q --force fork "$BRANCH"
}

pr_url="$(gh pr list -R "$UPSTREAM" --head "$BRANCH" --author "$user" --state open \
    --json url --jq '.[0].url // ""')"
if [[ -z "$pr_url" ]]; then
    commit
    pr_url="$(gh pr create -R "$UPSTREAM" --head "$user:$BRANCH" --base main \
        --title "$TITLE" --body-file "$BODY")"
    echo "opened $pr_url"
else
    gh pr edit "$pr_url" -R "$UPSTREAM" --body-file "$BODY" >/dev/null
    echo "updating $pr_url"
fi
commit "$pr_url"
echo "PR: $pr_url ($TAG)"
[[ -z "${GITHUB_STEP_SUMMARY:-}" ]] || echo "FlatPark PR: $pr_url ($TAG)" >>"$GITHUB_STEP_SUMMARY"
