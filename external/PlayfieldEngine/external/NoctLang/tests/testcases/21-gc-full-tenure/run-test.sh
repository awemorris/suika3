#!/bin/sh

#
# Runs programs whose live objects nearly fill a small tenure region.
#
# A program either gives the right answer or stops with "Out of memory."; which
# of the two depends on small details of the collector.  Anything else, such as
# a missing dictionary key or a crash, means that a collection lost objects.
#
# The packed buffer programs check that a new buffer starts at zero, also when
# it reuses the block of a dead object in the tenure region.
#

set -eu

# The error message below is the English one.
LC_ALL=C
export LC_ALL

suite_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$suite_dir/../../.." && pwd)
build_dir=${1:-"$root/build-static"}
case "$build_dir" in
/*) ;;
*) build_dir="$root/$build_dir" ;;
esac
NOCT=${NOCT:-"$build_dir/noct"}

# The outputs stay here for a look at a failure; the next run overwrites them.
work="$build_dir/test-tmp/21-gc-full-tenure"
mkdir -p "$work"

# A mistake in the collector can turn a program into an endless loop.
limit=
if command -v timeout >/dev/null 2>&1; then
    limit='timeout 60'
fi

heap='--gc-nursery-size=262144 --gc-tenure-size=4194304'

echo 'NoctLang GC Tests (full tenure region)'
echo

failed=0
right=0
full=0

# Runs one program with and without the JIT compiler.
run()
{
    name=$1
    program=$2
    for jit in -j0 -j; do
        out="$work/$name$jit"
        status=0
        # shellcheck disable=SC2086
        $limit "$NOCT" $jit $heap "$program" \
            > "$out.out" 2> "$out.err" || status=$?
        if [ "$status" -eq 0 ] && [ "$(cat "$out.out")" = 'bad 0' ]; then
            right=$((right + 1))
        elif [ "$status" -eq 1 ] &&
             cat "$out.out" "$out.err" | grep -q 'Error: Out of memory\.$'; then
            full=$((full + 1))
        else
            echo "FAIL $name ($jit): status $status:" >&2
            cat "$out.out" "$out.err" | tail -n 3 >&2
            failed=1
        fi
    done
}

for width in 100 240 260 280 300 320 340 360; do
    for seed in 11 23; do
        name="01-documents-$width-$seed"
        sed "s/WIDTH/$width/;s/SEED/$seed/" \
            "$suite_dir/01-documents.noct.in" > "$work/$name.noct"
        run "$name" "$work/$name.noct"
    done
done

for width in 26000 27000 27500 28000 28500; do
    name="02-small-packed-$width"
    sed "s/WIDTH/$width/" \
        "$suite_dir/02-small-packed.noct.in" > "$work/$name.noct"
    run "$name" "$work/$name.noct"
done

run 03-large-packed "$suite_dir/03-large-packed.noct"

# The narrow tables fit, and the wide ones do not.
echo "right answers: $right, out of memory: $full"
if [ "$right" -eq 0 ] || [ "$full" -eq 0 ]; then
    echo 'FAIL: the programs do not reach the end of the tenure region' >&2
    failed=1
fi
if [ "$failed" -ne 0 ]; then
    exit 1
fi
echo 'All full tenure region tests passed.'
