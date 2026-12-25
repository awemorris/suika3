#!/bin/sh
set -eu

suite_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$suite_dir/../../.." && pwd)
NOCT=${NOCT:-"$root/build-static/noct"}
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT HUP INT TERM

cd "$suite_dir"

echo 'Process API tests'
for tc in *.noct; do
    echo "$tc"
    "$NOCT" -j0 "$tc" > "$tmp/out" 2> "$tmp/err"
    diff "$tc.out" "$tmp/out"
    if [ -f "$tc.err" ]; then
        diff "$tc.err" "$tmp/err"
    else
        cat "$tmp/err" >&2
    fi
done
echo 'All Process tests passed.'
