#!/bin/sh

set -eu

suite_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
case_dir=$(CDPATH= cd -- "$suite_dir/.." && pwd)
root=$(CDPATH= cd -- "$case_dir/../.." && pwd)
build_arg=${1:-build-static}
configuration=${2:-Release}
cc=${CC:-cc}

case "$build_arg" in
/*)
    build_dir=$build_arg
    ;;
*)
    build_dir=$root/$build_arg
    ;;
esac

if test -x "$build_dir/$configuration/noct.exe"; then
    NOCT=${NOCT:-"$build_dir/$configuration/noct.exe"}
elif test -x "$build_dir/noct.exe"; then
    NOCT=${NOCT:-"$build_dir/noct.exe"}
else
    NOCT=${NOCT:-"$build_dir/noct"}
fi

if [ ! -x "$NOCT" ]; then
    ${CMAKE:-cmake} --build "$build_dir" --config "$configuration" \
        --target noctcli
fi

tmp_root=${TMPDIR:-"$build_dir/test-tmp"}
mkdir -p "$tmp_root"
work=$(mktemp -d "$tmp_root/cli-options.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM

cd "$case_dir"

optimizer_enabled=1
if [ -f "$build_dir/CMakeCache.txt" ] &&
   grep -q '^NOCT_ENABLE_OPTIMIZER:BOOL=OFF$' "$build_dir/CMakeCache.txt"; then
    optimizer_enabled=0
fi

echo 'CLI optimization-level tests:'

for option in -O -O0 -O1 -O2 -O3 -O9; do
    $NOCT "$option" -j0 10-simd/f32.noct > "$work/out"
    diff 10-simd/f32.noct.out "$work/out"
done

if [ "$optimizer_enabled" -eq 1 ]; then
    # Compile-mode option order is observable through O3-only FMA metadata.
    cp 10-simd/drawimage/blend-alpha.noct "$work/blend-alpha.noct"
    $NOCT --compile -O3 -O2 "$work/blend-alpha.noct"
    if grep -a -q '^FMA Ops$' "$work/blend-alpha.nbc"; then
        echo 'last-option-wins failed for -O3 -O2' >&2
        exit 1
    fi
    $NOCT --compile -O2 -O3 "$work/blend-alpha.noct"
    grep -a -q '^FMA Ops$' "$work/blend-alpha.nbc"
fi

$NOCT --ansic -O3 "$work/f32.c" 10-simd/f32.noct
test -s "$work/f32.c"

echo 'Local variable limit tests:'

# A function may use 127 slots.  One more is refused in every mode, with the
# name of the function, whether or not the body needs a temporary slot.
for type in '' ': int'; do
    for count in 127 128 129 300; do
        awk -v n="$count" -v type="$type" 'BEGIN {
            print "func wide() {"
            for (i = 0; i < n; i++)
                printf "    var v%d%s = %d;\n", i, type, i
            printf "    return v%d;\n}\n", n - 1
            print "func main() {\n    print(wide());\n}"
        }' > "$work/wide.noct"
        for option in '-j0 -O0' '-j0 -O2' '-j -O0' '-j -O2' \
                      --compile "--ansic -O0 $work/wide.c" \
                      "--ansic -O2 $work/wide.c"; do
            status=0
            # shellcheck disable=SC2086
            LC_ALL=C $NOCT $option "$work/wide.noct" \
                > "$work/wide.out" 2>&1 ||
                status=$?
            if [ "$count" -eq 127 ]; then
                test "$status" -eq 0
                case "$option" in
                -j*) test "$(cat "$work/wide.out")" = 126 ;;
                esac
            else
                test "$status" -eq 1
                grep -q 'wide(): Too many local variables' "$work/wide.out"
            fi
        done
    done
done

# -j is eager: even a once-called entry point is compiled while registering.
NOCT_JIT_DEBUG=1 $NOCT -j -O0 10-simd/f32.noct \
    > "$work/out" 2> "$work/jit-debug"
diff 10-simd/f32.noct.out "$work/out"
if [ -s "$work/jit-debug" ]; then
    grep -q '^noct-jit: .*: compiled$' "$work/jit-debug"
fi
NOCT_JIT_DEBUG=1 $NOCT -j0 -O0 10-simd/f32.noct \
    > "$work/out" 2> "$work/no-jit-debug"
test ! -s "$work/no-jit-debug"

if [ "$optimizer_enabled" -eq 1 ]; then
    # Bare -O keeps LINEINFO, while the numbered optimized preset drops it.
    $NOCT -j0 -O 02-typing/anno_violate.noct \
        > "$work/lineinfo" 2>&1 || true
    grep -q ':5: Error:' "$work/lineinfo"
    $NOCT -j0 -O1 02-typing/anno_violate.noct \
        > "$work/no-lineinfo" 2>&1 || true
    grep -q ':0: Error:' "$work/no-lineinfo"
fi

for option in -O4 -O2foo --optimize-level= \
              --optimize-level=-1 --optimize-level=x \
              --optimize-level=999999999999999999999999; do
    if $NOCT "$option" -j0 10-simd/f32.noct \
        > "$work/invalid.out" 2>&1; then
        echo "invalid option accepted: $option" >&2
        exit 1
    fi
    grep -q 'Invalid optimize-level option' "$work/invalid.out"
done

for option in --disable-jit --force-jit --jit-threshold=0 \
              --optimize-level=2; do
    if $NOCT "$option" -j0 10-simd/f32.noct > "$work/removed.out" 2>&1; then
        echo "removed/invalid option accepted: $option" >&2
        exit 1
    fi
done

echo 'CLI GC option tests:'

# A program that keeps more live data than the tenure space can hold, but
# less than the nursery.  A zero large-object threshold sends all of it to
# the tenure space and runs out of memory.
cat > "$work/gc.noct" <<'EOF'
func main() {
    var a = [];
    for (i in 0..2000) a[i] = "item" + i;
    print(a[1999]);
}
EOF
printf 'item1999\n' > "$work/gc.expected"

"$NOCT" -j0 --gc-graduate-size=131072 "$work/gc.noct" > "$work/gc.out"
diff "$work/gc.expected" "$work/gc.out"

"$NOCT" -j0 --gc-nursery-size=4194304 --gc-tenure-size=65536 \
    --gc-lop-threshold=1048576 "$work/gc.noct" > "$work/gc.out"
diff "$work/gc.expected" "$work/gc.out"

echo 'CLI accelerator option tests:'

printf 'func main() { }\n' > "$work/main.noct"
"$NOCT" --compile "$work/main.noct"
"$NOCT" --compile --app "$work/main.nap" "$work/main.noct"

# The accelerator-disabled checks apply only to a build without accelerator
# support.  NOCT_EXPECT_ACCEL (0 or 1) states the build; otherwise the CMake
# cache is read, and without one the --gpu-list diagnostic decides.
"$NOCT" --gpu-list > "$work/gpu-list.out" 2>&1 || true
accel_enabled=${NOCT_EXPECT_ACCEL:-}
if [ -z "$accel_enabled" ]; then
    if [ -f "$build_dir/CMakeCache.txt" ]; then
        if grep -q '^NOCT_ENABLE_ACCEL:BOOL=ON$' \
                "$build_dir/CMakeCache.txt"; then
            accel_enabled=1
        else
            accel_enabled=0
        fi
    elif grep -q 'GPU acceleration is not available in this build.' \
            "$work/gpu-list.out"; then
        accel_enabled=0
    else
        accel_enabled=1
    fi
fi
case "$accel_enabled" in
0|1) ;;
*)
    echo 'NOCT_EXPECT_ACCEL must be 0 or 1.' >&2
    exit 2
    ;;
esac

if [ "$accel_enabled" -eq 0 ]; then
    if "$NOCT" --gpu-list > "$work/gpu-list.out" 2>&1; then
        echo 'accelerator-disabled build accepted --gpu-list' >&2
        exit 1
    fi
    grep -q 'GPU acceleration is not available in this build.' \
        "$work/gpu-list.out"

    if "$NOCT" --gpu "$work/main.noct" > "$work/gpu.out" 2>&1; then
        echo 'accelerator-disabled build accepted --gpu' >&2
        exit 1
    fi
    grep -q 'GPU acceleration is not available in this build.' "$work/gpu.out"

    if "$NOCT" --gpu=Noct-Test "$work/main.noct" \
            > "$work/gpu-name.out" 2>&1; then
        echo 'accelerator-disabled build accepted --gpu=NAME' >&2
        exit 1
    fi
    grep -q 'GPU acceleration is not available in this build.' \
        "$work/gpu-name.out"

    if "$NOCT" --gpu -e 'return' > "$work/gpu-oneliner.out" 2>&1; then
        echo 'accelerator-disabled build accepted --gpu with -e' >&2
        exit 1
    fi
    grep -q 'GPU acceleration is not available in this build.' \
        "$work/gpu-oneliner.out"
else
    if grep -q 'GPU acceleration is not available in this build.' \
            "$work/gpu-list.out"; then
        echo 'accelerator-enabled build rejected --gpu-list as unavailable' >&2
        exit 1
    fi
fi

if "$NOCT" --gpu= "$work/main.noct" > "$work/gpu-empty.out" 2>&1; then
    echo 'empty GPU name was accepted' >&2
    exit 1
fi
grep -q 'GPU device name must not be empty.' "$work/gpu-empty.out"

if "$NOCT" --gpu --gpu "$work/main.noct" \
        > "$work/gpu-duplicate.out" 2>&1; then
    echo 'duplicate GPU selection was accepted' >&2
    exit 1
fi
grep -q 'GPU acceleration may be selected only once.' \
    "$work/gpu-duplicate.out"

for input in "$work/main.nbc" "$work/main.nap"; do
    if "$NOCT" --gpu "$input" > "$work/gpu-binary.out" 2>&1; then
        echo "--gpu accepted non-source input: $input" >&2
        exit 1
    fi
    grep -q 'GPU acceleration is available only when running Noct source.' \
        "$work/gpu-binary.out"
done

if "$NOCT" --compile --gpu "$work/main.noct" \
        > "$work/gpu-compile.out" 2>&1; then
    echo '--compile accepted --gpu' >&2
    exit 1
fi
grep -q 'GPU acceleration is available only when running Noct source.' \
    "$work/gpu-compile.out"

if "$NOCT" --compile --gpu-list "$work/main.noct" \
        > "$work/gpu-list-compile.out" 2>&1; then
    echo '--compile accepted --gpu-list' >&2
    exit 1
fi
grep -q 'GPU acceleration is available only when running Noct source.' \
    "$work/gpu-list-compile.out"

if "$NOCT" --compile --app --gpu "$work/rejected.nap" \
        "$work/main.noct" > "$work/gpu-app.out" 2>&1; then
    echo '--compile --app accepted --gpu' >&2
    exit 1
fi
grep -q 'GPU acceleration is available only when running Noct source.' \
    "$work/gpu-app.out"

printf 'Noct Bytecode 9.9\n' > "$work/unknown.nbc"
if "$NOCT" --gpu "$work/unknown.nbc" \
        > "$work/gpu-unknown-bytecode.out" 2>&1; then
    echo '--gpu accepted an unknown bytecode family version' >&2
    exit 1
fi
grep -q 'Unsupported or malformed bytecode version.' \
    "$work/gpu-unknown-bytecode.out"

printf 'Noct App 9.9\n' > "$work/unknown.nap"
if "$NOCT" --gpu "$work/unknown.nap" \
        > "$work/gpu-unknown-app.out" 2>&1; then
    echo '--gpu accepted an unknown application family version' >&2
    exit 1
fi
grep -q 'Unsupported or malformed application version.' \
    "$work/gpu-unknown-app.out"

case $(uname -s 2>/dev/null || echo unknown) in
MINGW*|MSYS*|CYGWIN*)
    "$cc" -I"$root/include" -I"$root/src/cli" \
        "$suite_dir/cli-win32-gpu-name-test.c" \
        "$build_dir/libnoctapi.a" "$build_dir/libnoct.a" -lm \
        -o "$work/noct-test-cli-win32-gpu-name.exe"
    "$work/noct-test-cli-win32-gpu-name.exe"
    ;;
esac

echo 'All CLI optimization-level tests passed.'
