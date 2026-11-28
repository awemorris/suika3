/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * JIT (common): Just-In-Time native code generation
 */

#include <noct/c89compat.h>

#include "jit-x86.c"
#include "jit-x86_64.c"
#include "jit-arm32.c"
#include "jit-arm64.c"
#include "jit-mips32.c"
#include "jit-mips64.c"
#include "jit-ppc32.c"
#include "jit-ppc64.c"
#include "jit-riscv32.c"
#include "jit-riscv64.c"

/* Disable JIT on targets without an architecture implementation. */
#if defined(NOCT_USE_JIT)
#if !defined(NOCT_ARCH_X86) && !defined(NOCT_ARCH_X86_64) && \
    !defined(NOCT_ARCH_ARM32) && !defined(NOCT_ARCH_ARM64) && \
    !defined(NOCT_ARCH_MIPS32) && !defined(NOCT_ARCH_MIPS64) && \
    !defined(NOCT_ARCH_PPC32) && !defined(NOCT_ARCH_PPC64) && \
    !defined(NOCT_ARCH_RISCV32) && !defined(NOCT_ARCH_RISCV64)
#undef NOCT_USE_JIT
#endif
#endif

/*
 * Architecture Independent
 *
 * Scalar JIT support is independent of the optimizer.  Optimizer-owned
 * vector, packed-loop, and register-cache metadata is guarded separately.
 */
#if defined(NOCT_USE_JIT) && \
      (                               \
        defined(NOCT_ARCH_X86)     || \
        defined(NOCT_ARCH_X86_64)  || \
        defined(NOCT_ARCH_ARM32)   || \
        defined(NOCT_ARCH_ARM64)   || \
        defined(NOCT_ARCH_MIPS32)  || \
        defined(NOCT_ARCH_MIPS64)  || \
        defined(NOCT_ARCH_PPC32)   || \
        defined(NOCT_ARCH_PPC64)   || \
        defined(NOCT_ARCH_RISCV32) || \
        defined(NOCT_ARCH_RISCV64)    \
      )

#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#if defined(_WIN32)
#include <windows.h>		/* VirtualAlloc(), VirtualProtect(), VirtualFree() */
#elif defined(NOCT_TARGET_DOS)
#include <dos.h>
#include <i86.h>
#elif defined(NOCT_TARGET_POSIX)
#include <errno.h>		/* errno */
#include <sys/mman.h>		/* mmap(), mprotect(), munmap() */
#include <unistd.h>		/* sysconf() */
#endif

/* Forward declaration. */
static bool jit_debug_enabled(void);
static void jit_debug_memory(const char *operation, size_t size, bool success, unsigned long error);
static size_t jit_page_size(void);
static size_t jit_align_up(size_t value, size_t alignment);
static bool jit_slab_allocate(struct rt_env *env, size_t requested_size, struct rt_jit_slab **result);
#if defined(NOCT_USE_OPTIMIZER)
static uint32_t jit_apply_simd_max(uint32_t detected);
#endif

/*
 * Return the per-VM JIT code reservation size.
 *
 * Falls back to JIT_CODE_MAX when unconfigured or out of bounds.
 */
size_t
rt_jit_get_code_size(
	struct rt_env *env)
{
	size_t size;

	/* Read the configured JIT code size and clamp it to the maximum. */
	size = env->vm->config.jit_code_size;
	if (size == 0 || size > JIT_CODE_MAX)
		size = JIT_CODE_MAX;

	/* Succeeded: returns the effective JIT reservation size. */
	return size;
}

#if defined(NOCT_USE_OPTIMIZER) && \
    (defined(NOCT_ARCH_X86_64) || defined(NOCT_ARCH_ARM64))
/*
 * Read a big-endian 16-bit integer from bytecode.
 *
 * Used by the Packed-loop scanner to decode operands without advancing ctx->lpc.
 */
uint16_t
rt_jit_ploop_read_u16(
	const uint8_t *p)
{
	/* Combine the two big-endian bytes into a 16-bit value. */
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

/*
 * Read a big-endian 32-bit integer from bytecode.
 *
 * Used by the Packed-loop scanner to decode 32-bit immediate operands.
 */
uint32_t
rt_jit_ploop_read_u32(
	const uint8_t *p)
{
	/* Combine the four big-endian bytes into a 32-bit value. */
	return ((uint32_t)p[0] << 24) |
	       ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) |
	       (uint32_t)p[3];
}

/*
 * Record a Packed-loop rejection reason and return false.
 *
 * Diagnostic dumps inspect packed_loop_reject_reason when a loop is declined.
 */
bool
rt_jit_ploop_reject(
	struct rt_jit_context *ctx,
	const char *reason)
{
	/* Store the rejection reason for diagnostics. */
	ctx->packed_loop_reject_reason = reason;

	/* Report that the Packed-loop region was rejected. */
	return false;
}

/*
 * Register a Packed-loop base temporary and its element scale.
 *
 * Rejects the region if a base is used with conflicting scales or more than
 * three distinct bases are referenced.
 */
bool
rt_jit_ploop_add_base(
	struct rt_jit_context *ctx,
	uint16_t base,
	int scale)
{
	int i;

	/* Search the existing base slots for a match or an empty slot. */
	for (i = 0; i < 3; i++) {
		if (ctx->packed_loop_base_tmp[i] == (int)base) {
			if (ctx->packed_loop_base_scale[i] != scale)
				return rt_jit_ploop_reject(ctx, "mixed-base-scale");

			/* Succeeded: matching base and scale are already recorded. */
			return true;
		}

		if (ctx->packed_loop_base_tmp[i] < 0) {
			ctx->packed_loop_base_tmp[i] = (int)base;
			ctx->packed_loop_base_scale[i] = scale;

			/* Succeeded: recorded the new Packed-loop base. */
			return true;
		}
	}

	/* Reject when the region exceeds the three-base slot limit. */
	return rt_jit_ploop_reject(ctx, "too-many-bases");
}

/*
 * Return whether a temporary aliases the Packed-loop induction variable.
 *
 * Checks the active alias table maintained during region scanning.
 */
bool
rt_jit_ploop_is_index_alias(
	struct rt_jit_context *ctx,
	int tmp)
{
	int i;

	/* Scan the index alias table for tmp. */
	for (i = 0; i < ctx->packed_loop_index_alias_count; i++) {
		if (ctx->packed_loop_index_alias[i] == (uint16_t)tmp)
			return true;
	}

	/* Not an active index alias. */
	return false;
}

/*
 * Look up the induction-variable displacement for a temporary alias.
 *
 * Stores the displacement in *disp when tmp is found in the alias table.
 */
bool
rt_jit_ploop_index_alias_disp(
	struct rt_jit_context *ctx,
	int tmp,
	int32_t *disp)
{
	int i;

	/* Scan the index alias table and return the stored displacement. */
	for (i = 0; i < ctx->packed_loop_index_alias_count; i++) {
		if (ctx->packed_loop_index_alias[i] == (uint16_t)tmp) {
			*disp = ctx->packed_loop_index_alias_disp[i];

			/* Succeeded: *disp holds the alias displacement. */
			return true;
		}
	}

	/* Temporary is not an index alias. */
	return false;
}

/*
 * Remove a temporary from the Packed-loop index alias set.
 *
 * Preserves slot 0, which holds the canonical induction variable itself.
 */
void
rt_jit_ploop_remove_index_alias(
	struct rt_jit_context *ctx,
	int tmp)
{
	int i;

	/* Swap-remove any matching derived alias while keeping slot 0 intact. */
	for (i = 1; i < ctx->packed_loop_index_alias_count; i++) {
		if (ctx->packed_loop_index_alias[i] == (uint16_t)tmp) {
			ctx->packed_loop_index_alias[i] = ctx->packed_loop_index_alias[--ctx->packed_loop_index_alias_count];
			ctx->packed_loop_index_alias_disp[i] = ctx->packed_loop_index_alias_disp[ctx->packed_loop_index_alias_count];
			return;
		}
	}
}

/*
 * Add a temporary as an index alias with a constant displacement.
 *
 * Updates the displacement if tmp is already present, or appends a new entry.
 */
bool
rt_jit_ploop_add_index_alias_disp(
	struct rt_jit_context *ctx,
	int tmp,
	int32_t disp)
{
	int i;

	/* Update an existing alias entry if tmp is already tracked. */
	for (i = 0; i < ctx->packed_loop_index_alias_count; i++) {
		if (ctx->packed_loop_index_alias[i] == (uint16_t)tmp) {
			ctx->packed_loop_index_alias_disp[i] = disp;

			/* Succeeded: updated the existing index alias. */
			return true;
		}
	}

	/* Reject if the fixed-size index alias table is full. */
	if (ctx->packed_loop_index_alias_count >= (int)(sizeof(ctx->packed_loop_index_alias) / sizeof(ctx->packed_loop_index_alias[0])))
		return rt_jit_ploop_reject(ctx, "index-alias-overflow");

	/* Append the new index alias and its displacement. */
	ctx->packed_loop_index_alias[ctx->packed_loop_index_alias_count] = (uint16_t)tmp;
	ctx->packed_loop_index_alias_disp[ctx->packed_loop_index_alias_count] = disp;
	ctx->packed_loop_index_alias_count++;

	/* Succeeded: added the new index alias. */
	return true;
}

/*
 * Add a temporary as an index alias with zero displacement.
 *
 * Convenience wrapper around rt_jit_ploop_add_index_alias_disp().
 */
bool
rt_jit_ploop_add_index_alias(
	struct rt_jit_context *ctx,
	int tmp)
{
	bool ok;

	/* Register the alias with zero displacement. */
	ok = rt_jit_ploop_add_index_alias_disp(ctx, tmp, 0);
	if (!ok)
		return false;

	/* Succeeded: registered the zero-displacement index alias. */
	return true;
}

