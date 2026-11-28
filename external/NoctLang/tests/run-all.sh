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

echo 'NoctLang Test Suites'
echo

for suite_dir in "$case_dir"/[0-9][0-9]-*; do
    if [ ! -d "$suite_dir" ] || [ ! -f "$suite_dir/run-test.sh" ]; then
        continue
    fi
    suite_name=$(basename -- "$suite_dir")
    echo "=== $suite_name ==="
    sh "$suite_dir/run-test.sh" "$build_dir"
done

echo
echo 'All suites passed.'
