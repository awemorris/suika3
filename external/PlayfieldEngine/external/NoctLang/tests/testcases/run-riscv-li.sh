#!/bin/sh

# Checks the constant loader of the riscv32 or riscv64 JIT on the target.
#
#   CC=riscv32-unknown-linux-gnu-gcc [RUNNER=qemu-riscv32-static] \
#       run-riscv-li.sh BUILD_DIR
#
# BUILD_DIR holds libnoct.a for the target, with the JIT.

set -eu

case_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$case_dir/../.." && pwd)
build_dir=${1:-build-static}
case "$build_dir" in
/*) ;;
*) build_dir="$root/$build_dir" ;;
esac

flags=$build_dir/CMakeFiles/noct.dir/flags.make
defines=$(grep '^C_DEFINES' "$flags" | tr ' ' '\n' | grep '^-DNOCT_USE_')
out=$build_dir/riscv-li-test

# shellcheck disable=SC2086
"${CC:-cc}" -O1 -static $defines -I"$root/include" -I"$root/include/noct" \
    -I"$root/src/core" -I"$root/src/optimizer" "$case_dir/riscv-li-test.c" \
    "$build_dir/libnoct.a" -lm -lpthread -o "$out"
# shellcheck disable=SC2086
${RUNNER:-} "$out"