/*
 * Resolve a temporary to its root Packed-loop base temporary.
 *
 * Returns tmp unchanged when no base alias is recorded.
 */
int
rt_jit_ploop_resolve_base(
	struct rt_jit_context *ctx,
	int tmp)
{
	int i;

	/* Search from most recent to oldest to resolve the base alias. */
	for (i = ctx->packed_loop_base_alias_count - 1; i >= 0; i--) {
		if (ctx->packed_loop_base_alias_tmp[i] == (uint16_t)tmp)
			return ctx->packed_loop_base_alias_root[i];
	}

	/* Succeeded: tmp is its own root base. */
	return tmp;
}

/*
 * Remove a temporary from the Packed-loop base alias set.
 *
 * Uses swap-removal to keep the active alias array compact.
 */
void
rt_jit_ploop_remove_base_alias(
	struct rt_jit_context *ctx,
	int tmp)
{
	int i;

	/* Find and swap-remove tmp from the base alias table. */
	for (i = 0; i < ctx->packed_loop_base_alias_count; i++) {
		if (ctx->packed_loop_base_alias_tmp[i] == (uint16_t)tmp) {
			ctx->packed_loop_base_alias_tmp[i] = ctx->packed_loop_base_alias_tmp[--ctx->packed_loop_base_alias_count];
			ctx->packed_loop_base_alias_root[i] = ctx->packed_loop_base_alias_root[ctx->packed_loop_base_alias_count];
			return;
		}
	}
}

/*
 * Record a base alias mapping from dst to src.
 *
 * Resolves src to its root base before recording the mapping.
 */
bool
rt_jit_ploop_set_base_alias(
	struct rt_jit_context *ctx,
	int dst,
	int src)
{
	int root;

	/* Resolve src to its root base and clear any prior mapping for dst. */
	root = rt_jit_ploop_resolve_base(ctx, src);
	rt_jit_ploop_remove_base_alias(ctx, dst);

	/* Reject if the fixed-size base alias table is full. */
	if (ctx->packed_loop_base_alias_count >= (int)(sizeof(ctx->packed_loop_base_alias_tmp) / sizeof(ctx->packed_loop_base_alias_tmp[0])))
		return rt_jit_ploop_reject(ctx, "base-alias-overflow");

	/* Record the new base alias mapping. */
	ctx->packed_loop_base_alias_tmp[ctx->packed_loop_base_alias_count] = (uint16_t)dst;
	ctx->packed_loop_base_alias_root[ctx->packed_loop_base_alias_count] = (uint16_t)root;
	ctx->packed_loop_base_alias_count++;

	/* Succeeded: base alias mapping is recorded. */
	return true;
}

/*
 * Record a read of a temporary within a Packed-loop region.
 *
 * Marks upward-exposed uses so loop-carried scalars can be detected.
 */
void
rt_jit_ploop_note_use(
	struct rt_jit_context *ctx,
	int tmp)
{
	/*
	 * gpr_tmp_dirty/range_valid are scratch bitsets during the grammar scan.
	 * They are reset by the backend before register allocation starts.
	 */
	if (tmp >= 0 &&
	    (uint32_t)tmp < ctx->func->tmpvar_size &&
	    ctx->gpr_tmp_dirty[tmp] == 0)
		ctx->gpr_range_valid[tmp] = 1;
}

/*
 * Record a definition of a temporary within a Packed-loop region.
 *
 * Marks the temporary as written inside the loop body.
 */
void
rt_jit_ploop_note_def(
	struct rt_jit_context *ctx,
	int tmp)
{
	/* Mark valid temporaries as defined in this scan. */
	if (tmp >= 0 && (uint32_t)tmp < ctx->func->tmpvar_size)
		ctx->gpr_tmp_dirty[tmp] = 1;
}

/*
 * Return whether any scalar temporary is loop-carried in the region.
 *
 * A temporary that is both read before definition and written in the body is
 * loop-carried.
 */
bool
rt_jit_ploop_has_loop_carried_scalar(
	struct rt_jit_context *ctx)
{
	uint32_t i;

	/* Check whether any temporary has both upward-exposed use and def. */
	for (i = 0; i < ctx->func->tmpvar_size; i++) {
		if (ctx->gpr_tmp_dirty[i] != 0 &&
		    ctx->gpr_range_valid[i] != 0)
			return true;
	}

	/* No loop-carried scalar temporaries found. */
	return false;
}

/*
 * Count a read of a temporary for register-cache liveness.
 *
 * Tracks total uses and address-only uses against the defining LIR-PC.
 */
void
rt_jit_ploop_count_use(
	struct rt_jit_context *ctx,
	int tmp,
	bool address_only)
{
	uint32_t def;

	/* Ignore out-of-range temporary indices. */
	if (tmp < 0 || (uint32_t)tmp >= ctx->func->tmpvar_size)
		return;

	/* Ignore temporaries with no recorded definition inside the region. */
	def = ctx->packed_def_lpc[tmp];
	if (def == UINT32_MAX || def >= ctx->func->bytecode_size)
		return;

	/* Increment total use count and address-only use count if applicable. */
	ctx->packed_lpc_use_count[def]++;
	if (address_only)
		ctx->packed_lpc_address_use_count[def]++;
}

/*
 * Scan a Packed-loop region for register-cache eligibility.
 *
 * Verifies the closed opcode grammar, tracks index and base aliases, and
 * records elidable address arithmetic.
 */
