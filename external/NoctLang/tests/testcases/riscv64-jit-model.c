/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * A model of the riscv64 and riscv32 JITs on a little-endian host.
 *
 * The backend with the pointer size of the host is compiled for the host, and
 * the code it emits is executed by a small RISC-V interpreter that works on
 * the memory of the host and calls the helpers directly.  A 32-bit host has
 * to align 8-byte values to 8 bytes, as riscv32 does.  The model stops the
 * process at
 *  - a load from the JIT code: constants must be built by instructions
 *  - a load or a store off its natural boundary
 *  - an instruction that the model does not know
 *  - a return with a callee-saved register changed
 * The registers that a call may change are destroyed after every helper.
 *
 * With RISCV_MODEL_SELFTEST the file is a program that checks the constant
 * loader and the end of the code area alone.  Without it the file replaces the JIT of the "noct" command.
 */

#include <noct/c89compat.h>
#include <stdint.h>

/* Select the riscv backend of the pointer size on the host. */
#undef NOCT_ARCH_X86
#undef NOCT_ARCH_X86_64
#undef NOCT_ARCH_ARM32
#undef NOCT_ARCH_ARM64
#if UINTPTR_MAX > 0xffffffff
#define NOCT_ARCH_RISCV64
#define XLEN		64
#define LI_MAX		8
#define jit_put_li	jit_put_li64
#else
#define NOCT_ARCH_RISCV32
#define XLEN		32
#define LI_MAX		2
#define jit_put_li	jit_put_li32
#endif

#if defined(RISCV_MODEL_SELFTEST)
#include "jit.c"
#else
#define jit_build	model_backend_build
#include "jit.c"
#undef jit_build
#endif

#include <inttypes.h>
#include <math.h>
#include <pthread.h>

#define MODEL_FUNC_MAX	65536
#define MODEL_CODE_MAX	1024
#define MODEL_STACK	4096
#define MODEL_FILL	((xreg)0x5a5a5a5a5a5a5a5aULL)

/* A register, and the same bits as a signed number. */
typedef uintptr_t xreg;
typedef intptr_t sxreg;

struct model_func {
	const void *bytecode;
	const uint32_t *code;
};

struct model_code {
	uintptr_t top;
	uintptr_t end;
};

typedef bool (*model_helper)(xreg, xreg, xreg, xreg, xreg, xreg, xreg, xreg);

static struct model_code model_code[MODEL_CODE_MAX];
static int model_code_count;

static void
model_fail(const char *what, uintptr_t pc, uint32_t word, xreg value)
{
	fflush(stdout);
	fprintf(stderr, "riscv%d model: %s: pc=%#" PRIxPTR " word=%08x value=%#" PRIxPTR "\n",
		XLEN, what, pc, (unsigned int)word, value);
	abort();
}

/* Tell whether an address is inside the emitted code. */
static bool
model_is_code(uintptr_t addr)
{
	int i;

	for (i = 0; i < model_code_count; i++) {
		if (addr >= model_code[i].top && addr < model_code[i].end)
			return true;
	}
	return false;
}

static void
model_check_access(uintptr_t pc, uint32_t word, xreg addr, uint32_t size, bool load)
{
	if ((addr & (size - 1)) != 0)
		model_fail("misaligned access", pc, word, addr);
	if (load && model_is_code(addr))
		model_fail("load from the code", pc, word, addr);
}

static xreg
model_sext(xreg v, int bits)
{
	return (xreg)((sxreg)(v << (XLEN - bits)) >> (XLEN - bits));
}

/* Tell whether a call may change x[i]: ra, t0-t6 and a0-a7. */
static bool
model_is_caller_saved_x(int i)
{
	return i == 1 || (i >= 5 && i <= 7) || (i >= 10 && i <= 17) || i >= 28;
}

/* Tell whether a call may change f[i]: ft0-ft11 and fa0-fa7. */
static bool
model_is_caller_saved_f(int i)
{
	return i <= 7 || (i >= 10 && i <= 17) || i >= 28;
}

