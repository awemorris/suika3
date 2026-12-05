#!/bin/sh

set -eu

suite_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$suite_dir/../../.." && pwd)
NOCT=${NOCT:-"$root/build-static/noct"}
FRAMEWORK="$root/resources/apps/webapp/framework.noct"
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT HUP INT TERM

cd "$suite_dir"

echo 'NoctLang WebApp Tests'
echo

for tc in *.noct; do
    name=$(basename "$tc" .noct)
    cat "$FRAMEWORK" "$tc" > "$tmp/$name.noct"
done

echo '(Interpreter)'
for tc in *.noct; do
    name=$(basename "$tc" .noct)
    echo "$tc"
    "$NOCT" -j0 "$tmp/$name.noct" > "$tmp/out" || true
    diff "$tc.out" "$tmp/out"
done
echo '(JIT)'
for tc in *.noct; do
    name=$(basename "$tc" .noct)
    echo "$tc"
    "$NOCT" -j "$tmp/$name.noct" > "$tmp/out" || true
    diff "$tc.out" "$tmp/out"
done
echo 'All WebApp tests passed.'