bool
rt_jit_scan_packed_loop(
	struct rt_jit_context *ctx,
	bool reject_loop_carried)
{
	uint32_t p;
	uint32_t body_lpc;
	uint32_t size;
	uint16_t base;
	uint16_t ofs;
	uint16_t dst;
	uint16_t src1;
	uint16_t src2;
	uint16_t value;
	uint8_t op;
	int scale;
	int inc_count;
	uint32_t i;
	bool address_expr;
	int64_t disp;
	int factor;
#ifdef DEBUG_DUMP
	unsigned accesses;
	unsigned elided;
	uint32_t q;
#endif

	/* Initialize rejection reason and verify scratch storage. */
	ctx->packed_loop_reject_reason = "none";
	if (ctx->gpr_tmp_dirty == NULL || ctx->gpr_range_valid == NULL)
		return rt_jit_ploop_reject(ctx, "analysis-storage");

	/* Clear per-temporary loop-carried analysis bitsets. */
	for (i = 0; i < ctx->func->tmpvar_size; i++) {
		ctx->gpr_tmp_dirty[i] = 0;
		ctx->gpr_range_valid[i] = 0;
	}

	/* Reset base slots, index aliases, and base aliases. */
	ctx->packed_loop_base_tmp[0] = -1;
	ctx->packed_loop_base_tmp[1] = -1;
	ctx->packed_loop_base_tmp[2] = -1;
	ctx->packed_loop_base_scale[0] = 0;
	ctx->packed_loop_base_scale[1] = 0;
	ctx->packed_loop_base_scale[2] = 0;
	ctx->packed_loop_index_alias_count = 1;
	ctx->packed_loop_index_alias[0] = (uint16_t)ctx->packed_loop_index_tmp;
	ctx->packed_loop_index_alias_disp[0] = 0;
	ctx->packed_loop_base_alias_count = 0;

	/* Clear per-temporary and per-LIR-PC analysis tables. */
	memset(ctx->packed_index_valid, 0, ctx->func->tmpvar_size);
	memset(ctx->packed_const_valid, 0, ctx->func->tmpvar_size);
	memset(ctx->packed_access_valid, 0, ctx->func->bytecode_size);
	memset(ctx->packed_elide_lpc, 0, ctx->func->bytecode_size);
	memset(ctx->packed_lpc_use_count, 0, ctx->func->bytecode_size * sizeof(*ctx->packed_lpc_use_count));
	memset(ctx->packed_lpc_address_use_count, 0, ctx->func->bytecode_size * sizeof(*ctx->packed_lpc_address_use_count));

	/* Mark all temporaries as having no definition in the region yet. */
	for (i = 0; i < ctx->func->tmpvar_size; i++)
		ctx->packed_def_lpc[i] = UINT32_MAX;

	/* Seed the induction variable with zero displacement. */
	ctx->packed_index_valid[ctx->packed_loop_index_tmp] = 1;
	ctx->packed_index_disp[ctx->packed_loop_index_tmp] = 0;

	/* Walk instructions from the loop body start to its closing OP_SUBJNZ. */
	body_lpc = ctx->lpc;
	p = body_lpc;
	inc_count = 0;
	while (p < ctx->func->bytecode_size) {
		op = ctx->func->bytecode[p];
		size = 0;
		base = 0xffffu;
		scale = 0;

		/* Validate and record the effect of each opcode in the region. */
		switch (op) {
		case OP_LINEINFO:
			if (p + 5 > ctx->func->bytecode_size)
				return rt_jit_ploop_reject(ctx, "malformed-region");

			size = 5;
			break;
		case OP_MATERIALIZE_TYPE:
			/*
			 * A fixed-type tag materialization does not
			 * read or change the cached payload. Keep it
			 * in the packed-loop region.
			 */
			if (p + 4 > ctx->func->bytecode_size)
				return rt_jit_ploop_reject(ctx, "malformed-region");

			dst = rt_jit_ploop_read_u16(&ctx->func->bytecode[p + 1]);
			if (dst >= ctx->func->tmpvar_size ||
			    (ctx->func->bytecode[p + 3] != NOCT_VALUE_INT &&
			     ctx->func->bytecode[p + 3] != NOCT_VALUE_LONG &&
			     ctx->func->bytecode[p + 3] != NOCT_VALUE_FLOAT &&
			     ctx->func->bytecode[p + 3] != NOCT_VALUE_DOUBLE))
				return rt_jit_ploop_reject(ctx, "malformed-region");

			size = 4;
			break;
		case OP_ASSIGN:
			if (p + 5 > ctx->func->bytecode_size)
				return rt_jit_ploop_reject(ctx, "malformed-region");

			size = 5;
			dst = rt_jit_ploop_read_u16(&ctx->func->bytecode[p + 1]);
			src1 = rt_jit_ploop_read_u16(&ctx->func->bytecode[p + 3]);
			rt_jit_ploop_note_use(ctx, src1);
			if (dst == (uint16_t)ctx->packed_loop_index_tmp ||
			    dst == (uint16_t)ctx->packed_loop_remaining_tmp)
				return rt_jit_ploop_reject(ctx, "index-escape");

			if (ctx->packed_index_valid[src1]) {
				ctx->packed_index_valid[dst] = 1;
				ctx->packed_index_disp[dst] = ctx->packed_index_disp[src1];

				if (!rt_jit_ploop_add_index_alias_disp(ctx, dst, ctx->packed_index_disp[dst]))
					return false;

				ctx->packed_elide_lpc[p] = 1;
				rt_jit_ploop_count_use(ctx, src1, true);
			} else {
				rt_jit_ploop_count_use(ctx, src1, false);
				ctx->packed_index_valid[dst] = 0;
				rt_jit_ploop_remove_index_alias(ctx, dst);
			}

			ctx->packed_const_valid[dst] = ctx->packed_const_valid[src1];
			if (ctx->packed_const_valid[src1])
				ctx->packed_const_value[dst] = ctx->packed_const_value[src1];

			if (!rt_jit_ploop_set_base_alias(ctx, dst, src1))
				return false;

			ctx->packed_def_lpc[dst] = p;
			rt_jit_ploop_note_def(ctx, dst);
			break;
		case OP_ICONST:
			if (p + 7 > ctx->func->bytecode_size)
				return rt_jit_ploop_reject(ctx, "malformed-region");

			size = 7;
			dst = rt_jit_ploop_read_u16(&ctx->func->bytecode[p + 1]);
			ctx->packed_def_lpc[dst] = p;
			if (dst == (uint16_t)ctx->packed_loop_index_tmp ||
			    dst == (uint16_t)ctx->packed_loop_remaining_tmp)
				return rt_jit_ploop_reject(ctx, "index-escape");

			rt_jit_ploop_remove_index_alias(ctx, dst);
			ctx->packed_index_valid[dst] = 0;
			ctx->packed_const_valid[dst] = 1;
			ctx->packed_const_value[dst] = (int32_t)rt_jit_ploop_read_u32(&ctx->func->bytecode[p + 3]);
			rt_jit_ploop_remove_base_alias(ctx, dst);
			rt_jit_ploop_note_def(ctx, dst);
			break;
		case OP_PLOAD8U:
		case OP_PLOAD8S:
		case OP_PLOAD16U:
		case OP_PLOAD16S:
		case OP_PLOAD32:
			if (p + 7 > ctx->func->bytecode_size)
				return rt_jit_ploop_reject(ctx, "malformed-region");

			size = 7;
			base = (uint16_t)rt_jit_ploop_resolve_base(ctx, rt_jit_ploop_read_u16(&ctx->func->bytecode[p + 3]));
			ofs = rt_jit_ploop_read_u16(&ctx->func->bytecode[p + 5]);
			if (!ctx->packed_index_valid[ofs])
				return rt_jit_ploop_reject(ctx, "index-escape");

			ctx->packed_access_valid[p] = 1;
			ctx->packed_access_disp[p] = ctx->packed_index_disp[ofs];
			rt_jit_ploop_count_use(ctx, ofs, true);
			dst = rt_jit_ploop_read_u16(&ctx->func->bytecode[p + 1]);
			rt_jit_ploop_remove_index_alias(ctx, dst);
			ctx->packed_index_valid[dst] = 0;
			ctx->packed_const_valid[dst] = 0;
			rt_jit_ploop_remove_base_alias(ctx, dst);
			ctx->packed_def_lpc[dst] = p;
			rt_jit_ploop_note_def(ctx, dst);
			scale = op == OP_PLOAD32 ? 4 :
				op == OP_PLOAD16U || op == OP_PLOAD16S ? 2 : 1;
			break;
		case OP_PSTORE8:
		case OP_PSTORE16:
		case OP_PSTORE32:
			if (p + 7 > ctx->func->bytecode_size)
				return rt_jit_ploop_reject(ctx, "malformed-region");

			size = 7;
			base = (uint16_t)rt_jit_ploop_resolve_base(ctx, rt_jit_ploop_read_u16(&ctx->func->bytecode[p + 1]));
			ofs = rt_jit_ploop_read_u16(&ctx->func->bytecode[p + 3]);
			if (!ctx->packed_index_valid[ofs])
				return rt_jit_ploop_reject(ctx, "index-escape");

			ctx->packed_access_valid[p] = 1;
			ctx->packed_access_disp[p] = ctx->packed_index_disp[ofs];
			rt_jit_ploop_count_use(ctx, ofs, true);
			src1 = rt_jit_ploop_read_u16(&ctx->func->bytecode[p + 5]);
			if (rt_jit_ploop_is_index_alias(ctx, src1))
				return rt_jit_ploop_reject(ctx, "index-escape");

			rt_jit_ploop_note_use(ctx, src1);
			rt_jit_ploop_count_use(ctx, src1, false);
			scale = op == OP_PSTORE32 ? 4 :
				op == OP_PSTORE16 ? 2 : 1;
			break;
		case OP_IADD:
		case OP_ISUB:
		case OP_IMUL:
		case OP_IDIV:
		case OP_IMOD:
		case OP_IAND:
		case OP_IOR:
		case OP_IXOR:
		case OP_ILT:
		case OP_ILTE:
		case OP_IGT:
		case OP_IGTE:
		case OP_IDIV_CHECKED:
		case OP_IMOD_CHECKED:
			if (p + 7 > ctx->func->bytecode_size)
				return rt_jit_ploop_reject(ctx, "malformed-region");

			size = 7;
			dst = rt_jit_ploop_read_u16(&ctx->func->bytecode[p + 1]);
			src1 = rt_jit_ploop_read_u16(&ctx->func->bytecode[p + 3]);
			src2 = rt_jit_ploop_read_u16(&ctx->func->bytecode[p + 5]);
			address_expr = false;
			rt_jit_ploop_note_use(ctx, src1);
			rt_jit_ploop_note_use(ctx, src2);
			if (dst == (uint16_t)ctx->packed_loop_index_tmp ||
			    dst == (uint16_t)ctx->packed_loop_remaining_tmp)
				return rt_jit_ploop_reject(ctx, "index-escape");

			ctx->packed_index_valid[dst] = 0;
			ctx->packed_const_valid[dst] = 0;
			if ((op == OP_IADD || op == OP_ISUB) &&
			    ctx->packed_index_valid[src1] &&
			    ctx->packed_const_valid[src2]) {
				disp = ctx->packed_index_disp[src1];
				disp += op == OP_IADD ?
					ctx->packed_const_value[src2] :
					-ctx->packed_const_value[src2];
				if (disp < INT32_MIN || disp > INT32_MAX)
					return rt_jit_ploop_reject(ctx, "index-displacement-overflow");

				ctx->packed_index_valid[dst] = 1;
				ctx->packed_index_disp[dst] = (int32_t)disp;
				if (!rt_jit_ploop_add_index_alias_disp(ctx, dst, (int32_t)disp))
					return false;

				ctx->packed_elide_lpc[p] = 1;
				address_expr = true;
			} else if (op == OP_IADD &&
				   ctx->packed_const_valid[src1] &&
				   ctx->packed_index_valid[src2]) {
				disp = (int64_t)ctx->packed_const_value[src1] + ctx->packed_index_disp[src2];
				if (disp < INT32_MIN || disp > INT32_MAX)
					return rt_jit_ploop_reject(ctx, "index-displacement-overflow");

				ctx->packed_index_valid[dst] = 1;
				ctx->packed_index_disp[dst] = (int32_t)disp;
				if (!rt_jit_ploop_add_index_alias_disp(ctx, dst, (int32_t)disp))
					return false;

				ctx->packed_elide_lpc[p] = 1;
				address_expr = true;
			} else if (ctx->packed_index_valid[src1] ||
				   ctx->packed_index_valid[src2]) {
				return rt_jit_ploop_reject(ctx, "index-escape");
			}

			rt_jit_ploop_remove_index_alias(ctx, dst);
			if (ctx->packed_index_valid[dst] &&
			    !rt_jit_ploop_add_index_alias_disp(ctx, dst, ctx->packed_index_disp[dst]))
				return false;

			rt_jit_ploop_remove_base_alias(ctx, dst);
			rt_jit_ploop_count_use(ctx, src1, address_expr);
			rt_jit_ploop_count_use(ctx, src2, address_expr);
			ctx->packed_def_lpc[dst] = p;
			rt_jit_ploop_note_def(ctx, dst);
			break;
		case OP_ISHL:
		case OP_ISHR:
			if (p + 6 > ctx->func->bytecode_size)
				return rt_jit_ploop_reject(ctx, "malformed-region");

			size = 6;
			dst = rt_jit_ploop_read_u16(&ctx->func->bytecode[p + 1]);
			src1 = rt_jit_ploop_read_u16(&ctx->func->bytecode[p + 3]);
			rt_jit_ploop_note_use(ctx, src1);
			if (dst == (uint16_t)ctx->packed_loop_index_tmp ||
			    dst == (uint16_t)ctx->packed_loop_remaining_tmp ||
			    rt_jit_ploop_is_index_alias(ctx, src1))
				return rt_jit_ploop_reject(ctx, "index-escape");

			rt_jit_ploop_remove_index_alias(ctx, dst);
			rt_jit_ploop_remove_base_alias(ctx, dst);
			rt_jit_ploop_count_use(ctx, src1, false);
			ctx->packed_def_lpc[dst] = p;
			rt_jit_ploop_note_def(ctx, dst);
			break;
		case OP_INC:
			factor = (ctx->packed_loop_flags & PLOOP_UNROLL4) != 0 ? 4 : 1;
			if (p + 4 > ctx->func->bytecode_size ||
			    rt_jit_ploop_read_u16(&ctx->func->bytecode[p + 1]) != (uint16_t)ctx->packed_loop_index_tmp ||
			    ctx->func->bytecode[p + 3] != factor)
				return rt_jit_ploop_reject(ctx, "wrong-latch");

			inc_count++;
			size = 4;
			break;
		case OP_SUBJNZ:
			if (p + 8 > ctx->func->bytecode_size)
				return rt_jit_ploop_reject(ctx, "malformed-region");

			value = rt_jit_ploop_read_u16(&ctx->func->bytecode[p + 1]);
			if (value != (uint16_t)ctx->packed_loop_remaining_tmp ||
			    ctx->func->bytecode[p + 3] != ((ctx->packed_loop_flags & PLOOP_UNROLL4) != 0 ? 4 : 1) ||
			    rt_jit_ploop_read_u32(&ctx->func->bytecode[p + 4]) != body_lpc ||
			    inc_count != 1 ||
			    ctx->packed_loop_base_tmp[0] < 0)
				return rt_jit_ploop_reject(ctx, "wrong-latch");

			if (reject_loop_carried &&
			    rt_jit_ploop_has_loop_carried_scalar(ctx))
				return rt_jit_ploop_reject(ctx, "loop-carried-scalar");

			for (i = body_lpc; i <= p; i++) {
				if (ctx->packed_lpc_use_count[i] != 0 &&
				    ctx->packed_lpc_use_count[i] == ctx->packed_lpc_address_use_count[i] &&
				    ctx->func->bytecode[i] == OP_ICONST)
					ctx->packed_elide_lpc[i] = 1;
			}

#ifdef DEBUG_DUMP
			accesses = 0;
			elided = 0;
			for (q = body_lpc; q <= p; q++) {
				if (ctx->packed_access_valid[q])
					accesses++;
				if (ctx->packed_elide_lpc[q])
					elided++;
			}

			printf("noct-jit-regcache-scan: factor=%d accesses=%u elided=%u\n",
			       (ctx->packed_loop_flags & PLOOP_UNROLL4) != 0 ? 4 : 1,
			       accesses,
			       elided);
#endif

			/* Succeeded: the Packed-loop region passed all grammar checks. */
			return true;
		default:
			return rt_jit_ploop_reject(ctx, "unsupported-opcode");
		}

		/* Verify instruction bounds and register any referenced Packed base. */
		if (p + size > ctx->func->bytecode_size)
			return rt_jit_ploop_reject(ctx, "malformed-region");

		if (base != 0xffffu && !rt_jit_ploop_add_base(ctx, base, scale))
			return false;

		p += size;
	}

	/* Reject if bytecode ended before reaching OP_SUBJNZ. */
	return rt_jit_ploop_reject(ctx, "malformed-region");
}