/* Destroy what a helper of the target may destroy, but not its result. */
static void
model_clobber(xreg x[32], float f[32])
{
	int i;

	for (i = 0; i < 32; i++) {
		if (model_is_caller_saved_x(i) && i != 10)
			x[i] = ~MODEL_FILL - (xreg)i;
		if (model_is_caller_saved_f(i))
			f[i] = -12345.0f;
	}
}

/*
 * Run from pc until it reaches end, which is never fetched.
 */
static void
model_run(uintptr_t pc, uintptr_t end, xreg x[32], float f[32])
{
	float fa;
	float fb;
	xreg a;
	xreg b;
	xreg r;
	xreg imm;
	xreg addr;
	uintptr_t next;
	uint32_t w;
	uint32_t rd;
	uint32_t f3;
	uint32_t f7;
	bool taken;

	while (pc != end) {
		if (!model_is_code(pc)) {
			/* A helper: call it and return to ra. */
			if ((x[2] & 15) != 0)
				model_fail("misaligned stack", pc, 0, x[2]);
			x[10] = ((model_helper)pc)(x[10], x[11], x[12], x[13],
						   x[14], x[15], x[16], x[17]);
			pc = x[1];
			model_clobber(x, f);
			continue;
		}
		w = *(const uint32_t *)pc;
		rd = (w >> 7) & 31;
		f3 = (w >> 12) & 7;
		f7 = w >> 25;
		a = x[(w >> 15) & 31];
		b = x[(w >> 20) & 31];
		imm = model_sext(w >> 20, 12);
		next = pc + 4;
		r = x[rd];
		switch (w & 0x7f) {
		case 0x37:	/* LUI */
			r = model_sext(w & 0xfffff000, 32);
			break;
		case 0x17:	/* AUIPC */
			r = pc + model_sext(w & 0xfffff000, 32);
			break;
		case 0x13:	/* OP-IMM */
			if (f3 == 0)
				r = a + imm;
			else if (f3 == 1 && ((w >> 20) & 0xfff) < XLEN)
				r = a << ((w >> 20) & (XLEN - 1));
			else if (f3 == 6)
				r = a | imm;
			else if (f3 == 7)
				r = a & imm;
			else
				model_fail("unknown instruction", pc, w, 0);
			break;
		case 0x1b:	/* ADDIW */
			if (f3 != 0 || XLEN != 64)
				model_fail("unknown instruction", pc, w, 0);
			r = model_sext(a + imm, 32);
			break;
		case 0x33:	/* OP */
			if (f7 == 0 && f3 == 0)
				r = a + b;
			else if (f7 == 0x20 && f3 == 0)
				r = a - b;
			else if (f7 == 0 && f3 == 7)
				r = a & b;
			else if (f7 == 0 && f3 == 6)
				r = a | b;
			else if (f7 == 0 && f3 == 4)
				r = a ^ b;
			else if (XLEN == 32 && f7 == 1 && f3 == 0)
				r = a * b;
			else if (XLEN == 32 && f7 == 0 && f3 == 1)
				r = a << (b & 31);
			else if (XLEN == 32 && f7 == 0 && f3 == 5)
				r = a >> (b & 31);
			else if (XLEN == 32 && f7 == 0x20 && f3 == 5)
				r = (xreg)((sxreg)a >> (b & 31));
			else
				model_fail("unknown instruction", pc, w, 0);
			break;
		case 0x3b:	/* OP-32 */
			if (XLEN != 64)
				model_fail("unknown instruction", pc, w, 0);
			else if (f7 == 0 && f3 == 0)
				r = model_sext(a + b, 32);
			else if (f7 == 0x20 && f3 == 0)
				r = model_sext(a - b, 32);
			else if (f7 == 1 && f3 == 0)
				r = model_sext(a * b, 32);
			else if (f7 == 0 && f3 == 1)
				r = model_sext(a << (b & 31), 32);
			else if (f7 == 0 && f3 == 5)
				r = model_sext((uint32_t)a >> (b & 31), 32);
			else if (f7 == 0x20 && f3 == 5)
				r = (xreg)(sxreg)((int32_t)a >> (b & 31));
			else
				model_fail("unknown instruction", pc, w, 0);
			break;
		case 0x03:	/* LOAD */
			addr = a + imm;
			if (XLEN == 32 && (f3 == 3 || f3 == 6))
				model_fail("unknown instruction", pc, w, 0);
			model_check_access(pc, w, addr, 1u << (f3 & 3), true);
			switch (f3) {
			case 0: r = (xreg)(sxreg)*(int8_t *)addr; break;
			case 1: r = (xreg)(sxreg)*(int16_t *)addr; break;
			case 2: r = (xreg)(sxreg)*(int32_t *)addr; break;
			case 3: r = (xreg)*(uint64_t *)addr; break;
			case 4: r = *(uint8_t *)addr; break;
			case 5: r = *(uint16_t *)addr; break;
			case 6: r = *(uint32_t *)addr; break;
			default: model_fail("unknown instruction", pc, w, 0);
			}
			break;
		case 0x23:	/* STORE */
		case 0x27:	/* FSW */
			addr = a + model_sext((f7 << 5) | rd, 12);
			model_check_access(pc, w, addr, 1u << (f3 & 3), false);
			if ((w & 0x7f) == 0x27 && f3 == 2)
				memcpy((void *)addr, &f[(w >> 20) & 31], 4);
			else if ((w & 0x7f) == 0x23 && ((size_t)1 << f3) <= sizeof(b))
				memcpy((void *)addr, &b, (size_t)1 << f3);
			else
				model_fail("unknown instruction", pc, w, 0);
			break;
		case 0x07:	/* FLW */
			addr = a + imm;
			if (f3 != 2)
				model_fail("unknown instruction", pc, w, 0);
			model_check_access(pc, w, addr, 4, true);
			memcpy(&f[rd], (void *)addr, 4);
			break;
		case 0x53:	/* OP-FP, single */
			fa = f[(w >> 15) & 31];
			fb = f[(w >> 20) & 31];
			switch (f7) {
			case 0x00: f[rd] = fa + fb; break;
			case 0x04: f[rd] = fa - fb; break;
			case 0x08: f[rd] = fa * fb; break;
			case 0x0c: f[rd] = fa / fb; break;
			default: model_fail("unknown instruction", pc, w, 0);
			}
			break;
		case 0x63:	/* BRANCH */
			taken = false;
			switch (f3) {
			case 0: taken = a == b; break;
			case 1: taken = a != b; break;
			case 4: taken = (sxreg)a < (sxreg)b; break;
			case 5: taken = (sxreg)a >= (sxreg)b; break;
			default: model_fail("unknown instruction", pc, w, 0);
			}
			imm = model_sext(((w >> 31) << 12) | (((w >> 7) & 1) << 11) |
					 ((f7 & 0x3f) << 5) | (((w >> 8) & 15) << 1), 13);
			if (taken)
				next = pc + imm;
			break;
		case 0x6f:	/* JAL */
			imm = model_sext(((w >> 31) << 20) | (((w >> 12) & 0xff) << 12) |
					 (((w >> 20) & 1) << 11) | (((w >> 21) & 0x3ff) << 1), 21);
			r = next;
			next = pc + imm;
			break;
		case 0x67:	/* JALR */
			r = next;
			/* Bit 0 is kept: a helper of the host may be at an odd address. */
			next = a + imm;
			break;
		default:
			model_fail("unknown instruction", pc, w, 0);
		}
		if (rd != 0) {
			switch (w & 0x7f) {
			case 0x23: case 0x27: case 0x07: case 0x53: case 0x63:
				break;
			default:
				x[rd] = r;
			}
		}
		pc = next;
	}
}

