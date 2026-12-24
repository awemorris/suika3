#!/bin/sh

set -eu

root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
build_dir=${1:-"$root/build-static"}
case "$build_dir" in
/*) ;;
*) build_dir="$root/$build_dir" ;;
esac
cc=${CC:-cc}
noct="$build_dir/noct"
work_dir="$build_dir/ctrans-test"
CTRANS_EXPECT_OPTIMIZER=${CTRANS_EXPECT_OPTIMIZER:-1}

case "$CTRANS_EXPECT_OPTIMIZER" in
0|1) ;;
*)
	echo 'CTRANS_EXPECT_OPTIMIZER must be 0 or 1.' >&2
	exit 2
	;;
esac

test -x "$noct" || {
	echo "Noct CLI not found: $noct" >&2
	exit 1
}
test -f "$build_dir/libnoct.a" || {
	echo "Noct static library not found: $build_dir/libnoct.a" >&2
	exit 1
}
test -f "$build_dir/libnoctapi.a" || {
	echo "Noct API static library not found: $build_dir/libnoctapi.a" >&2
	exit 1
}

mkdir -p "$work_dir"

# The thread case needs both multithread support and the Thread API.
thread_enabled=0
if [ -f "$build_dir/CMakeCache.txt" ] &&
   grep -q '^NOCT_ENABLE_MULTITHREAD:BOOL=ON$' "$build_dir/CMakeCache.txt" &&
   grep -q '^NOCT_ENABLE_API_THREAD:BOOL=ON$' "$build_dir/CMakeCache.txt"; then
	thread_enabled=1
fi

# Writes a program with a function of $1 local variables.
write_wide()
{
	awk -v n="$1" 'BEGIN {
		print "func wide() {"
		for (i = 0; i < n; i++)
			printf "    var v%d = %d;\n", i, i
		printf "    return v0 + v%d;\n}\n", n - 1
		print "func main() {\n    print(wide());\n}"
	}' > "$work_dir/wide.noct"
}

# Each case runs at optimize level 0 and 2 (level 2 enables the ABCE
# pass, whose OP_PLOAD8U/OP_PSTORE8 output is C-specific) against the
# same golden output.
for level in 0 2; do
	echo "(-O$level)"

	# Frame size across nested, failing and early-returning calls.
	"$noct" --ansic -O$level "$work_dir/frame-O$level.c" \
		"$root/tests/testcases/ctrans-frame.noct"
	"$cc" -I"$root/include" "$root/tests/testcases/ctrans-frame-test.c" \
		"$work_dir/frame-O$level.c" \
		"$build_dir/libnoctapi.a" "$build_dir/libnoct.a" -lm \
		-o "$work_dir/frame-O$level"
	"$work_dir/frame-O$level"

	# The largest frame works, and one slot more is refused with the
	# function name when it is translated, not when it is called.
	write_wide 125
	"$noct" --ansic -O$level "$work_dir/wide-O$level.c" \
		"$work_dir/wide.noct"
	grep -q 'reserve_tmpvar_helper(env, 128u)' "$work_dir/wide-O$level.c"
	"$cc" -I"$root/include" "$root/tests/testcases/ctrans-test.c" \
		"$work_dir/wide-O$level.c" \
		"$build_dir/libnoctapi.a" "$build_dir/libnoct.a" -lm \
		-o "$work_dir/wide-O$level"
	test "$("$work_dir/wide-O$level")" = 124
	write_wide 126
	if "$noct" --ansic -O$level "$work_dir/wide-O$level.c" \
		"$work_dir/wide.noct" > "$work_dir/wide.log"; then
		echo 'A function with too many slots was translated.' >&2
		exit 1
	fi
	grep -q 'wide(): ' "$work_dir/wide.log"

	# Collections started by several threads running translated code.
	if [ "$thread_enabled" -eq 1 ]; then
		"$noct" --ansic -O$level "$work_dir/thread-O$level.c" \
			"$root/tests/testcases/ctrans-thread.noct"
		"$cc" -DNOCT_USE_MULTITHREAD -I"$root/include" \
			"$root/tests/testcases/ctrans-test.c" \
			"$work_dir/thread-O$level.c" \
			"$build_dir/libnoctapi.a" "$build_dir/libnoct.a" \
			-lm -lpthread -o "$work_dir/thread-O$level"
		"$work_dir/thread-O$level" > "$work_dir/thread-O$level.out"
		diff "$root/tests/testcases/ctrans-thread.noct.out" \
			"$work_dir/thread-O$level.out"
	fi

	for tc in "$root"/tests/testcases/ctrans/*.noct \
		"$root/tests/testcases/00-syntax/72-no-return-value.noct"; do
		name=$(basename "$tc" .noct)-O$level
		expected="$tc.out"
		echo "$tc"

		# Translate to C, compile standalone against the public
		# headers, then run and compare with the golden output.
		"$noct" --ansic -O$level \
			"$work_dir/$name.c" "$tc"
		"$cc" -I"$root/include" "$root/tests/testcases/ctrans-test.c" \
			"$work_dir/$name.c" \
			"$build_dir/libnoctapi.a" "$build_dir/libnoct.a" -lm \
			-o "$work_dir/$name"
		case "$tc" in
		*/fast-shape-mismatch.noct)
			if "$work_dir/$name" > "$work_dir/$name.out"; then
				echo "Expected AOT __fast shape check to fail: $tc" >&2
				exit 1
			fi
			if [ "$level" -eq 0 ] || \
			   [ "$CTRANS_EXPECT_OPTIMIZER" -eq 0 ]; then
				expected="$tc.out0"
			fi
			;;
		*)
			"$work_dir/$name" > "$work_dir/$name.out"
			;;
		esac
		diff "$expected" "$work_dir/$name.out"
	done
done

echo 'All ctrans tests passed.'