/*
 * Return the constant displacement of the current Packed access.
 *
 * Inspects the instruction that ended at ctx->lpc - 7.
 */
bool
rt_jit_ploop_current_access_disp(
	struct rt_jit_context *ctx,
	int32_t *disp)
{
	uint32_t p;

	/* Ignore when the Packed-loop hint is inactive or lpc is too small. */
	if (!ctx->packed_loop_hint_active ||
	    ctx->lpc < 7 ||
	    ctx->packed_access_valid == NULL)
		return false;

	/* Check whether the preceding instruction recorded a valid access disp. */
	p = ctx->lpc - 7;
	if (p >= ctx->func->bytecode_size || !ctx->packed_access_valid[p])
		return false;

	/* Succeeded: store the recorded displacement in *disp. */
	*disp = ctx->packed_access_disp[p];
	return true;
}

/*
 * Return whether a bounds check or address arithmetic at the current LIR-PC is elided.
 *
 * Inspects the instruction of length size that ended at ctx->lpc.
 */
bool
rt_jit_ploop_current_elided(
	struct rt_jit_context *ctx,
	uint32_t size)
{
	uint32_t p;

	/* Ignore when the Packed-loop hint is inactive or lpc is too small. */
	if (!ctx->packed_loop_hint_active ||
	    ctx->lpc < size ||
	    ctx->packed_elide_lpc == NULL)
		return false;

	/* Check whether the instruction at ctx->lpc - size is marked elided. */
	p = ctx->lpc - size;
	if (p < ctx->func->bytecode_size && ctx->packed_elide_lpc[p] != 0)
		return true;

	/* Instruction is not elided. */
	return false;
}

/*
 * Return the next bytecode position that reads tmp, stopping at its next definition.
 *
 * Scans linearly within the closed Packed-loop opcode set.
 */
uint32_t
rt_jit_ploop_next_use_lpc(
	struct rt_jit_context *ctx,
	int tmp,
	uint32_t from)
{
	const uint8_t *bc;
	uint32_t p;
	uint16_t a;
	uint16_t b;
	uint16_t c;
	uint8_t op;

	/* Walk instructions from the requested LIR-PC until a use, def, or exit. */
	bc = ctx->func->bytecode;
	p = from;
	while (p < ctx->func->bytecode_size) {
		op = bc[p];
		switch (op) {
		case OP_LINEINFO:
			p += 5;
			break;
		case OP_ASSIGN:
			a = rt_jit_ploop_read_u16(bc + p + 1);
			b = rt_jit_ploop_read_u16(bc + p + 3);
			if (b == (uint16_t)tmp)
				return p;
			if (a == (uint16_t)tmp)
				return UINT32_MAX;

			p += 5;
			break;
		case OP_ICONST:
			a = rt_jit_ploop_read_u16(bc + p + 1);
			if (a == (uint16_t)tmp)
				return UINT32_MAX;

			p += 7;
			break;
		case OP_PLOAD8U:
		case OP_PLOAD8S:
		case OP_PLOAD16U:
		case OP_PLOAD16S:
		case OP_PLOAD32:
			a = rt_jit_ploop_read_u16(bc + p + 1);
			b = rt_jit_ploop_read_u16(bc + p + 3);
			c = rt_jit_ploop_read_u16(bc + p + 5);
			if (b == (uint16_t)tmp || c == (uint16_t)tmp)
				return p;
			if (a == (uint16_t)tmp)
				return UINT32_MAX;

			p += 7;
			break;
		case OP_PSTORE8:
		case OP_PSTORE16:
		case OP_PSTORE32:
			a = rt_jit_ploop_read_u16(bc + p + 1);
			b = rt_jit_ploop_read_u16(bc + p + 3);
			c = rt_jit_ploop_read_u16(bc + p + 5);
			if (a == (uint16_t)tmp ||
			    b == (uint16_t)tmp ||
			    c == (uint16_t)tmp)
				return p;

			p += 7;
			break;
		case OP_IADD:
		case OP_ISUB:
		case OP_IMUL:
		case OP_IDIV:
		case OP_IMOD:
		case OP_IAND:
		case OP_IOR:
		case OP_IXOR:
		case OP_ILT:
		case OP_ILTE:
		case OP_IGT:
		case OP_IGTE:
		case OP_IDIV_CHECKED:
		case OP_IMOD_CHECKED:
			a = rt_jit_ploop_read_u16(bc + p + 1);
			b = rt_jit_ploop_read_u16(bc + p + 3);
			c = rt_jit_ploop_read_u16(bc + p + 5);
			if (b == (uint16_t)tmp || c == (uint16_t)tmp)
				return p;
			if (a == (uint16_t)tmp)
				return UINT32_MAX;

			p += 7;
			break;
		case OP_ISHL:
		case OP_ISHR:
			a = rt_jit_ploop_read_u16(bc + p + 1);
			b = rt_jit_ploop_read_u16(bc + p + 3);
			if (b == (uint16_t)tmp)
				return p;
			if (a == (uint16_t)tmp)
				return UINT32_MAX;

			p += 6;
			break;
		case OP_INC:
			a = rt_jit_ploop_read_u16(bc + p + 1);
			if (a == (uint16_t)tmp)
				return p;

			p += 4;
			break;
		case OP_SUBJNZ:
			a = rt_jit_ploop_read_u16(bc + p + 1);
			if (a == (uint16_t)tmp)
				return p;

			return UINT32_MAX;
		default:
			return UINT32_MAX;
		}
	}

	/* No further use found before the end of bytecode. */
	return UINT32_MAX;
}
#endif /* NOCT_USE_OPTIMIZER && PLOOP scanner backends */

/*
 * Allocate per-compilation PC mapping and branch patch tables.
 *
 * Sizes both tables from the function's bytecode length.
 */
bool
rt_jit_context_init_tables(
	struct rt_jit_context *ctx)
{
	size_t pc_capacity;
	size_t branch_capacity;

	/* Guard against bytecode_size overflow when computing table capacities. */
	if (ctx->func->bytecode_size == UINT32_MAX) {
		rt_error(ctx->env, N_TR("JIT bytecode is too large."));
		return false;
	}

	pc_capacity = (size_t)ctx->func->bytecode_size + 1;
	branch_capacity = (size_t)ctx->func->bytecode_size;
	if (pc_capacity > SIZE_MAX / sizeof(*ctx->pc_entry) ||
	    branch_capacity > SIZE_MAX / sizeof(*ctx->branch_patch)) {
		rt_error(ctx->env, N_TR("JIT bytecode is too large."));
		return false;
	}

	/* Allocate the LIR-PC to native-PC mapping table. */
	ctx->pc_entry = noct_malloc(pc_capacity * sizeof(*ctx->pc_entry));
	if (ctx->pc_entry == NULL) {
		rt_out_of_memory(ctx->env);
		return false;
	}

	ctx->pc_entry_capacity = (uint32_t)pc_capacity;