#if !defined(RISCV_MODEL_SELFTEST)

static struct model_func model_func[MODEL_FUNC_MAX];
static pthread_mutex_t model_lock = PTHREAD_MUTEX_INITIALIZER;

/* Stands for the emitted code in every compiled function. */
static bool
model_enter(struct rt_env *env)
{
	uint64_t stack[MODEL_STACK / 8];
	xreg x[32];
	xreg saved_x[32];
	float f[32];
	float saved_f[32];
	const void *bytecode;
	uintptr_t code;
	size_t i;
	int j;

	bytecode = env->frame->func->bytecode;
	i = ((uintptr_t)bytecode >> 4) % MODEL_FUNC_MAX;
	while (model_func[i].bytecode != bytecode)
		i = (i + 1) % MODEL_FUNC_MAX;
	code = (uintptr_t)model_func[i].code;

	/* Any address outside of the code works as the return address. */
	for (j = 0; j < 32; j++) {
		x[j] = j == 0 ? 0 : MODEL_FILL + (xreg)j;
		f[j] = 1000.0f + (float)j;
	}
	x[1] = (xreg)stack;
	x[2] = (xreg)&stack[MODEL_STACK / 8] & ~(xreg)15;
	x[10] = (xreg)env;
	memcpy(saved_x, x, sizeof(x));
	memcpy(saved_f, f, sizeof(f));
	model_run(code, (uintptr_t)stack, x, f);
	for (j = 0; j < 32; j++) {
		if (!model_is_caller_saved_x(j) && x[j] != saved_x[j])
			model_fail("callee-saved register lost", code, (uint32_t)j, x[j]);
		if (!model_is_caller_saved_f(j) && memcmp(&f[j], &saved_f[j], sizeof(f[j])) != 0)
			model_fail("callee-saved FP register lost", code, (uint32_t)j, 0);
	}
	return x[10] != 0;
}

