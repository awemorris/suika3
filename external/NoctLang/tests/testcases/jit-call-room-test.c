/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (C) 2025, 2026 Awe Morris
 *
 * SPDX-License-Identifier: Zlib
 */

/*
 * The argument table of a call at the end of a code area.
 *
 * Every JIT backend can be compiled for the host and made to emit code, which
 * is never executed here.  A call and a method call with NOCT_ARG_MAX
 * arguments are emitted into every amount of room.  Nothing may be written
 * behind the end, a failure has to be reported as an overflow of the code
 * area, and the code has to hold the argument table as 32-bit numbers in the
 * order of the host.
 */

#include <noct/c89compat.h>
#include <stdint.h>

/* Select the backend under test in place of the one of the host. */
#undef NOCT_ARCH_X86
#undef NOCT_ARCH_X86_64
#undef NOCT_ARCH_ARM32
#undef NOCT_ARCH_ARM64
#undef NOCT_ARCH_MIPS32
#undef NOCT_ARCH_MIPS64
#undef NOCT_ARCH_PPC32
#undef NOCT_ARCH_PPC64
#undef NOCT_ARCH_RISCV32
#undef NOCT_ARCH_RISCV64
#if defined(ROOM_X86)
#define NOCT_ARCH_X86
#define ROOM_STEP	1
#elif defined(ROOM_X86_64)
#define NOCT_ARCH_X86_64
#define ROOM_STEP	1
#elif defined(ROOM_ARM32)
#define NOCT_ARCH_ARM32
#define ROOM_STEP	4
#elif defined(ROOM_ARM64)
#define NOCT_ARCH_ARM64
#define ROOM_STEP	4
#elif defined(ROOM_MIPS32)
#define NOCT_ARCH_MIPS32
#define ROOM_STEP	4
#elif defined(ROOM_MIPS64)
#define NOCT_ARCH_MIPS64
#define ROOM_STEP	4
#elif defined(ROOM_PPC32)
#define NOCT_ARCH_PPC32
#define ROOM_STEP	4
#elif defined(ROOM_PPC64)
#define NOCT_ARCH_PPC64
#define ROOM_STEP	4
#elif defined(ROOM_RISCV32)
#define NOCT_ARCH_RISCV32
#define ROOM_STEP	4
#elif defined(ROOM_RISCV64)
#define NOCT_ARCH_RISCV64
#define ROOM_STEP	4
#else
#error "Select a backend with -DROOM_<ARCH>."
#endif

#include "jit.c"

#define ROOM_MAX	800
#define AREA_SIZE	1024
#define AREA_FILL	0xa5
#define FIRST_ARG	64

typedef bool (*room_visit)(struct rt_jit_context *ctx);

/* The code area, aligned for the backends that store words. */
static union {
	uint64_t align;
	uint8_t byte[AREA_SIZE];
} area;

static bool find_table(const uint8_t *code, int size);
static int check_room(room_visit visit, int head, const char *what);

int
main(void)
{
	int failed;

	/* Emits both kinds of call into every amount of room. */
	failed = check_room(jit_visit_call_op, 4, "call");
	failed |= check_room(jit_visit_thiscall_op, 6, "thiscall");

	/* Reports a failure of either of them. */
	return failed;
}

/* Find the argument table, which is read as numbers of the host. */
static bool
find_table(
	const uint8_t *code,
	int size)
{
	uint32_t number;
	int offset;
	int i;

	/* Compares the numbers from every offset of the code. */
	for (offset = 0; offset + 4 * NOCT_ARG_MAX <= size; offset++) {
		for (i = 0; i < NOCT_ARG_MAX; i++) {
			memcpy(&number, code + offset + 4 * i, sizeof(number));
			if (number != (uint32_t)(FIRST_ARG + i))
				break;
		}
		if (i == NOCT_ARG_MAX)
			return true;
	}

	/* No part of the code holds the table. */
	return false;
}

/* Emit one call into every amount of room of the code area. */
static int
check_room(
	room_visit visit,
	int head,
	const char *what)
{
	uint8_t bytecode[8 + 2 * NOCT_ARG_MAX];
	struct rt_func func;
	struct rt_env *env;
	struct rt_jit_context ctx;
	int room;
	int i;
	int behind;
	int unreported;
	int fits;
	bool table;
	bool ok;

	/*
	 * The operands before the number of arguments are temporary 0; the
	 * arguments are all different.
	 */
	memset(bytecode, 0, sizeof(bytecode));
	bytecode[head] = NOCT_ARG_MAX;
	for (i = 0; i < NOCT_ARG_MAX; i++)
		bytecode[head + 1 + 2 * i + 1] = (uint8_t)(FIRST_ARG + i);

	memset(&func, 0, sizeof(func));
	func.bytecode = bytecode;
	func.bytecode_size = (uint32_t)(head + 1 + 2 * NOCT_ARG_MAX);
	func.tmpvar_size = FIRST_ARG + NOCT_ARG_MAX;

	env = calloc(1, sizeof(*env));
	if (env == NULL) {
		printf("%s: out of memory\n", what);
		return 1;
	}

	/* Emits the call with each amount of room, and looks behind the end. */
	behind = 0;
	unreported = 0;
	fits = 0;
	table = false;
	for (room = 0; room <= ROOM_MAX; room += ROOM_STEP) {
		memset(area.byte, AREA_FILL, sizeof(area.byte));
		memset(&ctx, 0, sizeof(ctx));
		ctx.env = env;
		ctx.func = &func;
		ctx.code_top = area.byte;
		ctx.code = area.byte;
		ctx.code_end = area.byte + room;
		ctx.exception_code = (void *)area.byte;
		if (!rt_jit_context_init_tables(&ctx)) {
			printf("%s: out of memory\n", what);
			return 1;
		}

		ok = visit(&ctx);

		for (i = room; i < AREA_SIZE; i++) {
			if (area.byte[i] != AREA_FILL) {
				behind++;
				break;
			}
		}
		if (!ok && !ctx.code_overflow)
			unreported++;
		if (ok) {
			fits++;
			table = find_table(area.byte, (int)((uint8_t *)ctx.code - area.byte));
		}
		rt_jit_context_dispose_tables(&ctx);
	}

	free(env);

	/* Reports what went wrong. */
	printf("%s: %d rooms written behind the end, %d failures without overflow, "
	       "%d rooms fit, table %s\n",
	       what, behind, unreported, fits, table ? "found" : "not found");
	if (behind != 0 || unreported != 0 || fits == 0 || !table)
		return 1;

	/* The backend passed. */
	return 0;
}
