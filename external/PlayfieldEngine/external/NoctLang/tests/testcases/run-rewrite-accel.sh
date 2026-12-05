#!/bin/sh

set -eu

root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
build_dir=${1:-build-accel-common}

case "$build_dir" in
/*)
	;;
*)
	build_dir=$root/$build_dir
	;;
esac

cc=${CC:-cc}
case_dir=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
tmp_root=${TMPDIR:-"$build_dir/test-tmp"}
mkdir -p "$tmp_root"
work=$(mktemp -d "$tmp_root/accel-rewrite.XXXXXX")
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
"$cc" $cppflags -I"$root/include" -I"$root/src/accel" \
	-I"$root/src/core" -I"$root/src/optimizer" -I"$case_dir" \
	"$case_dir/accel-rewrite-test.c" "$case_dir/accel_test_backend.c" \
	"$build_dir/libnoctapi.a" "$build_dir/libnoct.a" $system_libs \
	-o "$work/noct-test-accel-rewrite"
"$work/noct-test-accel-rewrite" "$root/tests/testcases/accel-rewrite"
