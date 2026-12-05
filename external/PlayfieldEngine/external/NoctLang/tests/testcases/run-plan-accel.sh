#!/bin/sh

set -eu

case_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$case_dir/../.." && pwd)
build_arg=${1:-build-accel-common}

case "$build_arg" in
/*)
	build_dir=$build_arg
	;;
*)
	build_dir=$root/$build_arg
	;;
esac

cc=${CC:-cc}
tmp_root=${TMPDIR:-"$build_dir/test-tmp"}
mkdir -p "$tmp_root"
work=$(mktemp -d "$tmp_root/accel-plan.XXXXXX")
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
	-I"$root/src/core" -I"$root/src/optimizer" \
	"$case_dir/accel-plan-test.c" \
	"$build_dir/libnoctapi.a" "$build_dir/libnoct.a" $system_libs \
	-o "$work/noct-test-accel-plan"
"$work/noct-test-accel-plan" "$root/tests/testcases/accel-plan"
