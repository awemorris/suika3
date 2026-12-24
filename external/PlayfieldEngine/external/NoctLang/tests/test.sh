#!/bin/sh

set -eu

test_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
case_dir="$test_dir/testcases"

show_help()
{
    cat <<'EOF'
Usage: tests/test.sh [command] [arguments]

Main suites:
  all              Run the normal host test suite (default).
  syntax           Parser, language syntax, interpreter and JIT tests.
  cli              Command-line optimization/JIT option tests.
  typing           Type annotations and bytecode metadata.
  typedop          Typed LIR operation generation.
  abce             Array-bounds-check elimination.
  packed-loop      Width-1 Packed loop and JIT register-cache tests.
  hint-accel-cpu   __accel CPU semantics and HIR marker tests.
  optimizer-callback Nullable accelerator optimizer callback tests.
  cse              Common-subexpression elimination.
  simd             SIMD vectorization, fallback and bytecode tests.
  fast             __fast functions, exact shapes and row-major indexing.
  class            Class freezing and top-level declarations.
  scoping          Block scope, let and TDZ behavior.
  require          CLI source-module resolution.
  bytecode-require Standalone .nbc require graph and compatibility tests.
  arg-count [dir]  Bytecode calls with more arguments than allowed.
  thread           Thread API tests.
  thread-stress    Repeat promotion/expansion races (default: 100 times).
  httpserver       HTTP server API tests.
  webapp           Web application framework tests.
  process          Process API tests.
  mmap [build-dir] FileUtil mmap and Packed native-finalizer tests.
  gc [build-dir]   Garbage collector tests; see NOCT_ENABLE_GC_CHECK.
  parallel-analysis Target-neutral loop fact/classification tests.
  accel-plan [dir] Target-neutral accelerator compiler-plan tests.
  accel-rewrite [dir] Transactional accelerator HIR rewrite tests.

Accelerator hardware suites:
  accel-vulkan-plan [dir] Vulkan/shaderc backend plan tests.
  gpu [dir]         Explicit selected-backend hardware execution tests.
  gpu-vulkan [dir] Compatibility alias for the accelerator hardware suite.

Toolchain/integration suites:
  api [build-dir]  Public Regex/File/Term registration test (default: build-static).
  ctrans [dir]     ANSI C translation tests (default: build-static).
  repl [dir]       REPL session tests (default: build-static).
  fma [dir]        FMA helper C test (default: build-debug).
  jit-slab [dir]   JIT slab allocator and retry tests.
  jit-bool         Static check: no 32-bit EAX test after a JIT helper call (BUG-804).
  jit-branch ...   Long-branch test; arguments are [emulator ...] noct.
  jit-riscv [dir]  RISC-V JIT in a model on the host, without RISC-V tools.
  jit-riscv-li [dir] RISC-V JIT constants on the target; see CC and RUNNER.
  jit-room [dir]   Call arguments at the end of the code, every JIT backend.
  beui [dir]       Independent BeUI platform/core host tests.
  elisp            Emacs Lisp translation tests.

Cross-architecture suites:
  multiarch        Build and run available targets from multiarch.noct via QEMU.
  simd-qemu ...    Run SIMD tiers: ARCH NOCT_BINARY [SYSROOT].

Environment variables such as NOCT, CC, QEMU and QEMU_CPU are passed to
the concrete scripts in tests/testcases/.  Relative build directories are
resolved from the repository root.  The Vulkan hardware suite is explicit
and is never run by the normal host suite.
EOF
}

run_script()
{
    script=$1
    shift
    cd "$case_dir"
    exec sh "./$script" "$@"
}

command=${1:-all}
if [ "$#" -gt 0 ]; then
    shift
fi

case "$command" in
help|-h|--help) show_help ;;
all)             exec sh "$test_dir/run-all.sh" "$@" ;;
syntax)          run_script 00-syntax/run-test.sh "$@" ;;
cli)             run_script 01-cli-options/run-test.sh "$@" ;;
typing)          run_script 02-typing/run-test.sh "$@" ;;
typedop)         run_script 03-typedop/run-test.sh "$@" ;;
abce)            run_script 04-abce/run-test.sh "$@" ;;
packed-loop)     run_script 05-packed-loop/run-test.sh "$@" ;;
hint-accel-cpu)  run_script 06-hint-accel-cpu/run-test.sh "$@" ;;
optimizer-callback) run_script 07-optimizer-callback/run-test.sh "$@" ;;
cse)             run_script 08-cse/run-test.sh "$@" ;;
simd)            run_script 10-simd/run-test.sh "$@" ;;
fast)            run_script 11-fast/run-test.sh "$@" ;;
class)           run_script 12-class/run-test.sh "$@" ;;
scoping)         run_script 13-scoping/run-test.sh "$@" ;;
require)         run_script 14-require/run-test.sh "$@" ;;
bytecode-require) run_script 15-bytecode-require/run-test.sh "$@" ;;
arg-count)       run_script run-bytecode-arg-count.sh "$@" ;;
thread)          run_script 16-thread/run-test.sh "$@" ;;
thread-stress)   run_script run-thread-stress.sh "$@" ;;
httpserver)      run_script 17-httpserver/run-test.sh "$@" ;;
webapp)          run_script 18-webapp/run-test.sh "$@" ;;
process)         run_script 19-process/run-test.sh "$@" ;;
mmap)            run_script 20-fileutil-mmap/run-test.sh "$@" ;;
gc)              run_script 21-gc/run-test.sh "$@" ;;
parallel-analysis) run_script 09-parallel-analysis/run-test.sh "$@" ;;
accel-plan)      run_script run-plan-accel.sh "$@" ;;
accel-rewrite)   run_script run-rewrite-accel.sh "$@" ;;
accel-vulkan-plan) run_script run-vulkan-accel-plan.sh "$@" ;;
gpu|gpu-vulkan)  run_script run-gpu-vulkan.sh "$@" ;;
api)             run_script run-api.sh "$@" ;;
ctrans)          run_script run-ctrans.sh "$@" ;;
repl)            run_script run-repl.sh "$@" ;;
fma)             run_script run-fma-helper.sh "$@" ;;
jit-slab)        run_script run-jit-slab.sh "$@" ;;
jit-bool)        run_script run-jit-bool-check.sh "$@" ;;
jit-branch)      run_script run-jit-long-branch.sh "$@" ;;
jit-riscv)       run_script run-riscv64-jit-model.sh "$@" ;;
jit-riscv-li)    run_script run-riscv-li.sh "$@" ;;
jit-room)        run_script run-jit-call-room.sh "$@" ;;
beui)            run_script run-beui.sh "$@" ;;
elisp)           run_script run-elisp.sh "$@" ;;
multiarch)       run_script run-multiarch.sh "$@" ;;
simd-qemu)       run_script run-simd-qemu.sh "$@" ;;
*)
    echo "Unknown test command: $command" >&2
    echo "Run '$0 help' for the command list." >&2
    exit 2
    ;;
esac