/* Build by the riscv backend, then hand the code to the model. */
bool
jit_build(struct rt_env *env, struct rt_func *func)
{
	struct rt_jit_slab *slab;
	size_t i;

	if (!model_backend_build(env, func))
		return false;

	pthread_mutex_lock(&model_lock);
	slab = (struct rt_jit_slab *)env->vm->jit_slab_current;
	for (i = 0; i < (size_t)model_code_count; i++) {
		if (model_code[i].top == (uintptr_t)slab->base)
			break;
	}
	if (i == MODEL_CODE_MAX)
		model_fail("too many slabs", 0, 0, 0);
	model_code[i].top = (uintptr_t)slab->base;
	model_code[i].end = (uintptr_t)slab->end;
	if (i == (size_t)model_code_count)
		model_code_count++;

	i = ((uintptr_t)func->bytecode >> 4) % MODEL_FUNC_MAX;
	while (model_func[i].bytecode != NULL && model_func[i].bytecode != func->bytecode)
		i = (i + 1) % MODEL_FUNC_MAX;
	model_func[i].code = (const uint32_t *)(uintptr_t)func->jit_code;
	model_func[i].bytecode = func->bytecode;
	pthread_mutex_unlock(&model_lock);

	func->jit_code = model_enter;
	return true;
}

#else /* !defined(RISCV_MODEL_SELFTEST) */

#define CALL_ARGS	8
#define CALL_ROOM	64

static uint32_t code_area[64];
static int longest;
static unsigned long checked;

/* Emit one constant at a slot of the area, run it, and compare. */
static void
check_li(xreg value, uint32_t slot, uint32_t rd)
{
	struct rt_jit_context ctx;
	xreg x[32];
	float f[32];
	xreg other;
	uint32_t *p;
	uint32_t i;
	bool ok;

	memset(&ctx, 0, sizeof(ctx));
	ctx.code = &code_area[slot];
	ctx.code_end = &code_area[64];
	ok = jit_put_li(&ctx, rd, value);
	if (!ok)
		model_fail("not emitted", 0, 0, value);

	/* Only LUI, AUIPC, OP-IMM and ADDIW may appear. */
	for (p = &code_area[slot]; p != ctx.code; p++) {
		if ((*p & 0x7f) != 0x37 && (*p & 0x7f) != 0x17 &&
		    (*p & 0x7f) != 0x13 && (*p & 0x7f) != 0x1b)
			model_fail("not an arithmetic instruction", (uintptr_t)p, *p, value);
	}
	if ((uint32_t *)ctx.code - &code_area[slot] > longest)
		longest = (int)((uint32_t *)ctx.code - &code_area[slot]);

	other = MODEL_FILL;
	for (i = 0; i < 32; i++)
		x[i] = i == 0 ? 0 : other + i;
	memset(f, 0, sizeof(f));
	model_run((uintptr_t)&code_area[slot], (uintptr_t)ctx.code, x, f);
	for (i = 1; i < 32; i++) {
		if (x[i] != (i == rd ? value : other + i))
			model_fail("wrong value", (uintptr_t)&code_area[slot], i, value);
	}
	checked++;
}

