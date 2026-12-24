#!/bin/sh

set -eu

suite_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$suite_dir/../../.." && pwd)
NOCT=${NOCT:-"$root/build-static/noct"}
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT HUP INT TERM

cd "$suite_dir"

# Runs every case with the given options against its golden output.  The
# first argument names the run in the log and in the temporary files.
run_cases()
{
    run=$1
    label=$2
    shift 2
    echo "($label)"
    for tc in *.noct; do
        echo "$tc"
        "$NOCT" "$@" "$tc" > "$tmp/out-$run" || true
        diff "$tc.out" "$tmp/out-$run"
    done
}

# Checks the values that the translation with the given option gives to a
# function without a return statement and to a return without a value.  $2 is
# the return form of the target language.
check_translated_return()
{
    if ! "$NOCT" --help | grep -q -- "$1"; then
        return 0
    fi
    printf 'func none(a) { a = 1; }\nfunc bare(a) { return; }\n' \
        > "$tmp/return.noct"
    "$NOCT" "$1" "$tmp/return.out" "$tmp/return.noct" > "$tmp/return.log"
    sed -n '/(none a)\|none (a)/,$p' "$tmp/return.out" > "$tmp/return.body"
    test "$(grep -c ' 0$' "$tmp/return.body")" -eq 2
    test "$(grep -c -F "$2 0)" "$tmp/return.body")" -eq 1
    echo "PASS return without a value ($1)"
}

echo 'NoctLang Tests'
echo

echo 'Running bootstrap tests...'
# The three runs are independent, so they run at once; their logs are
# printed afterwards in the usual order.
(run_cases 1 'Interpreter' -j0) > "$tmp/log-1" 2>&1 &
pid1=$!
(run_cases 2 'JIT' -j) > "$tmp/log-2" 2>&1 &
pid2=$!
(run_cases 3 'JIT + -O2' -j -O2) > "$tmp/log-3" 2>&1 &
pid3=$!
status=0
wait "$pid1" || status=1
wait "$pid2" || status=1
wait "$pid3" || status=1
cat "$tmp/log-1" "$tmp/log-2" "$tmp/log-3"
if [ "$status" -ne 0 ]; then
    exit 1
fi
check_translated_return --elisp "(throw 'early-return"
check_translated_return --scheme '(%return'
echo 'All tests passed.'
