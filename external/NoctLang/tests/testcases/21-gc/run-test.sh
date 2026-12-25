#!/bin/sh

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
work="$build_dir/test-tmp/21-gc"
mkdir -p "$work"

# A mistake in the collector can turn a program into an endless loop.
limit=
if command -v timeout >/dev/null 2>&1; then
    limit='timeout 60'
fi

# A single-threaded build has no Thread API.
threads=1
if [ -f "$build_dir/CMakeCache.txt" ]; then
    for option in NOCT_ENABLE_MULTITHREAD NOCT_ENABLE_API_THREAD; do
        if ! grep -q "^$option:BOOL=ON\$" "$build_dir/CMakeCache.txt"; then
            threads=0
        fi
    done
fi

# The finalizer case, the moved-path cases, and the file-limit cases open files.
files=1
if [ -f "$build_dir/CMakeCache.txt" ] &&
   ! grep -q '^NOCT_ENABLE_API_FILE:BOOL=ON$' "$build_dir/CMakeCache.txt"; then
    files=0
fi

# The threaded moved-path case and the file-limit case catch errors with
# System.pcall().
system=1
if [ -f "$build_dir/CMakeCache.txt" ] &&
   ! grep -q '^NOCT_ENABLE_API_SYSTEM:BOOL=ON$' "$build_dir/CMakeCache.txt"; then
    system=0
fi

# The listening case needs the HttpServer API.
httpserver=1
if [ -f "$build_dir/CMakeCache.txt" ] &&
   ! grep -q '^NOCT_ENABLE_API_HTTPSERVER:BOOL=ON$' "$build_dir/CMakeCache.txt"; then
    httpserver=0
fi

# A small heap moves the objects through all of the spaces early, fills the
# graduate space, and sends middle-sized containers straight to tenure.
small_heap='--gc-nursery-size=65536 --gc-graduate-size=8192'
small_heap="$small_heap --gc-lop-threshold=4096 --gc-tenure-size=16777216"

# Heaps whose tenure region the live objects nearly fill.
full_heap='--gc-nursery-size=262144 --gc-graduate-size=65536'
full_heap="$full_heap --gc-tenure-size=1114112"
full_graph_heap='--gc-nursery-size=65536 --gc-graduate-size=8192'
full_graph_heap="$full_graph_heap --gc-lop-threshold=4096"

# The small heap with a tenure region that holds the live objects of the
# file-limit cases with room to spare.
roomy_heap="$small_heap --gc-tenure-size=33554432"

cd "$suite_dir"

# Runs one program with both heaps, or with those in $heaps, against its golden
# output.  The first argument names the run, and the second one the log and the
# outputs.
run_case()
{
    run=$1
    name=$2
    program=$3
    expected=$4
    shift 4
    for heap in ${heaps:-default small}; do
        case "$heap" in
        default) heap_options= ;;
        small)   heap_options=$small_heap ;;
        full)    heap_options=$full_heap ;;
        roomy)   heap_options=$roomy_heap ;;
        esac
        out="$work/$name-$run-$heap"
        echo "$name ($heap heap)"
        # shellcheck disable=SC2086
        if ! $limit "$NOCT" "$@" $heap_options "$program" \
                > "$out.out" 2> "$out.err"; then
            echo "$name failed; the end of $out.err:" >&2
            tail -n 5 "$out.err" >&2
            return 1
        fi
        diff "$expected" "$out.out"
    done
}

# Runs the random programs with tenure regions around the size that they need.
# A run may end with the golden output or with an out-of-memory error.  Any
# other end means that a collection ran out of space halfway.
run_full_graphs()
{
    run=$1
    shift
    for seed in 1 2 3 4; do
        echo "05-graph-$seed (full heaps)"
        for size in 688128 786432 983040 1015808 1048576 1114112; do
            out="$work/05-graph-$seed-$run-$size"
            status=0
            # shellcheck disable=SC2086
            $limit "$NOCT" "$@" $full_graph_heap --gc-tenure-size=$size \
                "$work/05-graph-$seed.noct" \
                > "$out.out" 2> "$out.err" || status=$?
            if [ "$status" -eq 0 ] &&
               cmp -s "05-graph-$seed.out" "$out.out"; then
                continue
            fi
            if [ "$status" -eq 1 ] &&
               cat "$out.out" "$out.err" | grep -q 'Out of memory\.$'; then
                continue
            fi
            echo "05-graph-$seed failed with a tenure region of $size:" >&2
            cat "$out.out" "$out.err" | tail -n 5 >&2
            return 1
        done
    done
}

# Runs every case with the given options.
run_cases()
{
    run=$1
    label=$2
    shift 2
    echo "($label)"
    for tc in *.noct; do
        # The finalizer case needs a limit of open files; see below.
        if [ "$tc" = 07-finalizer.noct ]; then
            continue
        fi
        if [ "$files" -eq 0 ] && [ "$tc" = 16-moved-path.noct ]; then
            continue
        fi
        heaps=
        case "$tc" in
        12-*|13-*|14-*) heaps='default small full' ;;
        esac
        run_case "$run" "${tc%.noct}" "$tc" "$tc.out" "$@"
    done
    for seed in 1 2 3 4; do
        run_case "$run" "05-graph-$seed" "$work/05-graph-$seed.noct" \
            "05-graph-$seed.out" "$@"
    done
    run_full_graphs "$run" "$@"
}