	/* Allocate at least one slot for the delayed branch patch table. */
	if (branch_capacity == 0)
		branch_capacity = 1;

	ctx->branch_patch = noct_malloc(branch_capacity * sizeof(*ctx->branch_patch));
	if (ctx->branch_patch == NULL) {
		noct_free(ctx->pc_entry);
		ctx->pc_entry = NULL;
		ctx->pc_entry_capacity = 0;
		rt_out_of_memory(ctx->env);
		return false;
	}

	ctx->branch_patch_capacity = (uint32_t)branch_capacity;

	/* Succeeded: per-compilation tables are allocated. */
	return true;
}

#if defined(NOCT_USE_OPTIMIZER)
/*
 * Allocate scalar register-cache analysis tables on demand.
 *
 * Only invoked when a function contains a Packed-loop hint.
 */
bool
rt_jit_context_init_regcache(
	struct rt_jit_context *ctx)
{
	size_t tmp_capacity;
	size_t bc_size;

	/* Skip allocation if the register-cache tables are already initialized. */
	if (ctx->gpr_tmp_reg != NULL)
		return true;

	/* Validate table sizes against size_t overflow. */
	tmp_capacity = ctx->func->tmpvar_size != 0 ? (size_t)ctx->func->tmpvar_size : 1;
	if (tmp_capacity > SIZE_MAX / sizeof(*ctx->gpr_tmp_reg) ||
	    tmp_capacity > SIZE_MAX / sizeof(*ctx->gpr_range_min) ||
	    tmp_capacity > SIZE_MAX / sizeof(*ctx->gpr_range_max)) {
		rt_error(ctx->env, N_TR("JIT temporary-variable table is too large."));
		return false;
	}

#if defined(NOCT_ARCH_X86) || defined(NOCT_ARCH_ARM32) || \
	defined(NOCT_ARCH_PPC32) || defined(NOCT_ARCH_MIPS32) || \
	defined(NOCT_ARCH_RISCV32)
	if ((size_t)ctx->func->bytecode_size > SIZE_MAX / sizeof(*ctx->packed_access_disp)) {
		rt_error(ctx->env, N_TR("JIT bytecode analysis table is too large."));
		return false;
	}
#endif

	/* Allocate per-temporary and per-bytecode analysis arrays. */
	bc_size = ctx->func->bytecode_size != 0 ? (size_t)ctx->func->bytecode_size : 1;
	ctx->gpr_tmp_reg = noct_malloc(tmp_capacity * sizeof(*ctx->gpr_tmp_reg));
	ctx->gpr_tmp_dirty = noct_malloc(tmp_capacity * sizeof(*ctx->gpr_tmp_dirty));
	ctx->gpr_remat_valid = noct_malloc(tmp_capacity * sizeof(*ctx->gpr_remat_valid));
	ctx->gpr_remat_value = noct_malloc(tmp_capacity * sizeof(*ctx->gpr_remat_value));
	ctx->gpr_range_min = noct_malloc(tmp_capacity * sizeof(*ctx->gpr_range_min));
	ctx->gpr_range_max = noct_malloc(tmp_capacity * sizeof(*ctx->gpr_range_max));
	ctx->gpr_range_valid = noct_malloc(tmp_capacity * sizeof(*ctx->gpr_range_valid));
	ctx->packed_index_disp = noct_malloc(tmp_capacity * sizeof(*ctx->packed_index_disp));
	ctx->packed_const_value = noct_malloc(tmp_capacity * sizeof(*ctx->packed_const_value));
	ctx->packed_index_valid = noct_malloc(tmp_capacity * sizeof(*ctx->packed_index_valid));
	ctx->packed_const_valid = noct_malloc(tmp_capacity * sizeof(*ctx->packed_const_valid));
	ctx->packed_access_disp = noct_malloc(bc_size * sizeof(*ctx->packed_access_disp));
	ctx->packed_access_valid = noct_malloc(bc_size);
	ctx->packed_elide_lpc = noct_malloc(bc_size);
	ctx->packed_def_lpc = noct_malloc(tmp_capacity * sizeof(*ctx->packed_def_lpc));
	ctx->packed_lpc_use_count = noct_malloc(bc_size * sizeof(*ctx->packed_lpc_use_count));
	ctx->packed_lpc_address_use_count = noct_malloc(bc_size * sizeof(*ctx->packed_lpc_address_use_count));

	/* Release all arrays if any allocation failed. */
	if (ctx->gpr_tmp_reg == NULL ||
	    ctx->gpr_tmp_dirty == NULL ||
	    ctx->gpr_remat_valid == NULL ||
	    ctx->gpr_remat_value == NULL ||
	    ctx->gpr_range_min == NULL ||
	    ctx->gpr_range_max == NULL ||
	    ctx->gpr_range_valid == NULL ||
	    ctx->packed_index_disp == NULL ||
	    ctx->packed_const_value == NULL ||
	    ctx->packed_index_valid == NULL ||
	    ctx->packed_const_valid == NULL ||
	    ctx->packed_access_disp == NULL ||
	    ctx->packed_access_valid == NULL ||
	    ctx->packed_elide_lpc == NULL ||
	    ctx->packed_def_lpc == NULL ||
	    ctx->packed_lpc_use_count == NULL ||
	    ctx->packed_lpc_address_use_count == NULL) {
		noct_free(ctx->packed_lpc_address_use_count);
		noct_free(ctx->packed_lpc_use_count);
		noct_free(ctx->packed_def_lpc);
		noct_free(ctx->packed_elide_lpc);
		noct_free(ctx->packed_access_valid);
		noct_free(ctx->packed_access_disp);
		noct_free(ctx->packed_const_valid);
		noct_free(ctx->packed_index_valid);
		noct_free(ctx->packed_const_value);
		noct_free(ctx->packed_index_disp);
		noct_free(ctx->gpr_range_valid);
		noct_free(ctx->gpr_range_max);
		noct_free(ctx->gpr_range_min);
		noct_free(ctx->gpr_tmp_dirty);
		noct_free(ctx->gpr_remat_value);
		noct_free(ctx->gpr_remat_valid);
		noct_free(ctx->gpr_tmp_reg);
		ctx->gpr_tmp_dirty = NULL;
		ctx->gpr_remat_value = NULL;
		ctx->gpr_remat_valid = NULL;
		ctx->gpr_tmp_reg = NULL;
		ctx->gpr_range_valid = NULL;
		ctx->gpr_range_max = NULL;
		ctx->gpr_range_min = NULL;
		ctx->packed_elide_lpc = NULL;
		ctx->packed_access_valid = NULL;
		ctx->packed_access_disp = NULL;
		ctx->packed_const_valid = NULL;
		ctx->packed_index_valid = NULL;
		ctx->packed_const_value = NULL;
		ctx->packed_index_disp = NULL;
		ctx->packed_lpc_address_use_count = NULL;
		ctx->packed_lpc_use_count = NULL;
		ctx->packed_def_lpc = NULL;
		rt_out_of_memory(ctx->env);
		return false;
	}

	/* Succeeded: register-cache analysis tables are allocated. */
	return true;
}
#endif

/*
 * Dispose per-compilation JIT tables.
 *
 * Frees all tables allocated by rt_jit_context_init_tables() and
 * rt_jit_context_init_regcache() and clears their pointers.
 */
void
rt_jit_context_dispose_tables(
	struct rt_jit_context *ctx)
{
	/* Free type-metadata and branch tables. */
#if defined(NOCT_USE_OPTIMIZER)
	noct_free(ctx->tmp_frame_tag_known);
	noct_free(ctx->tmp_fixed_type);
	noct_free(ctx->tmp_compiler_temp);
#endif
	noct_free(ctx->branch_patch);
	noct_free(ctx->pc_entry);

	/* Free register-cache and Packed-loop analysis tables. */
#if defined(NOCT_USE_OPTIMIZER)
	noct_free(ctx->gpr_tmp_dirty);
	noct_free(ctx->gpr_remat_value);
	noct_free(ctx->gpr_remat_valid);
	noct_free(ctx->gpr_tmp_reg);
	noct_free(ctx->gpr_range_valid);
	noct_free(ctx->gpr_range_max);
	noct_free(ctx->gpr_range_min);
	noct_free(ctx->packed_elide_lpc);
	noct_free(ctx->packed_access_valid);
	noct_free(ctx->packed_access_disp);
	noct_free(ctx->packed_const_valid);
	noct_free(ctx->packed_index_valid);
	noct_free(ctx->packed_const_value);
	noct_free(ctx->packed_index_disp);
	noct_free(ctx->packed_lpc_address_use_count);
	noct_free(ctx->packed_lpc_use_count);
	noct_free(ctx->packed_def_lpc);
#endif

	/* Clear all freed pointers and table capacities. */
	ctx->branch_patch = NULL;
#if defined(NOCT_USE_OPTIMIZER)
	ctx->tmp_frame_tag_known = NULL;
	ctx->tmp_fixed_type = NULL;
	ctx->tmp_compiler_temp = NULL;
#endif
	ctx->pc_entry = NULL;
#if defined(NOCT_USE_OPTIMIZER)
	ctx->gpr_tmp_dirty = NULL;
	ctx->gpr_remat_value = NULL;
	ctx->gpr_remat_valid = NULL;
	ctx->gpr_tmp_reg = NULL;
	ctx->gpr_range_valid = NULL;
	ctx->gpr_range_max = NULL;
	ctx->gpr_range_min = NULL;
	ctx->packed_elide_lpc = NULL;
	ctx->packed_access_valid = NULL;
	ctx->packed_access_disp = NULL;
	ctx->packed_const_valid = NULL;
	ctx->packed_index_valid = NULL;
	ctx->packed_const_value = NULL;
	ctx->packed_index_disp = NULL;
	ctx->packed_lpc_address_use_count = NULL;
	ctx->packed_lpc_use_count = NULL;
	ctx->packed_def_lpc = NULL;
#endif
	ctx->branch_patch_capacity = 0;
	ctx->pc_entry_capacity = 0;
}

