#!/bin/sh

# Checks that no JIT backend writes the argument table of a call behind the end
# of a code area.  The backends with the pointer size of CC are compiled for
# the host, and their code is only emitted, never executed, so no cross tool or
# emulator is used.  The build directory needs the JIT.
#
#   run-jit-call-room.sh BUILD_DIR
#
# The 64-bit backends need a 64-bit build.  For the 32-bit ones on x86, the
# build and this script both need CC='gcc -m32 -malign-double'.  A big-endian
# host and a build without the JIT are skipped.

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

case " $(echo "$defines" | tr '\n' ' ') " in
*' -DNOCT_USE_JIT '*) ;;
*) echo 'Skipped: the build has no JIT.'; exit 0 ;;
esac
# shellcheck disable=SC2086
if ! $cc -dM -E - < /dev/null | grep -q '__BYTE_ORDER__ __ORDER_LITTLE_ENDIAN__'; then
    echo 'Skipped: the host is not little-endian.'
    exit 0
fi

# Empty headers stand for the ones of other processors.
stub=$build_dir/jit-room-stub
mkdir -p "$stub/asm"
: > "$stub/asm/cputable.h"
: > "$stub/asm/hwcap.h"

# shellcheck disable=SC2086
if $cc -dM -E - < /dev/null | grep -q '__SIZEOF_POINTER__ 8'; then
    archs='X86_64 ARM64 MIPS64 PPC64 RISCV64'
    echo "Skipped: the 32-bit backends need a build with CC='gcc -m32 -malign-double'."
else
    archs='X86 ARM32 MIPS32 PPC32 RISCV32'
    echo 'Skipped: the 64-bit backends need a 64-bit build.'
fi

failed=
for arch in $archs; do
    echo "$arch"
    # shellcheck disable=SC2086
    $cc -O1 -g $defines -DROOM_$arch -idirafter "$stub" \
        -I"$root/include" -I"$root/include/noct" \
        -I"$root/src/core" -I"$root/src/optimizer" \
        "$case_dir/jit-call-room-test.c" \
        "$build_dir/libnoctapi.a" "$build_dir/libnoct.a" \
        -lm -lpthread -ldl -lutil -o "$build_dir/jit-call-room-$arch"
    timeout 60 "$build_dir/jit-call-room-$arch" || failed="$failed $arch"
done

if [ -n "$failed" ]; then
    echo "Failed:$failed" >&2
    exit 1
fi
echo 'All tests passed.'