# Makes the random programs.
for seed in 1 2 3 4; do
    sed "s/SEED/$seed/;s/STEPS/6000/;s/BIG/300/g;s/GCF/40/" \
        05-graph.noct.in > "$work/05-graph-$seed.noct"
done

echo 'NoctLang GC Tests'
echo

# The three runs are independent, so they run at once; their logs are
# printed afterwards in the usual order.
(set -e; run_cases 1 'Interpreter' -j0) > "$work/log-1" 2>&1 &
pid1=$!
(set -e; run_cases 2 'JIT' -j) > "$work/log-2" 2>&1 &
pid2=$!
(set -e; run_cases 3 'JIT + -O2' -j -O2) > "$work/log-3" 2>&1 &
pid3=$!
status=0
wait "$pid1" || status=1
wait "$pid2" || status=1
wait "$pid3" || status=1
cat "$work/log-1" "$work/log-2" "$work/log-3"
if [ "$status" -ne 0 ]; then
    exit 1
fi

# The cases with four threads fill the processors, so their runs take turns.
run_threads()
{
    name=$1
    steps=$2
    sed "s|WORK|$work|g;s/STEPS/$steps/" "$name.noct.in" > "$work/$name.noct"
    run_case 1 "$name" "$work/$name.noct" "$name.noct.out" -j0
    run_case 2 "$name" "$work/$name.noct" "$name.noct.out" -j
    run_case 3 "$name" "$work/$name.noct" "$name.noct.out" -j -O2
}
if [ "$threads" -eq 1 ]; then
    echo '(Threads: interpreter, JIT, JIT + -O2)'
    run_threads 06-threads 3000
    run_threads 10-threads-resize 20000
    run_threads 11-threads-copy 2000
    if [ "$files" -eq 1 ] && [ "$system" -eq 1 ]; then
        # A few hundred steps move the paths often enough, and the heap check
        # in a checking build takes longer with every step.
        run_threads 16-moved-path-threads 200
    fi
fi

# Runs a program whose open files are all live, which must still end with the
# usual error.
run_limit_full()
{
    run=$1
    shift
    out="$work/15-file-limit-full-$run"
    echo '15-file-limit-full'
    status=0
    $limit "$NOCT" "$@" 15-file-limit-full.noct.in \
        > "$out.out" 2>&1 || status=$?
    if [ "$status" -ne 1 ] || ! grep -q 'Cannot open file' "$out.out"; then
        echo "15-file-limit-full ended with $status:" >&2
        tail -n 5 "$out.out" >&2
        return 1
    fi
}

# A handle that is not finalized keeps its file open.  The limit holds only
# for this subshell.
if [ "$files" -eq 1 ]; then
    echo '(Finalizers: interpreter, JIT, JIT + -O2)'
    (
        set -e
        ulimit -n 40
        run_case 1 07-finalizer 07-finalizer.noct 07-finalizer.noct.out -j0
        run_case 2 07-finalizer 07-finalizer.noct 07-finalizer.noct.out -j
        run_case 3 07-finalizer 07-finalizer.noct 07-finalizer.noct.out -j -O2
    )
    echo '(Open-file limit: interpreter, JIT, JIT + -O2)'
    (
        set -e
        ulimit -n 40
        run_limit_full 1 -j0
        run_limit_full 2 -j
        run_limit_full 3 -j -O2
        heaps='default roomy'
        if [ "$system" -eq 1 ]; then
            sed "s|WORK|$work|g" 15-file-limit.noct.in \
                > "$work/15-file-limit.noct"
            run_case 1 15-file-limit "$work/15-file-limit.noct" \
                15-file-limit.noct.out -j0
            run_case 2 15-file-limit "$work/15-file-limit.noct" \
                15-file-limit.noct.out -j
            run_case 3 15-file-limit "$work/15-file-limit.noct" \
                15-file-limit.noct.out -j -O2
        fi
        if [ "$threads" -eq 1 ]; then
            run_threads 15-file-limit-threads 300
        fi
        if [ "$httpserver" -eq 1 ]; then
            cp 15-file-limit-listen.noct.in "$work/15-file-limit-listen.noct"
            run_case 1 15-file-limit-listen "$work/15-file-limit-listen.noct" \
                15-file-limit-listen.noct.out -j0
            run_case 2 15-file-limit-listen "$work/15-file-limit-listen.noct" \
                15-file-limit-listen.noct.out -j
            run_case 3 15-file-limit-listen "$work/15-file-limit-listen.noct" \
                15-file-limit-listen.noct.out -j -O2
        fi
    )
fi
echo 'All GC tests passed.'