/*
 * Configure runtime SIMD capabilities for the JIT context.
 *
 * Disables native SIMD when the function uses FMA without FMA hardware.
 */
void
rt_jit_configure_simd(
	struct rt_jit_context *ctx,
	uint32_t detected,
	const char *backend)
{
#if defined(NOCT_USE_OPTIMIZER)
	/* Apply capability ceiling and disable SIMD if FMA is unsupported. */
	ctx->simd_caps = jit_apply_simd_max(detected);
	ctx->has_vector_ops = ctx->func->has_vector_ops;
	if (ctx->func->has_fma_ops &&
	    (ctx->simd_caps & JIT_SIMD_CAP_FMAF32X4) == 0)
		ctx->simd_caps = 0;

#ifdef DEBUG_DUMP
	printf("noct-jit-simd: %s: caps=0x%x vector=%d fma=%d mode=%s\n",
	       backend,
	       (unsigned)ctx->simd_caps,
	       ctx->has_vector_ops ? 1 : 0,
	       ctx->func->has_fma_ops ? 1 : 0,
	       ctx->func->has_fma_ops && (ctx->simd_caps & JIT_SIMD_CAP_FMAF32X4) == 0 ? "portable" : "native");
#else
	UNUSED_PARAMETER(backend);
#endif
#else
	UNUSED_PARAMETER(ctx);
	UNUSED_PARAMETER(detected);
	UNUSED_PARAMETER(backend);
#endif
}

/*
 * Dump generated machine code to disk in debug-dump builds.
 *
 * Writes the raw native bytes to the current working directory.
 */
void
rt_jit_dump_standard_code(
	struct rt_jit_context *ctx,
	void *generated_end,
	const char *backend)
{
#ifdef DEBUG_DUMP
	const char *dir;
	const char *src;
	char name[96];
	char path[512];
	size_t i;
	size_t n;
	char c;
	FILE *fp;

	/* Select a sanitized filename prefix from the function name. */
	dir = ".";
	src = ctx->func->name != NULL ? ctx->func->name : "anonymous";
	for (i = 0; src[i] != '\0' && i + 1 < sizeof(name); i++) {
		c = src[i];
		if ((c >= 'a' && c <= 'z') ||
		    (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') ||
		    c == '_' ||
		    c == '-')
			name[i] = c;
		else
			name[i] = '_';
	}
	name[i] = '\0';

	/* Format the output path and write the generated code bytes. */
	if (snprintf(path, sizeof(path), "%s/%s-%p.%s.bin", dir, name, (void *)ctx->func->bytecode, backend) >= (int)sizeof(path))
		return;

	fp = fopen(path, "wb");
	if (fp == NULL)
		return;

	n = (size_t)((uint8_t *)generated_end - (uint8_t *)ctx->code_top);
	(void)fwrite(ctx->code_top, 1, n, fp);
	(void)fclose(fp);
#else
	UNUSED_PARAMETER(ctx);
	UNUSED_PARAMETER(generated_end);
	UNUSED_PARAMETER(backend);
#endif
}

#if defined(NOCT_USE_OPTIMIZER)
/*
 * Consume the architecture-neutral scalar Packed-loop hint.
 *
 * Records loop index, stop, remaining count, lanes, and flags on ctx.
 */
bool
rt_jit_visit_ploop_hint_op(
	struct rt_jit_context *ctx)
{
	int index_tmp;
	int stop_tmp;
	int remaining_tmp;
	int lanes;
	int flags;

	/* Decode the five hint operands from bytecode. */
	if (!rt_jit_get_opr_tmpvar(ctx, &index_tmp) ||
	    !rt_jit_get_opr_tmpvar(ctx, &stop_tmp) ||
	    !rt_jit_get_opr_tmpvar(ctx, &remaining_tmp) ||
	    !rt_jit_get_imm8(ctx, &lanes) ||
	    !rt_jit_get_imm8(ctx, &flags))
		return false;

	/* Validate that the scalar hint specifies 1 lane and a single type. */
	if (lanes != 1 ||
	    ((flags & PLOOP_TYPED_INT) != 0 &&
	     (flags & PLOOP_TYPED_FLOAT) != 0)) {
		rt_error(ctx->env, BROKEN_BYTECODE);
		return false;
	}

	/* Store the active Packed-loop hint metadata on the context. */
	ctx->packed_loop_hint_active = true;
	ctx->packed_loop_index_tmp = index_tmp;
	ctx->packed_loop_stop_tmp = stop_tmp;
	ctx->packed_loop_remaining_tmp = remaining_tmp;
	ctx->packed_loop_lanes = lanes;
	ctx->packed_loop_flags = flags;

	/* Succeeded: Packed-loop hint metadata is recorded. */
	return true;
}

/*
 * Record fixed-type metadata for a temporary variable.
 *
 * Allocates the per-function type tables on first invocation.
 */
bool
rt_jit_visit_tmpvar_type_op(
	struct rt_jit_context *ctx)
{
	int tmp;
	int type;
	size_t count;
	bool compiler_temp;

	/* Decode the temporary index and its type byte. */
	if (!rt_jit_get_opr_tmpvar(ctx, &tmp) ||
	    !rt_jit_get_imm8(ctx, &type))
		return false;

	/* Extract the compiler-temp bit and validate the primitive type tag. */
	compiler_temp = (type & TMPVAR_TYPE_COMPILER_TEMP) != 0;
	type &= ~TMPVAR_TYPE_COMPILER_TEMP;
	if (type != TMPVAR_TYPE_DYNAMIC &&
	    type != NOCT_VALUE_INT &&
	    type != NOCT_VALUE_LONG &&
	    type != NOCT_VALUE_FLOAT &&
	    type != NOCT_VALUE_DOUBLE) {
		rt_error(ctx->env, BROKEN_BYTECODE);
		return false;
	}

	/* Lazily allocate the per-temporary type and tag-tracking arrays. */
	if (ctx->tmp_fixed_type == NULL) {
		count = ctx->func->tmpvar_size != 0 ? (size_t)ctx->func->tmpvar_size : 1;
		ctx->tmp_fixed_type = noct_malloc(count);
		ctx->tmp_frame_tag_known = noct_calloc(count, 1);
		ctx->tmp_compiler_temp = noct_calloc(count, 1);
		if (ctx->tmp_fixed_type == NULL ||
		    ctx->tmp_frame_tag_known == NULL ||
		    ctx->tmp_compiler_temp == NULL) {
			noct_free(ctx->tmp_compiler_temp);
			noct_free(ctx->tmp_frame_tag_known);
			noct_free(ctx->tmp_fixed_type);
			ctx->tmp_frame_tag_known = NULL;
			ctx->tmp_fixed_type = NULL;
			ctx->tmp_compiler_temp = NULL;
			rt_out_of_memory(ctx->env);
			return false;
		}

		memset(ctx->tmp_fixed_type, -1, count);
	}

	/* Record the fixed type, compiler-temp flag, and initial zero-tag status. */
	ctx->tmp_fixed_type[tmp] = type == TMPVAR_TYPE_DYNAMIC ? -1 : (int8_t)type;
	ctx->tmp_compiler_temp[tmp] = compiler_temp ? 1 : 0;

	/* A fresh non-parameter slot has zero tag, which is INT. */
	if (!compiler_temp &&
	    (uint32_t)tmp >= ctx->func->param_count &&
	    type == NOCT_VALUE_INT)
		ctx->tmp_frame_tag_known[tmp] = 1;

	/* Succeeded: temporary type metadata is recorded. */
	return true;
}

/*
 * Consume an explicit type-materialization boundary opcode.
 *
 * Non-optimizing backends keep frame tags canonical and only validate operands.
 */
bool
rt_jit_visit_materialize_type_metadata_op(
	struct rt_jit_context *ctx)
{
	int tmp;
	int type;

	/* Decode and validate the temporary index and primitive type tag. */
	if (!rt_jit_get_opr_tmpvar(ctx, &tmp) ||
	    !rt_jit_get_imm8(ctx, &type))
		return false;

	if (type != NOCT_VALUE_INT &&
	    type != NOCT_VALUE_LONG &&
	    type != NOCT_VALUE_FLOAT &&
	    type != NOCT_VALUE_DOUBLE) {
		rt_error(ctx->env, BROKEN_BYTECODE);
		return false;
	}

	/* Succeeded: materialization metadata is valid. */
	return true;
}

/*
 * Return whether a temporary has a fixed primitive type.
 *
 * Checks the function-head type table when available.
 */
bool
rt_jit_tmp_has_fixed_primitive_type(
	struct rt_jit_context *ctx,
	int tmp,
	int type)
{
	/* Match the requested primitive type against the recorded table entry. */
	if (ctx->tmp_fixed_type != NULL &&
	    (type == NOCT_VALUE_INT ||
	     type == NOCT_VALUE_LONG ||
	     type == NOCT_VALUE_FLOAT ||
	     type == NOCT_VALUE_DOUBLE) &&
	    ctx->tmp_fixed_type[tmp] == type)
		return true;

	/* Temporary does not have the requested fixed primitive type. */
	return false;
}
#else
/*
 * Consume the Packed-loop hint when the optimizer is disabled.
 *
 * Skips the hint operands without activating loop optimization.
 */
bool
rt_jit_visit_ploop_hint_op(
	struct rt_jit_context *ctx)
{
	int index_tmp;
	int stop_tmp;
	int remaining_tmp;
	int lanes;
	int flags;

	/* Skip the five hint operands. */
	if (!rt_jit_get_opr_tmpvar(ctx, &index_tmp) ||
	    !rt_jit_get_opr_tmpvar(ctx, &stop_tmp) ||
	    !rt_jit_get_opr_tmpvar(ctx, &remaining_tmp) ||
	    !rt_jit_get_imm8(ctx, &lanes) ||
	    !rt_jit_get_imm8(ctx, &flags))
		return false;

	/* Succeeded: hint operands consumed. */
	return true;
}

/*
 * Consume temporary type metadata when the optimizer is disabled.
 *
 * Skips the operands without recording fixed types.
 */
bool
rt_jit_visit_tmpvar_type_op(
	struct rt_jit_context *ctx)
{
	int tmp;
	int type;

	/* Skip the temporary index and type byte. */
	if (!rt_jit_get_opr_tmpvar(ctx, &tmp) ||
	    !rt_jit_get_imm8(ctx, &type))
		return false;

	/* Succeeded: type metadata operands consumed. */
	return true;
}

/*
 * Consume type-materialization metadata when the optimizer is disabled.
 *
 * Skips the operands without updating frame tags.
 */
bool
rt_jit_visit_materialize_type_metadata_op(
	struct rt_jit_context *ctx)
{
	int tmp;
	int type;

	/* Skip the temporary index and type byte. */
	if (!rt_jit_get_opr_tmpvar(ctx, &tmp) ||
	    !rt_jit_get_imm8(ctx, &type))
		return false;

	/* Succeeded: materialization operands consumed. */
	return true;
}

/*
 * Report fixed primitive type availability when the optimizer is disabled.
 *
 * Always returns false because type metadata is not tracked.
 */
bool
rt_jit_tmp_has_fixed_primitive_type(
	struct rt_jit_context *ctx,
	int tmp,
	int type)
{
	UNUSED_PARAMETER(ctx);
	UNUSED_PARAMETER(tmp);
	UNUSED_PARAMETER(type);

	/* Optimizer is disabled, so no temporary has a fixed type. */
	return false;
}
#endif

/*
 * Build a function with the standard JIT backend workflow.
 *
 * Retries once with a fresh slab if the initial code buffer overflows.
 */
bool
rt_jit_build_standard(
	struct rt_env *env,
	struct rt_func *func,
	uint32_t detected_caps,
	const char *backend,
	bool (*visit_bytecode)(struct rt_jit_context *ctx),
	bool (*patch_branch)(struct rt_jit_context *ctx, int patch_index))
{
	struct rt_jit_context ctx;
	struct rt_jit_slab *slab;
	void *code_top;
	void *code_end;
	void *generated_end;
	int attempt;
	int i;
	bool ok;

	/* Try generating code, retrying once if the initial slab overflows. */
	for (attempt = 0; attempt < 2; attempt++) {
		/* Acquire a slab for this compilation attempt. */
		ok = rt_jit_slab_acquire(env, &slab, &code_top, &code_end);
		if (!ok)
			return false;

		/* Initialize the per-attempt JIT compilation context. */
		memset(&ctx, 0, sizeof(ctx));
		ctx.code_top = code_top;
		ctx.code_end = code_end;
		ctx.code = code_top;
		ctx.env = env;
		ctx.func = func;

		/* Allocate per-compilation PC and branch tables. */
		ok = rt_jit_context_init_tables(&ctx);
		if (!ok)
			return false;

		/* Configure SIMD capabilities and lower bytecode to native code. */
		rt_jit_configure_simd(&ctx, detected_caps, backend);
		ok = visit_bytecode(&ctx);
		if (!ok) {
			/* Retry with a larger slab when the first attempt overflows. */
			if (ctx.code_overflow &&
			    attempt == 0 &&
			    ((uint8_t *)code_top != slab->base ||
			     slab->size < rt_jit_get_code_size(env))) {
				rt_jit_slab_abandon(env, slab);
				rt_jit_slab_clear_overflow(env);
				rt_jit_context_dispose_tables(&ctx);
				continue;
			}

			rt_jit_context_dispose_tables(&ctx);
			return false;
		}

		/* Resolve all recorded delayed branch offsets. */
		generated_end = ctx.code;
		for (i = 0; i < ctx.branch_patch_count; i++) {
			ok = patch_branch(&ctx, i);
			if (!ok) {
				rt_jit_context_dispose_tables(&ctx);
				return false;
			}
		}

		/* Optionally dump generated machine code and commit slab usage. */
		rt_jit_dump_standard_code(&ctx, generated_end, backend);
		rt_jit_slab_finish(env, slab, generated_end);

#ifdef DEBUG_DUMP
		printf("noct-jit-codegen: %s: func=%s bytes=%lu pc_entries=%u branches=%d\n",
		       backend,
		       func->name != NULL ? func->name : "?",
		       (unsigned long)((uint8_t *)generated_end - (uint8_t *)ctx.code_top),
		       ctx.pc_entry_count,
		       ctx.branch_patch_count);
#endif

		/* Install the compiled entry point and release compilation tables. */
		func->jit_code = (bool (CDECL *)(struct rt_env *))ctx.code_top;
		rt_jit_context_dispose_tables(&ctx);

		/* Succeeded: the compiled function entry point is installed. */
		return true;
	}

	/* Failed after retrying with a larger slab. */
	return false;
}

/*
 * Map a writable memory region for generated native code.
 *
 * Applies platform-specific W^X permissions when required.
 */
bool
rt_jit_map_memory_region(
	void **region,
	size_t size)
{
	unsigned long error;
#if defined(NOCT_TARGET_DOS)
	union REGS regs;
	unsigned short current_cs;
#endif

	error = 0;

	/* Allocate writable pages using the platform virtual memory API. */
#if defined(_WIN32)
	*region = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (*region == NULL)
		error = (unsigned long)GetLastError();
#elif defined(__APPLE__)
	/* Use MAP_JIT flag to avoid W^X. */
	*region = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_JIT, -1, 0);
#elif defined(__FreeBSD__) && defined(PROT_MAX)
	/* Use PROT_MAX() to avoid W^X. */
	*region = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_MAX(PROT_READ | PROT_WRITE | PROT_EXEC), MAP_ANON | MAP_PRIVATE, -1, 0);
