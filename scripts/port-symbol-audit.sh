#!/usr/bin/env bash
# What msga's core asks of the system beside the port contract
# (docs/port-contract.md "The symbol audit"): every symbol msga's own objects
# and the core's archives leave undefined — less the port's (port_*), what
# the build itself defines and what --defined archives define (a C++ runtime
# built for the target) — must be on the allowlist, or the audit fails.
#
# Usage:
#   scripts/port-symbol-audit.sh [--target msga] [--defined <archive>]...
#                                <build-dir> <allowlist>
# The build directory is a Ninja one with MSGA_PLATFORM=port; its link of
# <target> names the objects and archives (the port implementation's archive,
# libmsga_port_impl.a, counts as defined, never as core). The allowlist has one
# symbol a line as nm prints it (mangled), or a shell pattern (`_ZNSt3__1*`);
# `#` starts a comment. NM picks nm (default: nm).
#   scripts/port-allow-iso.txt   ISO C, the C++ runtime ABI, compiler runtime
#                                (the Linux reference-port build; a ctest)
#   scripts/port-allow-peos.txt  PEOS's SDK exports (scripts/port-allow-peos.sh)
# Exit 0 when nothing is left over, 1 with the list (and who asks for each),
# 2 on a usage error.
set -euo pipefail
export LC_ALL=C

TARGET=msga
DEFINED=()
while [[ $# -gt 0 ]]; do
    case "$1" in
        --target) TARGET="$2"; shift 2 ;;
        --defined) DEFINED+=("$2"); shift 2 ;;
        --) shift; break ;;
        -*) echo "port-symbol-audit: unknown option $1" >&2; exit 2 ;;
        *) break ;;
    esac
done
if [[ $# -ne 2 ]]; then
    echo "usage: $0 [--target msga] [--defined <archive>]... <build-dir> <allowlist>" >&2
    exit 2
fi
BUILD="$(cd "$1" && pwd)"
ALLOW="$2"
NM="${NM:-nm}"
[[ -f "$BUILD/build.ninja" ]] || { echo "port-symbol-audit: no build.ninja in $BUILD" >&2; exit 2; }
[[ -f "$ALLOW" ]] || { echo "port-symbol-audit: no allowlist $ALLOW" >&2; exit 2; }

# The link's explicit inputs: "build <target>: <rule> <inputs> | <implicit> || <order-only>".
inputs="$(awk -v t="$TARGET" '
    $1 == "build" && $2 == t ":" {
        line = $0
        while (line ~ /\$$/) { sub(/\$$/, "", line); getline nxt; line = line nxt }
        sub(/^build [^:]*: [^ ]+ /, "", line)
        sub(/ \|\|.*/, "", line)
        gsub(/ \| /, " ", line)
        print line
        exit
    }' "$BUILD/build.ninja")"
[[ -n "$inputs" ]] || { echo "port-symbol-audit: no link of $TARGET in $BUILD/build.ninja" >&2; exit 2; }

core=()
impl=()
for f in $inputs; do
    case "$f" in
        *.o | *.obj | *.a) ;;
        *) continue ;;
    esac
    [[ "$f" == /* ]] || f="$BUILD/$f"
    if [[ "$(basename "$f")" == libmsga_port_impl.a ]]; then
        impl+=("$f")
    else
        core+=("$f")
    fi
done
mapfile -t core < <(printf '%s\n' "${core[@]}" | sort -u)

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

# Defined anywhere in the link (weak and common included) or by --defined.
"$NM" -g --defined-only "${core[@]}" "${impl[@]}" "${DEFINED[@]}" 2>/dev/null |
    awk 'NF >= 3 { print $3 }' | sort -u >"$tmp/defined"
# Undefined in the core, as "<symbol> <object>".
for f in "${core[@]}"; do
    "$NM" -A -g --undefined-only "$f" 2>/dev/null |
        awk -v a="${f#"$BUILD"/}" '{ o = $1; sub(/:$/, "", o); n = split(o, p, ":"); print $NF, (n > 1 ? a "(" p[n] ")" : a) }'
done | sort -u >"$tmp/refs"
awk '{ print $1 }' "$tmp/refs" | grep -v '^port_' | sort -u >"$tmp/undefined" || true
comm -23 "$tmp/undefined" "$tmp/defined" >"$tmp/missing"

# The allowlist: exact names for comm, patterns tried one by one.
sed -e 's/#.*//' -e 's/[[:space:]]*$//' -e 's/^[[:space:]]*//' "$ALLOW" | grep -v '^$' >"$tmp/allow" || true
grep -v '[][*?]' "$tmp/allow" | sort -u >"$tmp/exact" || true
mapfile -t patterns < <(grep '[][*?]' "$tmp/allow" || true)
comm -23 "$tmp/missing" "$tmp/exact" >"$tmp/left"

bad=()
while IFS= read -r sym; do
    ok=0
    for p in "${patterns[@]}"; do
        # shellcheck disable=SC2053 # a pattern on purpose
        if [[ "$sym" == $p ]]; then
            ok=1
            break
        fi
    done
    ((ok)) || bad+=("$sym")
done <"$tmp/left"

total=$(wc -l <"$tmp/missing")
if [[ ${#bad[@]} -eq 0 ]]; then
    echo "port-symbol-audit: $TARGET in $BUILD: ${#core[@]} objects and archives, $total system symbols, all on $(basename "$ALLOW")"
    exit 0
fi
echo "port-symbol-audit: $TARGET in $BUILD: ${#bad[@]} of $total system symbols not on $(basename "$ALLOW"):"
for sym in "${bad[@]}"; do
    demangled="$(printf '%s\n' "$sym" | c++filt 2>/dev/null || printf '%s\n' "$sym")"
    if [[ "$demangled" != "$sym" ]]; then
        echo "  $sym  ($demangled)"
    else
        echo "  $sym"
    fi
    awk -v s="$sym" '$1 == s { print "      " $2 }' "$tmp/refs" | head -5
done
exit 1
