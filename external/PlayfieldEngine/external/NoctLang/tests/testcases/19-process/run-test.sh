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
    "$NOCT" -j0 "$tc" > "$tmp/out"
    diff "$tc.out" "$tmp/out"
done
echo 'All Process tests passed.'