/*
 * Emit a call with arguments into every amount of room, and make sure that
 * nothing is written behind the end.
 */
static void
check_call_room(bool (*visit)(struct rt_jit_context *), const char *what)
{
	uint8_t bytecode[5 + 2 + 2 * CALL_ARGS];
	struct rt_func func;
	struct rt_env *env;
	struct rt_jit_context ctx;
	uint32_t room;
	uint32_t i;
	bool fits;
	bool ok;

	env = calloc(1, sizeof(*env));
	if (env == NULL)
		model_fail("out of memory", 0, 0, 0);
	memset(&func, 0, sizeof(func));
	memset(bytecode, 0, sizeof(bytecode));
	func.bytecode = bytecode;
	func.bytecode_size = sizeof(bytecode);
	func.tmpvar_size = 1;
	bytecode[visit == jit_visit_call_op ? 4 : 6] = CALL_ARGS;

	fits = false;
	for (room = 0; room < CALL_ROOM; room++) {
		for (i = 0; i < 64; i++)
			code_area[i] = 0xa5a5a5a5;
		memset(&ctx, 0, sizeof(ctx));
		ctx.env = env;
		ctx.func = &func;
		ctx.code = code_area;
		ctx.code_end = &code_area[room];
		ok = visit(&ctx);
		for (i = room; i < 64; i++) {
			if (code_area[i] != 0xa5a5a5a5)
				model_fail(what, (uintptr_t)&code_area[i], code_area[i], room);
		}
		if (ok == ctx.code_overflow || (fits && !ok))
			model_fail("overflow not reported", 0, 0, room);
		fits = ok;
	}
	if (!fits)
		model_fail("never fits", 0, 0, 0);
	free(env);
}

int
main(void)
{
	static const xreg step[] = {
		0, 1, 2, 0x7fe, 0x7ff, 0x800, 0x801, 0xfff, 0x1000, 0x1001
	};
	uint64_t seed;
	xreg base;
	xreg delta;
	size_t i;
	uint32_t slot;
	uint32_t bit;
	int sign;

	model_code[0].top = (uintptr_t)code_area;
	model_code[0].end = (uintptr_t)&code_area[64];
	model_code_count = 1;

	check_call_room(jit_visit_call_op, "a call written behind the end");
	check_call_room(jit_visit_thiscall_op, "a method call written behind the end");

	for (slot = 0; slot < 2; slot++) {
		/*
		 * Around every power of two and its negative, from zero and
		 * from the code, which includes 2 GiB to both sides of it.
		 */
		for (bit = 0; bit < XLEN * 4; bit++) {
			base = (xreg)1 << (bit % XLEN);
			if (bit / XLEN % 2 == 1)
				base = 0 - base;
			if (bit / XLEN >= 2)
				base += (xreg)&code_area[slot];
			for (i = 0; i < sizeof(step) / sizeof(step[0]); i++) {
				for (sign = 0; sign < 2; sign++) {
					delta = sign ? 0 - step[i] : step[i];
					check_li(base + delta, slot, REG_T0);
					check_li((xreg)(sxreg)(int32_t)(base + delta), slot, REG_A7);
				}
			}
		}

		/* Bit patterns of every length. */
		seed = 0x9e3779b97f4a7c15ULL;
		for (i = 0; i < 400000; i++) {
			seed ^= seed << 13;
			seed ^= seed >> 7;
			seed ^= seed << 17;
			check_li((xreg)((sxreg)seed >> (i % XLEN)), slot, REG_A2);
			check_li((xreg)seed << (i % XLEN), slot, REG_A2);
			check_li((xreg)(sxreg)(int32_t)seed, slot, REG_A2);
		}
	}

	printf("riscv%d constants: %lu checked, %d instructions at most\n", XLEN, checked, longest);
	return longest <= LI_MAX ? 0 : 1;
}

#endif /* !defined(RISCV_MODEL_SELFTEST) */
