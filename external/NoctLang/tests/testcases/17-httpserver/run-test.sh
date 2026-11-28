#!/bin/sh

set -eu

suite_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$suite_dir/../../.." && pwd)
NOCT=${NOCT:-"$root/build-static/noct"}
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT HUP INT TERM

cd "$suite_dir"

echo 'NoctLang HttpServer Tests'
echo

echo '(Interpreter)'
for tc in *.noct; do
    echo "$tc"
    "$NOCT" -j0 "$tc" > "$tmp/out" || true
    diff "$tc.out" "$tmp/out"
done
echo '(JIT)'
for tc in *.noct; do
    echo "$tc"
    "$NOCT" -j "$tc" > "$tmp/out" || true
    diff "$tc.out" "$tmp/out"
done
echo 'All HttpServer tests passed.'
