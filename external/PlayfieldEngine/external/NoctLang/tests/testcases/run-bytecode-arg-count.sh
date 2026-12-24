#!/bin/sh

# Checks that a call in bytecode with more than NOCT_ARG_MAX arguments is
# rejected as broken bytecode, by the interpreter and by the JIT, and that one
# with up to that many runs.  Each case runs in a new process.
#
#   run-bytecode-arg-count.sh BUILD_DIR
#
# For a 32-bit build, CC has to build for it too.  A build without the JIT
# checks the interpreter alone.

set -eu

case_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$case_dir/../.." && pwd)
build_dir=${1:-build-static}
case "$build_dir" in
/*) ;;
*) build_dir="$root/$build_dir" ;;
esac

cc=${CC:-cc}
flags=$build_dir/CMakeFiles/noct.dir/flags.make
defines=$(grep '^C_DEFINES' "$flags" | tr ' ' '\n' | grep '^-DNOCT_USE_')

# shellcheck disable=SC2086
$cc -O1 -g $defines -I"$root/include" -I"$root/include/noct" \
    -I"$root/src/core" -I"$root/src/optimizer" \
    "$case_dir/bytecode-arg-count-test.c" \
    "$build_dir/libnoctapi.a" "$build_dir/libnoct.a" \
    -lm -lpthread -ldl -lutil -o "$build_dir/bytecode-arg-count-test"

modes=interpreter
case " $(echo "$defines" | tr '\n' ' ') " in
*' -DNOCT_USE_JIT '*) modes='interpreter jit' ;;
*) echo 'Skipped: the JIT, which the build does not have.' ;;
esac

failed=0
for mode in $modes; do
    for kind in call thiscall; do
        for count in 0 31 32 33 40 255; do
            status=0
            timeout 60 "$build_dir/bytecode-arg-count-test" $kind $mode $count || status=$?
            if [ "$status" -ne 0 ]; then
                echo "$kind $mode $count: failed, exit status $status" >&2
                failed=$((failed + 1))
            fi
        done
    done
done

if [ "$failed" -ne 0 ]; then
    echo "$failed cases failed." >&2
    exit 1
fi
echo 'All tests passed.'
