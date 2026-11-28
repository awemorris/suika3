#!/bin/sh

set -eu

test_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$test_dir/.." && pwd)
case_dir="$test_dir/testcases"
build_arg=${1:-build-static}

case "$build_arg" in
/*)
    build_dir=$build_arg
    ;;
*)
    build_dir=$root/$build_arg
    ;;
esac

NOCT=${NOCT:-"$build_dir/noct"}
export NOCT

optimizer_enabled=1
if [ -f "$build_dir/CMakeCache.txt" ] &&
   grep -q '^NOCT_ENABLE_OPTIMIZER:BOOL=OFF$' "$build_dir/CMakeCache.txt"; then
    optimizer_enabled=0
fi

echo 'NoctLang Test Suites'
echo

for suite_dir in "$case_dir"/[0-9][0-9]-*; do
    if [ ! -d "$suite_dir" ] || [ ! -f "$suite_dir/run-test.sh" ]; then
        continue
    fi
    suite_name=$(basename -- "$suite_dir")
    if [ "$optimizer_enabled" -eq 0 ]; then
        case "$suite_name" in
        02-typing|03-typedop|04-abce|06-hint-accel-cpu|07-optimizer-callback|09-parallel-analysis|10-simd|11-fast)
            echo "=== $suite_name (skipped: NOCT_ENABLE_OPTIMIZER=OFF) ==="
            continue
            ;;
        esac
    fi
    echo "=== $suite_name ==="
    sh "$suite_dir/run-test.sh" "$build_dir"
done

echo
echo 'All suites passed.'
