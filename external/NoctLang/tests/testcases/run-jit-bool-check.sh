#!/bin/sh
#
# Static check for BUG-804.
#
# A C helper returns bool.  Under the SysV and MS x64 ABIs and under i386
# cdecl only AL is defined for a bool return value; the upper 24 bits of EAX
# are indeterminate (clang -O0 leaves stale bits there).  The JIT must test
# only AL after calling a helper.  Emitting a 32-bit test of EAX after a helper
# call (cmpl $0,%eax = 83 F8 00, or testl %eax,%eax = 85 C0) mistakes a false
# return for success.  The fixed code emits testb %al,%al; nop (84 C0 90).
#
# This script scans jit-x86_64.c and jit-x86.c.  A 32-bit EAX test is an error
# only when a call instruction was emitted shortly before it, so the int tests
# of jmpif/jmpiffalse (which read a tmpvar and are not preceded by a call) are
# not flagged.
#
# Usage: run-jit-bool-check.sh [src-core-dir]

set -eu

root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
core_dir=${1:-"$root/src/core"}
window=8
status=0

check_file()
{
	file=$1
	min_fixed=$2
	if [ ! -f "$file" ]; then
		echo "FAIL missing $file" >&2
		return 1
	fi
	# Report each 32-bit EAX test that has a call within the previous
	# $window lines.  A call is "IB(0xff); IB(0xd?)" (call *%reg) or
	# "IB(0xe8)" (call rel32).
	bad=$(awk -v window="$window" '
		function lower(s) { return tolower(s) }
		{
			line = lower($0)
			isbad = (line ~ /ib\(0x83\);[ \t]*ib\(0xf8\);[ \t]*ib\(0x00\)/) ||
			        (line ~ /ib\(0x85\);[ \t]*ib\(0xc0\)/)
			if (isbad) {
				for (i = 1; i <= window; i++) {
					p = hist[(NR - i) % window]
					if (NR - i >= 1 && (p ~ /ib\(0xff\);[ \t]*ib\(0xd[0-7]\)/ ||
					    p ~ /ib\(0x41\);[ \t]*ib\(0xff\);[ \t]*ib\(0xd[0-7]\)/ ||
					    p ~ /ib\(0xe8\)/)) {
						printf "%d:%s\n", NR, $0
						break
					}
				}
			}
			hist[NR % window] = line
		}
	' "$file")
	if [ -n "$bad" ]; then
		echo "FAIL $file: 32-bit EAX test after a helper call (bool return is AL only):" >&2
		echo "$bad" >&2
		return 1
	fi
	fixed=$(grep -ciE 'IB\(0x84\);[[:space:]]*IB\(0xc0\);[[:space:]]*IB\(0x90\)' "$file" || true)
	if [ "$fixed" -lt "$min_fixed" ]; then
		echo "FAIL $file: expected at least $min_fixed 'testb %al,%al; nop' checks, found $fixed" >&2
		return 1
	fi
	echo "PASS $file ($fixed AL tests, no EAX test after a call)"
}

check_file "$core_dir/jit-x86_64.c" 24 || status=1
check_file "$core_dir/jit-x86.c" 12 || status=1
exit $status