#elif defined(__NetBSD__) && defined(PROT_MPROTECT)
	/* Use PROT_MPROTECT() to avoid W^X. */
	*region = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_MPROTECT(PROT_READ | PROT_EXEC), MAP_ANON | MAP_PRIVATE, -1, 0);
#elif defined(NOCT_TARGET_DOS)
	*region = noct_malloc(size);
	_asm { mov current_cs, cs }
	regs.w.ax = 0x0008;
	regs.w.bx = current_cs;
	regs.w.cx = 0xFFFF;
	regs.w.dx = 0x000F;
	int386(0x31, &regs, &regs);
	if (regs.w.cflag != 0) {
		printf(N_TR("Failed to expand the CS segment limit.\n"));
		jit_debug_memory("mmap-rw", size, false, (unsigned long)regs.w.ax);
		return false;
	}
#elif defined(NOCT_TARGET_PC98BE)
	/* The i386 bootstrap environment has one flat executable address space. */
	*region = noct_malloc(size);
#else
	/* Assume no W^X. */
	*region = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
#endif

	/* Report mapping failure with platform error diagnostics. */
#if !defined(_WIN32) && !defined(NOCT_TARGET_DOS) && \
    !defined(NOCT_TARGET_PC98BE)
	if (*region == MAP_FAILED) {
		error = (unsigned long)errno;
		*region = NULL;
		jit_debug_memory("mmap-rw", size, false, error);
		return false;
	}
#else
	if (*region == NULL) {
		jit_debug_memory("mmap-rw", size, false, error);
		return false;
	}
#endif

	/*
	 * Anonymous mappings and VirtualAlloc are already zero-filled.  Only
	 * malloc-backed freestanding targets require eager initialization.
	 */
#if defined(NOCT_TARGET_DOS) || defined(NOCT_TARGET_PC98BE)
	memset(*region, 0, size);
#endif

	/* Log the successful mapping and return. */
	jit_debug_memory("mmap-rw", size, true, error);

	/* Succeeded: *region points to the writable code buffer. */
	return true;
}

/*
 * Unmap a memory region previously mapped for generated code.
 *
 * Releases the platform allocation and logs diagnostics when enabled.
 */
bool
rt_jit_unmap_memory_region(
	void *region,
	size_t size)
{
	bool succeeded;
	unsigned long error;

	succeeded = true;
	error = 0;

	/* Release the region via the platform memory API. */
#if defined(_WIN32)
	UNUSED_PARAMETER(size);
	if (!VirtualFree(region, 0, MEM_RELEASE)) {
		succeeded = false;
		error = (unsigned long)GetLastError();
	}
#elif defined(NOCT_TARGET_DOS)
	/* Do nothing. */
#elif defined(NOCT_TARGET_PC98BE)
	UNUSED_PARAMETER(size);
	noct_free(region);
#else
	if (munmap(region, size) != 0) {
		succeeded = false;
		error = (unsigned long)errno;
	}
#endif

	/* Report unmapping failure if the platform call failed. */
	jit_debug_memory("munmap", size, succeeded, error);
	if (!succeeded)
		return false;

	/* Succeeded: the memory region is unmapped. */
	return true;
}

/*
 * Make a memory region executable and non-writable.
 *
 * Flushes the instruction cache after updating page protections.
 */
bool
rt_jit_map_executable(
	void *region,
	size_t size)
{
	bool succeeded;
	unsigned long error;
#if defined(_WIN32)
	DWORD dwOldProt;
#endif

	succeeded = true;
	error = 0;

	/* Transition pages to execute-read and flush instruction caches. */
#if defined(_WIN32)
	if (!VirtualProtect(region, size, PAGE_EXECUTE_READ, &dwOldProt)) {
		succeeded = false;
		error = (unsigned long)GetLastError();
	} else if (!FlushInstructionCache(GetCurrentProcess(), region, size)) {
		succeeded = false;
		error = (unsigned long)GetLastError();
	}
#elif defined(NOCT_TARGET_DOS)
	UNUSED_PARAMETER(region);
	UNUSED_PARAMETER(size);
#elif defined(NOCT_TARGET_POSIX)
	if (mprotect(region, size, PROT_EXEC | PROT_READ) != 0) {
		succeeded = false;
		error = (unsigned long)errno;
	} else {
		__builtin___clear_cache((char *)region, (char *)region + size);
	}
#endif

	/* Report protection change failure if the platform call failed. */
	jit_debug_memory("mprotect-rx", size, succeeded, error);
	if (!succeeded)
		return false;

	/* Succeeded: the region is now executable. */
	return true;
}

