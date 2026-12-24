#!/bin/sh

set -eu

SUITE_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
CASE_DIR=$(CDPATH= cd -- "$SUITE_DIR/.." && pwd)
REPOSITORY_ROOT=$(CDPATH= cd -- "$CASE_DIR/../.." && pwd)
BUILD_ARGUMENT=${1:-build-static}

case "$BUILD_ARGUMENT" in
/*)
	BUILD_DIR=$BUILD_ARGUMENT
	;;
*)
	BUILD_DIR=$REPOSITORY_ROOT/$BUILD_ARGUMENT
	;;
esac

BUILD_DIR=$(CDPATH= cd -- "$BUILD_DIR" && pwd)
NOCT=${NOCT:-"$BUILD_DIR/noct"}
CC=${CC:-cc}
TEST_TMP_ROOT=$BUILD_DIR/test-tmp
mkdir -p "$TEST_TMP_ROOT"
TMP=$(mktemp -d "$TEST_TMP_ROOT/bytecode-require.XXXXXX")
trap 'rm -rf "$TMP"' EXIT HUP INT TERM
export TMPDIR=$TMP

if [ ! -x "$NOCT" ]; then
	${CMAKE:-cmake} --build "$BUILD_DIR" --target noctcli
fi

CPPFLAGS=
if [ -f "$BUILD_DIR/CMakeCache.txt" ] &&
   grep -q '^NOCT_ENABLE_MULTITHREAD:BOOL=ON$' "$BUILD_DIR/CMakeCache.txt"; then
	CPPFLAGS=-DNOCT_USE_MULTITHREAD
fi
SYSTEM_LIBS="-lm -lpthread -ldl"
case "$(uname -s)" in
Darwin) SYSTEM_LIBS="-lm -lpthread" ;;
esac

# shellcheck disable=SC2086
"$CC" $CPPFLAGS -I"$REPOSITORY_ROOT/include" \
	"$SUITE_DIR/require-core-test.c" \
	"$BUILD_DIR/libnoctapi.a" "$BUILD_DIR/libnoct.a" $SYSTEM_LIBS \
	-o "$TMP/noct-test-require-core"
"$TMP/noct-test-require-core"

cp -R "$CASE_DIR/app/require" "$TMP/require"
MODULES=$TMP/require/modules

# Build dependency bytecode first, then the root while --path resolves source.
"$NOCT" --compile --path="$MODULES" "$MODULES/leaf.nct"
"$NOCT" --compile --path="$MODULES" "$MODULES/middle.noct"
"$NOCT" --compile --path="$MODULES" "$TMP/require/main.noct"

test -f "$MODULES/leaf.nbc"
test -f "$MODULES/middle.nbc"
test -f "$TMP/require/main.nbc"
grep -F 'Noct Bytecode 1.1' "$TMP/require/main.nbc" >/dev/null

# Exercise a source root with source dependencies.
"$NOCT" -j0 --path="$MODULES" "$TMP/require/main.noct" \
	> "$TMP/source-source.out"
diff -u "$TMP/require/require.out" "$TMP/source-source.out"

# Exercise a bytecode root with source dependencies.
"$NOCT" -j0 --path="$MODULES" "$TMP/require/main.nbc" \
	> "$TMP/bytecode-source.out"
diff -u "$TMP/require/require.out" "$TMP/bytecode-source.out"

# Exercise the same root with only bytecode dependency artifacts visible.
mkdir "$TMP/cache"
cp "$MODULES/leaf.nbc" "$TMP/cache/leaf.nbc"
cp "$MODULES/middle.nbc" "$TMP/cache/middle.nbc"
"$NOCT" -j0 --path="$TMP/cache" "$TMP/require/main.noct" \
	> "$TMP/source-bytecode.out"
diff -u "$TMP/require/require.out" "$TMP/source-bytecode.out"
"$NOCT" -j0 --path="$TMP/cache" "$TMP/require/main.nbc" \
	> "$TMP/bytecode-bytecode.out"
diff -u "$TMP/require/require.out" "$TMP/bytecode-bytecode.out"

# Package source and bytecode roots independently into self-contained apps.
"$NOCT" --compile --app --path="$MODULES" \
	"$TMP/source.nap" "$TMP/require/main.noct"
"$NOCT" --compile --app --path="$TMP/cache" \
	"$TMP/bytecode.nap" "$TMP/require/main.nbc"

mkdir "$TMP/isolated"
cp "$TMP/source.nap" "$TMP/isolated/source.nap"
cp "$TMP/bytecode.nap" "$TMP/isolated/bytecode.nap"

(cd "$TMP/isolated" && "$NOCT" -j0 source.nap) \
	> "$TMP/source-app-interpreter.out"
(cd "$TMP/isolated" && "$NOCT" -j bytecode.nap) \
	> "$TMP/bytecode-app-jit.out"
diff -u "$TMP/require/require.out" "$TMP/source-app-interpreter.out"
diff -u "$TMP/require/require.out" "$TMP/bytecode-app-jit.out"

# Preserve an already portable Source identity when packaging static links.
mkdir "$TMP/static"
cp "$SUITE_DIR/static.noct" "$TMP/static/static.noct"
(
	cd "$TMP/static"
	"$NOCT" --compile static.noct
	"$NOCT" --compile --app static.nap static.nbc
	"$NOCT" -j0 static.nap > static.out
)
diff -u "$SUITE_DIR/static.noct.out" \
	"$TMP/static/static.out"

# Package bytecode whose link names carry a source path that cannot be kept.
# The application must run like the source and must not contain the path.
APP_PATH=$TMP/app-path
cp -R "$SUITE_DIR/app-path" "$APP_PATH"
mkdir "$APP_PATH/run"

hex_of() {
	printf '%s' "$1" | od -An -v -tx1 | tr -d ' \n'
}

# Compiles one module by the given path, packages it, and compares both runs.
check_path_app() {
	name=$1
	given=$2
	(
		cd "$APP_PATH/run"
		"$NOCT" -j0 "$given" > "$name.source.out"
		"$NOCT" --compile "$given"
		"$NOCT" --compile --app "$name.nap" "$APP_PATH/$name.nbc"
		"$NOCT" -j0 "$name.nap" > "$name.interpreter.out"
		"$NOCT" -j "$name.nap" > "$name.jit.out"
	)
	diff -u "$APP_PATH/run/$name.source.out" "$APP_PATH/run/$name.interpreter.out"
	diff -u "$APP_PATH/run/$name.source.out" "$APP_PATH/run/$name.jit.out"
}

check_no_path() {
	if grep -a -F -e "$2" -e "$(hex_of "$2")" "$1" >/dev/null; then
		echo "application keeps the source path $2" >&2
		exit 1
	fi
}

check_path_app links ../links.noct
check_no_path "$APP_PATH/run/links.nap" ../links.noct
check_path_app anonymous ../anonymous.noct
check_no_path "$APP_PATH/run/anonymous.nap" ../anonymous.noct
check_path_app anonymous "$APP_PATH/anonymous.noct"
check_no_path "$APP_PATH/run/anonymous.nap" "$APP_PATH/anonymous.noct"

# A static declaration is accepted with any spelling of the source path: an
# absolute one, and one that starts with a Windows drive letter.
check_path_app links "$APP_PATH/links.noct"
check_no_path "$APP_PATH/run/links.nap" "$APP_PATH/links.noct"
DRIVE_PATH='C:\d\x.noct'
cp "$APP_PATH/links.noct" "$APP_PATH/run/$DRIVE_PATH"
(
	cd "$APP_PATH/run"
	"$NOCT" --compile "$DRIVE_PATH"
	"$NOCT" --compile --app drive.nap 'C:\d\x.nbc'
	"$NOCT" -j0 drive.nap > drive.out
)
diff -u "$APP_PATH/run/links.source.out" "$APP_PATH/run/drive.out"
check_no_path "$APP_PATH/run/drive.nap" "$DRIVE_PATH"

# Translation to C accepts a static declaration in a file named by an
# absolute path.
"$NOCT" --ansic "$APP_PATH/run/links.c" "$APP_PATH/links.noct"
# shellcheck disable=SC2086
"$CC" $CPPFLAGS -I"$REPOSITORY_ROOT/include" \
	"$CASE_DIR/ctrans-test.c" "$APP_PATH/run/links.c" \
	"$BUILD_DIR/libnoctapi.a" "$BUILD_DIR/libnoct.a" $SYSTEM_LIBS \
	-o "$APP_PATH/run/links-c"
"$APP_PATH/run/links-c" > "$APP_PATH/run/links-c.out"
diff -u "$APP_PATH/run/links.source.out" "$APP_PATH/run/links-c.out"

# A string of the program that spells a link name keeps its value.
check_path_app values ../values.noct
grep -x -F '$anon.../values.noct.0' "$APP_PATH/run/values.jit.out" >/dev/null

# Two modules with a static of the same name must not share it.  The paths
# have the same length, so only the module number tells the new names apart.
check_shared_app() {
	kind=$1
	modules=$APP_PATH/$kind/modules
	mkdir -p "$modules" "$APP_PATH/$kind/run"
	for name in first other; do
		mkdir -p "$APP_PATH/$kind/$name-dir/run"
		sed "s/NAME/get_$name/" "$APP_PATH/shared.noct" \
			> "$APP_PATH/$kind/$name-dir/$name.noct"
		if [ "$kind" = relative ]; then
			given=../$name.noct
		else
			given=$APP_PATH/$kind/$name-dir/$name.noct
		fi
		(cd "$APP_PATH/$kind/$name-dir/run" && "$NOCT" --compile "$given")
		cp "$APP_PATH/$kind/$name-dir/$name.nbc" "$modules/$name.nbc"
	done
	"$NOCT" --compile --app --path="$modules" \
		"$APP_PATH/$kind/run/shared.nap" "$APP_PATH/main.noct"
	for name in first other; do
		if [ "$kind" = relative ]; then
			given=../$name.noct
		else
			given=$APP_PATH/$kind/$name-dir/$name.noct
		fi
		check_no_path "$APP_PATH/$kind/run/shared.nap" "$given"
	done
	for jit in -j0 -j; do
		"$NOCT" "$jit" "$APP_PATH/$kind/run/shared.nap" \
			> "$APP_PATH/$kind/run/shared.out"
		diff -u "$APP_PATH/shared.expected" "$APP_PATH/$kind/run/shared.out"
	done
}

printf '2\n3\n2\n' > "$APP_PATH/shared.expected"
check_shared_app relative
check_shared_app absolute

# A function with an empty body has no bytecode at all without line numbers.
# It must load and return the same as from source at every optimize level.
mkdir "$TMP/empty"
cp "$SUITE_DIR/empty.noct" "$TMP/empty/empty.noct"
(
	cd "$TMP/empty"
	"$NOCT" -j0 empty.noct > expected.out
	grep -x end expected.out >/dev/null
	for level in 0 1 2 3 9; do
		"$NOCT" --compile -O$level empty.noct
		"$NOCT" --compile --app -O$level source.nap empty.noct
		"$NOCT" --compile --app -O$level bytecode.nap empty.nbc
		for jit in -j0 -j; do
			for program in empty.noct empty.nbc source.nap bytecode.nap; do
				"$NOCT" $jit -O$level $program > run.out
				diff -u expected.out run.out
			done
		done
	done
)

# A function without a return value returns the same 0 from source, from
# bytecode and from an application at every optimize level.
mkdir "$TMP/no-return"
cp "$SUITE_DIR/../00-syntax/72-no-return-value.noct" "$TMP/no-return/main.noct"
cp "$SUITE_DIR/../00-syntax/72-no-return-value.noct.out" \
	"$TMP/no-return/expected.out"
(
	cd "$TMP/no-return"
	for level in 0 1 2 3 9; do
		"$NOCT" --compile -O$level main.noct
		"$NOCT" --compile --app -O$level source.nap main.noct
		"$NOCT" --compile --app -O$level bytecode.nap main.nbc
		for jit in -j0 -j; do
			for program in main.noct main.nbc source.nap bytecode.nap; do
				"$NOCT" $jit -O$level $program > run.out
				diff -u expected.out run.out
			done
		done
	done
)

# A link name that does not fit in one metadata line of the bytecode is an
# error with a message, and the longest name that fits still works.
mkdir "$TMP/long"

# Prints a relative source path of exactly the given length.
long_path() {
	path=
	segment=$(printf '%0100d' 0)
	while [ $((${#path} + 101)) -lt $(($1 - 100)) ]; do
		path=$path$segment/
	done
	printf "%s%0$(($1 - ${#path} - 5))d.noct" "$path" 0
}

# Writes a program to a new path of the given length and remembers the path.
write_long() {
	long=$(long_path "$1")
	mkdir -p "$(dirname -- "$long")"
	printf '%s\n' "$2" > "$long"
}

expect_compile_error() {
	if "$NOCT" --compile "$long" > error.log 2>&1; then
		echo "a too long name was compiled: $1" >&2
		exit 1
	fi
	grep -F "$1" error.log >/dev/null
	test ! -e "${long%.noct}.nbc"
}

(
	cd "$TMP/long"

	# "$static.<hex of path>.<hex of name>" is 1023 bytes at 506.
	static='static func f() { return 1; } func main() { print(f()); }'
	write_long 506 "$static"
	"$NOCT" --compile "$long"
	test "$("$NOCT" "${long%.noct}.nbc")" = 1
	write_long 507 "$static"
	expect_compile_error 'Invalid bytecode function name.'

	# "$anon.<path>.<number>" is 1023 bytes at 1015.
	anonymous='func main() { var f = (x) => { return x + 1; }; var g = (x) => { return x + 2; }; print(f(1) * 10 + g(1)); }'
	write_long 1015 "$anonymous"
	"$NOCT" --compile "$long"
	test "$("$NOCT" "${long%.noct}.nbc")" = 23
	write_long 1016 "$anonymous"
	expect_compile_error 'Anonymous function name is too long.'
)

# Compile mode must recognize and explicitly reject accelerator selection.
if "$NOCT" --compile --gpu "$TMP/require/main.noct" \
	> "$TMP/gpu.log" 2>&1; then
	echo 'compile mode accepted --gpu' >&2
	exit 1
fi
grep -F 'GPU acceleration is available only when running Noct source.' \
	"$TMP/gpu.log" >/dev/null

# Detect output-name collisions before creating either mapped output.
cp "$TMP/require/main.noct" "$TMP/collision.noct"
cp "$TMP/require/main.noct" "$TMP/collision.nct"
if "$NOCT" --compile "$TMP/collision.noct" "$TMP/collision.nct" \
	> "$TMP/collision.log" 2>&1; then
	echo 'duplicate mapped output was accepted' >&2
	exit 1
fi
grep -F 'map to the same output' "$TMP/collision.log" >/dev/null
test ! -e "$TMP/collision.nbc"

# An application output must not replace any transitive graph input.
if "$NOCT" --compile --app --path="$MODULES" \
	"$MODULES/leaf.nct" "$TMP/require/main.noct" \
	> "$TMP/app-collision.log" 2>&1; then
	echo 'application output replaced a transitive input' >&2
	exit 1
fi
grep -F 'collides with input' "$TMP/app-collision.log" >/dev/null
cmp "$CASE_DIR/app/require/modules/leaf.nct" "$MODULES/leaf.nct"

# Reject a closure-wide link-name collision before opening the writer.
cp -R "$SUITE_DIR/duplicate" "$TMP/duplicate"
if "$NOCT" --compile --path="$TMP/duplicate/modules" \
	"$TMP/duplicate/main.noct" > "$TMP/duplicate.log" 2>&1; then
	echo 'duplicate closure function was accepted' >&2
	exit 1
fi
grep -F 'Duplicate function in module closure' "$TMP/duplicate.log" \
	>/dev/null
test ! -e "$TMP/duplicate/main.nbc"

echo 'PASS bytecode require and CPU app'
