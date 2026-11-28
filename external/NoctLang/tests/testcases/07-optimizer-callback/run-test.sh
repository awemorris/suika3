#!/bin/sh

set -eu

suite_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$suite_dir/../../.." && pwd)
build_dir=${1:-build-static}
case "$build_dir" in
/*) ;;
*) build_dir="$root/$build_dir" ;;
esac

cc=${CC:-cc}
tmp_root=${TMPDIR:-"$build_dir/test-tmp"}
mkdir -p "$tmp_root"
work=$(mktemp -d "$tmp_root/optimizer-callback.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM

cppflags=
if [ -f "$build_dir/CMakeCache.txt" ] &&
   grep -q '^NOCT_ENABLE_MULTITHREAD:BOOL=ON$' "$build_dir/CMakeCache.txt"; then
    cppflags=-DNOCT_USE_MULTITHREAD
fi
system_libs="-lm -lpthread -ldl"
case "$(uname -s)" in
Darwin) system_libs="-lm -lpthread" ;;
esac

# shellcheck disable=SC2086
"$cc" $cppflags -I"$root/include" -I"$root/src/core" -I"$root/src/optimizer" \
    "$suite_dir/optimizer-callback-test.c" \
    "$build_dir/libnoctapi.a" "$build_dir/libnoct.a" $system_libs \
    -o "$work/noct-test-optimizer-callback"
"$work/noct-test-optimizer-callback"