/*
 * Acquire a writable JIT code slab for the current compilation.
 *
 * Allocates a new slab when none is active or the current slab is exhausted.
 */
bool
rt_jit_slab_acquire(
	struct rt_env *env,
	struct rt_jit_slab **slab,
	void **code_top,
	void **code_end)
{
	struct rt_jit_slab *current;

	/* Allocate a fresh slab if the current one is missing or full. */
	current = (struct rt_jit_slab *)env->vm->jit_slab_current;
	if (current == NULL || current->current >= current->end) {
		if (!jit_slab_allocate(env, 0, &current))
			return false;
	}

	/* Return the active slab and its remaining writable range. */
	*slab = current;
	*code_top = current->current;
	*code_end = current->end;

	/* Succeeded: writable slab range is returned. */
	return true;
}

/*
 * Reserve an initial JIT slab if JIT is enabled and no slab is active.
 *
 * Pre-sizes the reservation using estimated_size.
 */
bool
rt_jit_slab_reserve(
	struct rt_env *env,
	size_t estimated_size)
{
	struct rt_jit_slab *slab;
	bool ok;

	/* Skip reservation when JIT is disabled or a slab already exists. */
	if (!env->vm->config.jit_enable ||
	    env->vm->jit_slab_current != NULL)
		return true;

	/* Allocate the initial slab for the estimated code size. */
	ok = jit_slab_allocate(env, estimated_size, &slab);
	if (!ok)
		return false;

	/* Succeeded: initial JIT slab is reserved. */
	return true;
}

/*
 * Advance the active slab cursor past newly generated code.
 *
 * Commits the cursor within the bounds of the active slab.
 */
void
rt_jit_slab_finish(
	struct rt_env *env,
	struct rt_jit_slab *slab,
	void *code_end)
{
	UNUSED_PARAMETER(env);

	assert(slab == (struct rt_jit_slab *)env->vm->jit_slab_current);
	assert((uint8_t *)code_end >= slab->current);
	assert((uint8_t *)code_end <= slab->end);

	/* Advance the slab write pointer to the end of generated code. */
	slab->current = code_end;
}

/*
 * Detach an overflowing slab so the next attempt allocates a fresh one.
 *
 * Leaves the slab in the VM's list so it is still freed on teardown.
 */
void
rt_jit_slab_abandon(
	struct rt_env *env,
	struct rt_jit_slab *slab)
{
	/* Clear the active slab pointer when abandoning the current slab. */
	if ((struct rt_jit_slab *)env->vm->jit_slab_current == slab)
		env->vm->jit_slab_current = NULL;
}

/*
 * Clear any recorded overflow error message on the runtime environment.
 *
 * Called before retrying JIT compilation on a fresh slab.
 */
void
rt_jit_slab_clear_overflow(
	struct rt_env *env)
{
	/* Reset the environment error state for the retry attempt. */
	env->error_message[0] = '\0';
	env->line = 0;
}

/*
 * Commit all pending JIT code slabs to executable memory permissions.
 *
 * Rounds each slab's newly written range up to the OS page size.
 */
bool
rt_jit_slab_commit_all(
	struct rt_env *env)
{
	struct rt_jit_slab *slab;
	size_t page_size;
	uint8_t *end;

	/* Commit each slab that has uncommitted generated code. */
	page_size = jit_page_size();
	for (slab = (struct rt_jit_slab *)env->vm->jit_slab_head;
	     slab != NULL;
	     slab = slab->next) {
		if (slab->committed >= slab->current)
			continue;

		end = slab->base + jit_align_up((size_t)(slab->current - slab->base), page_size);
		assert(end <= slab->end);

		if (!rt_jit_map_executable(slab->committed, (size_t)(end - slab->committed)))
			return false;

		slab->committed = end;
		slab->current = end;
	}

	/* Succeeded: all pending JIT slabs are now executable. */
	return true;
}

/*
 * Free all JIT code slabs owned by the VM.
 *
 * Unmaps every slab region and clears the VM slab list pointers.
 */
bool
rt_jit_slab_free_all(
	struct rt_env *env)
{
	struct rt_jit_slab *slab;
	struct rt_jit_slab *next;
	bool succeeded;

	/* Unmap and free every slab in the VM's linked list. */
	slab = (struct rt_jit_slab *)env->vm->jit_slab_head;
	succeeded = true;
	while (slab != NULL) {
		next = slab->next;
		if (!rt_jit_unmap_memory_region(slab->base, slab->size))
			succeeded = false;

		noct_free(slab);
		slab = next;
	}

	/* Reset the VM slab list pointers. */
	env->vm->jit_slab_head = NULL;
	env->vm->jit_slab_tail = NULL;
	env->vm->jit_slab_current = NULL;

	/* Report if any slab unmap failed. */
	if (!succeeded)
		return false;

	/* Succeeded: all JIT slabs are freed. */
	return true;
}

/* Check whether JIT memory diagnostics are enabled. */
static bool
jit_debug_enabled(void)
{
#ifdef DEBUG_DUMP
	return true;
#else
	return false;
#endif
}

/* Print a JIT memory operation when diagnostics are enabled. */
static void
jit_debug_memory(
	const char *operation,
	size_t size,
	bool success,
	unsigned long error)
{
	/* Skip output unless debug diagnostics are enabled. */
	if (!jit_debug_enabled())
		return;

#ifdef DEBUG_DUMP
	printf("noct-jit-memory: %s size=%lu status=%s",
	       operation,
	       (unsigned long)size,
	       success ? "ok" : "failed");
	if (!success)
		printf(" error=%lu", error);

	putchar('\n');
#else
	UNUSED_PARAMETER(operation);
	UNUSED_PARAMETER(size);
	UNUSED_PARAMETER(success);
	UNUSED_PARAMETER(error);
#endif
}

/* Return detected SIMD capabilities without environment overrides. */
#if defined(NOCT_USE_OPTIMIZER)
static uint32_t
jit_apply_simd_max(
	uint32_t detected)
{
#ifdef DEBUG_DUMP
	return detected;
#else
	return detected;
#endif
}
#endif

/* Get the OS page size. */
static size_t
jit_page_size(void)
{
#if defined(_WIN32)
	SYSTEM_INFO info;

	GetSystemInfo(&info);
	return (size_t)info.dwPageSize;
#elif defined(NOCT_TARGET_DOS) || defined(NOCT_TARGET_PC98BE)
	return 16;
#elif defined(NOCT_TARGET_ZEDBSD)
	return 4096;
#else
	long size;

	/* Query the POSIX page size and fall back to 4096 if unavailable. */
	size = sysconf(_SC_PAGESIZE);
	if (size > 0)
		return (size_t)size;

	return 4096;
#endif
}

/* Align value up to the next multiple of alignment. */
static size_t
jit_align_up(
	size_t value,
	size_t alignment)
{
	/* Round up to the nearest alignment boundary. */
	return (value + alignment - 1) / alignment * alignment;
}

/* Allocate and map a new JIT code slab for the environment. */
static bool
jit_slab_allocate(
	struct rt_env *env,
	size_t requested_size,
	struct rt_jit_slab **result)
{
	struct rt_jit_slab *slab;
	size_t size;
	size_t page_size;

	/* Clamp the requested size between one OS page and the VM code limit. */
	page_size = jit_page_size();
	if (requested_size == 0 || requested_size > rt_jit_get_code_size(env))
		requested_size = rt_jit_get_code_size(env);
	if (requested_size < page_size)
		requested_size = page_size;

	size = jit_align_up(requested_size, page_size);

	/* Allocate the slab descriptor. */
	slab = noct_malloc(sizeof(*slab));
	if (slab == NULL) {
		rt_out_of_memory(env);
		return false;
	}

	memset(slab, 0, sizeof(*slab));

	/* Map the writable code buffer for the slab. */
	if (!rt_jit_map_memory_region((void **)&slab->base, size)) {
		noct_free(slab);
		rt_error(env, N_TR("Memory mapping failed."));
		return false;
	}

	/* Initialize slab pointers and append to the VM's slab list. */
	slab->current = slab->base;
	slab->committed = slab->base;
	slab->end = slab->base + size;
	slab->size = size;
	if (env->vm->jit_slab_tail != NULL)
		((struct rt_jit_slab *)env->vm->jit_slab_tail)->next = slab;
	else
		env->vm->jit_slab_head = (void *)slab;

	env->vm->jit_slab_tail = (void *)slab;
	env->vm->jit_slab_current = (void *)slab;
	*result = slab;

	/* Succeeded: new slab is mapped and active. */
	return true;
}

#else /* defined(NOCT_USE_JIT) */

/*
 * Stub for non-JIT build.
 */

#include "runtime.h"

/*
 * Generate a JIT-compiled code for a function.
 */
bool
jit_build(
	struct rt_env *env,
	struct rt_func *func)
{
	UNUSED_PARAMETER(env);
	UNUSED_PARAMETER(func);

	/* stub */
	return false;
}

/*
 * Commit written code.
 */
bool
jit_commit(
	struct rt_env *env)
{
	UNUSED_PARAMETER(env);

	/* stub */
	return true;
}

/*
 * Free a JIT-compiled code for a function.
 */
bool
jit_free(
	struct rt_env *env)
{
	UNUSED_PARAMETER(env);

	/* stub */
	return true;
}

#endif /* defined(NOCT_USE_JIT) */
