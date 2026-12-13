#!/bin/sh
# The "linker" of the core-only PEOS build (src/plat/cmake/peos-core.cmake):
# nothing is linked outside the OS, so it writes down what would have been:
# the objects, then each archive once, in the order of the link line, one
# path a line (relative to the build directory, as CMake gives them) into
# <out>. scripts/make-peos-prebuilt.sh merges the archives from that list.
#   peos-core-link.sh -o <out> <args>...
# Of <args>, *.o and *.a are kept; flags (-Wl,..., -f..., -l...) are dropped.
set -eu
out=
objects=
archives=
while [ $# -gt 0 ]; do
    case "$1" in
        -o) out=$2; shift 2 ;;
        *.o | *.obj) objects="$objects
$1"; shift ;;
        *.a) archives="$archives
$1"; shift ;;
        *) shift ;;
    esac
done
[ -n "$out" ] || { echo "peos-core-link.sh: -o is needed" >&2; exit 2; }
{
    printf '%s\n' "$objects" | sed '/^$/d'
    printf '%s\n' "$archives" | sed '/^$/d' | awk '!seen[$0]++'
} >"$out.tmp"
mv "$out.tmp" "$out"
