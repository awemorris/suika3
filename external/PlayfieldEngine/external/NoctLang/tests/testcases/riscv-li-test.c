/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * Runs the constant loader of the riscv32 or riscv64 JIT on the target.
 *
 * Every constant is emitted as a function that returns it, called, and
 * compared.  The code may hold LUI, AUIPC, OP-IMM and OP-IMM-32 only: a load
 * would mean that the constant is kept in the code.
 */

#include "jit.c"

#include <stdint.h>
#include <sys/mman.h>

#if defined(NOCT_ARCH_RISCV64)
#define put_li	jit_put_li64
#define LI_MAX	8
#else
#define put_li	jit_put_li32
#define LI_MAX	2
#endif

static uint32_t *area;
static uint32_t *area_end;
static int longest;
static unsigned long checked;
static unsigned long failed;

static void
check(uintptr_t value)
{
	struct rt_jit_context ctx;
	uint32_t *p;
	uintptr_t got;
	uint32_t op;
	int length;

	memset(&ctx, 0, sizeof(ctx));
	ctx.code = area;
	ctx.code_end = area_end;
	if (!put_li(&ctx, REG_A0, value)) {
		failed++;
		return;
	}
	length = (int)((uint32_t *)ctx.code - area);
	if (length > longest)
		longest = length;

	for (p = area; p != ctx.code; p++) {
		op = *p & 0x7f;
		if (op != 0x37 && op != 0x17 && op != 0x13 && op != 0x1b) {
			printf("%#lx: instruction %08x\n", (unsigned long)value, (unsigned int)*p);
			failed++;
			return;
		}
	}
	if (!jit_put_jalr(&ctx, REG_ZERO, 0, REG_RA)) {
		failed++;
		return;
	}

	__builtin___clear_cache((char *)area, (char *)ctx.code);
	got = ((uintptr_t (*)(void))(void *)area)();
	if (got != value) {
		printf("%#lx: got %#lx\n", (unsigned long)value, (unsigned long)got);
		failed++;
	}
	checked++;
}

int
main(void)
{
	uintptr_t base;
	uint64_t seed;
	int bits;
	int bit;
	int delta;
	int i;

	area = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (area == MAP_FAILED)
		return 1;
	area_end = area + 1024;

	/* Around every power of two and its negative, and around the code. */
	bits = (int)sizeof(uintptr_t) * 8;
	for (bit = 0; bit < bits; bit++) {
		base = (uintptr_t)1 << bit;
		for (delta = -0x1001; delta <= 0x1001; delta++) {
			if ((delta & 0x7ff) > 2 && (delta & 0x7ff) < 0x7fe)
				continue;
			check(base + (uintptr_t)(intptr_t)delta);
			check((uintptr_t)0 - base + (uintptr_t)(intptr_t)delta);
			check((uintptr_t)area + base + (uintptr_t)(intptr_t)delta);
			check((uintptr_t)area - base + (uintptr_t)(intptr_t)delta);
		}
	}

	/* Bit patterns of every length. */
	seed = 0x9e3779b97f4a7c15ULL;
	for (i = 0; i < 20000; i++) {
		seed ^= seed << 13;
		seed ^= seed >> 7;
		seed ^= seed << 17;
		check((uintptr_t)((intptr_t)seed >> (i % bits)));
		check((uintptr_t)seed << (i % bits));
	}

	printf("riscv%d constants: %lu checked, %lu failed, %d instructions at most\n",
	       bits, checked, failed, longest);
	return failed == 0 && longest <= LI_MAX ? 0 : 1;
}
