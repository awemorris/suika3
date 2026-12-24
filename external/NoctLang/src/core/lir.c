/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * LIR: Low-level Intermediate Representation
 */

#include <noct/noct.h>
#include "lir.h"
#include "hir.h"
#include "bytecode.h"

#if defined(NOCT_USE_OPTIMIZER)
#include "fast.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <assert.h>

/*
 * File-wide macros and constants.
 */

/* False assertions for unreachable paths and invalid opcodes. */
#define NEVER_COME_HERE		0
#define INVALID_OPCODE		0

/* Debug prints (if defined). */
#undef DEBUG_DUMP_BLOCK_ORDER
#undef DEBUG_DUMP_LIR
#undef DEBUG_DUMP_VFOR

/* Bytecode emission buffer size in bytes. */
#define BYTECODE_BUF_SIZE	65536

/* Maximum relocation entries per function. */
#define LOC_MAX			1024

/* Relocation target kinds. */
#define LOC_BLOCK_TOP		0
#define LOC_BLOCK_CONTINUE	1
#define LOC_ABSOLUTE		2

/*
 * Typed-op emission constants (docs/design/07-typed-ops.md).
 *
 * lir_expr_proven_type() answers "what tag does this expression provably
 * carry at runtime?" using only local, already-computed facts.
 * TYPED_UNKNOWN is always sound.
 */
#define TYPED_UNKNOWN		(-1)
#define TYPED_INT		NOCT_VALUE_INT
#define TYPED_LONG		NOCT_VALUE_LONG
#define TYPED_FLOAT		NOCT_VALUE_FLOAT
#define TYPED_DOUBLE		NOCT_VALUE_DOUBLE

#ifdef NOCT_USE_OPTIMIZER
/*
 * Bytecode owns 16 logical vector registers.  A JIT whose native mapping is
 * smaller consumes OP_VINDEX_HINT before the first vector instruction and
 * selects its direct-scalar vector tier for the whole region.
 */
#define VFOR_VREG_MAX		16
#define VFOR_MAX_CONSTS		8
#define VFOR_MAX_LOCALS		8
#define VFOR_CACHE_CANDIDATE_MAX 32
#define VFOR_CACHE_MAX		4
#endif

/*
 * Enums.
 */

/*
 * Meet-lattice state of a VM frame slot's runtime value tag.
 *
 * Every slot starts UNSEEN, becomes FIXED on its first primitive-typed
 * definition, and widens to DYNAMIC if any later definition disagrees.
 */
enum lir_tmp_type_state {
	LIR_TMP_TYPE_UNSEEN,
	LIR_TMP_TYPE_FIXED,
	LIR_TMP_TYPE_DYNAMIC
};

/*
 * Structures and type definitions.
 */

/*
 * One pending jump-target relocation in the function bytecode buffer.
 *
 * Recorded while emitting jumps and patched in patch_block_address() once
 * all blocks and the OP_TMPVAR_TYPE prefix have final byte offsets.
 */
struct loc_entry {
	/* Relocation kind (LOC_BLOCK_TOP, LOC_BLOCK_CONTINUE, LOC_ABSOLUTE). */
	int type;

	/* Byte offset of the 32-bit target field in the bytecode buffer. */
	uint32_t offset;

	/* Target HIR block for block-relative relocations, or NULL. */
	struct hir_block *block;

	/* Absolute bytecode offset for LOC_ABSOLUTE relocations. */
	uint32_t addr;
};

#ifdef NOCT_USE_OPTIMIZER
/*
 * One candidate or selected subexpression for loop-header caching.
 *
 * Tracks occurrence count, expression size, assigned home vreg, and whether
 * the cache has already been materialized in the current pass.
 */
struct vfor_cache_entry {
	struct hir_expr *expr;
	int count;
	int size;
	int reg;
	bool emitted;
};

/*
 * Register allocation and caching plan for one vectorized strip loop.
 *
 * Collects constants, invariant locals, body temporaries, and header-cached
 * subexpressions so budget checks and bytecode emission agree on every vreg.
 */
struct vfor_plan {
	struct hir_block *loop;
	const char *counter;
	int counter_tmpvar;

	/* Integer value or IEEE-754 float bit pattern. */
	uint32_t consts[VFOR_MAX_CONSTS];

	uint8_t const_type[VFOR_MAX_CONSTS];
	int const_count;
	const char *inv[VFOR_MAX_LOCALS];
	uint8_t inv_type[VFOR_MAX_LOCALS];
	int inv_count;
	const char *temp[VFOR_MAX_LOCALS];
	uint8_t temp_type[VFOR_MAX_LOCALS];
	bool temp_induction[VFOR_MAX_LOCALS];
	int temp_count;
	int stack_base;
	int required_vregs;
	struct vfor_cache_entry cache_candidate[VFOR_CACHE_CANDIDATE_MAX];
	int cache_candidate_count;
	struct vfor_cache_entry cache[VFOR_CACHE_MAX];
	int cache_count;
	bool is_float;
	bool force_scalar;
	uint8_t native_requirements;
};
#endif

/*
 * File-scope variables.
 */

/*
 * Scratch bytecode buffer for the function currently being lowered.
 *
 * Allocated to BYTECODE_BUF_SIZE at the start of lir_build() and freed once
 * copied into the finished lir_func (or on failure).
 */
static uint8_t *bytecode;

/* Current write cursor (byte length) in the bytecode buffer. */
static uint32_t bytecode_top;

/*
 * Temporary-variable stack watermark and per-function slot high-water counts.
 *
 * tmpvar_local_count holds slots reserved for named locals and $return;
 * tmpvar_top tracks live compiler temporaries above it; tmpvar_count tracks
 * the maximum slot index reached.
 */
static uint32_t tmpvar_top;
static uint32_t tmpvar_count;
static uint32_t tmpvar_local_count;

/*
 * Slots which a function may use for its locals and compiler temporaries.
 *
 * A frame is one slot larger than the number of slots in use.
 */
#define LIR_SLOT_MAX		(LIR_TMPVAR_MAX - 1)

/*
 * Per-slot runtime tag lattice state and proven fixed type.
 *
 * Populated during lir_build() and emitted as OP_TMPVAR_TYPE prefixes
 * before the function body.
 */
static uint8_t tmpvar_type_state[LIR_TMPVAR_MAX];
static int8_t tmpvar_fixed_type[LIR_TMPVAR_MAX];

/*
 * Tracks whether a compiler-temp slot recorded a direct/manual definition
 * before its lifetime ended, so reused frame slots stay sound.
 */
static bool tmpvar_lifetime_noted[LIR_TMPVAR_MAX];

/* Primitive ordinary-local annotations checked at every definition. */
static int8_t tmpvar_contract_type[LIR_TMPVAR_MAX];

/* ABI/prologue metadata for the function currently being built. */
static bool has_vector_ops;
static bool has_fma_ops;

/* Per-function virtual PBASE allocation IDs (0/1 are currently useful). */
static uint8_t pbase_hint_next;

/* Typed-op emission counters and disable flag, reset per lir_build(). */
static int typed_emit_int_count;
static int typed_emit_float_count;
static int typed_generic_count;
static int typed_emit_checked_div_count;
static bool typed_disabled;
static int materialize_emit_count;

/*
 * Jump-target relocation table for the function currently being built.
 *
 * Reset to zero at the start of lir_build() and resolved in
 * patch_block_address().
 */
static struct loc_entry loc_tbl[LOC_MAX];
static int loc_count;

/*
 * Diagnostic file name, source line, and error message buffer.
 *
 * Retained across lir_build() failure so callers can query them until
 * lir_cleanup() frees lir_file_name.
 */
static char *lir_file_name;
static int lir_error_line;
static char lir_error_message[1024];

/* Name of the function being lowered, valid only during lir_build(). */
static const char *lir_func_name;

/* Optimization level and line-info emission flag configured by the caller. */
int lir_optimize_level = 0;
static bool lir_lineinfo = true;

/*
 * Forward declarations.
 */

static uint32_t lir_count_local(struct hir_block *func);
static bool lir_visit_block(struct hir_block *block);
static bool lir_visit_basic_block(struct hir_block *block);
static bool lir_emit_implicit_return(void);
static bool lir_check_succ_loop_head(struct hir_block *block, struct hir_block **loop);
static bool lir_visit_if_block(struct hir_block *block);
static bool lir_visit_for_block(struct hir_block *block);
static bool lir_visit_for_range_block(struct hir_block *block);
static bool lir_visit_for_kv_block(struct hir_block *block);
static bool lir_visit_for_v_block(struct hir_block *block);
static int lir_get_local_index(struct hir_block *block, const char *symbol);
#if defined(NOCT_USE_OPTIMIZER)
static struct hir_local *lir_get_local_by_index(struct hir_block *block, int index);
#endif
static bool lir_visit_while_block(struct hir_block *block);
static bool lir_visit_stmt(struct hir_block *parent, struct hir_stmt *stmt);
static bool lir_check_lhs_local(struct hir_block *block, struct hir_expr *lhs, int *rhs_tmpvar);
static bool lir_visit_expr(int dst_tmpvar, struct hir_expr *expr, struct hir_block *block);
static void lir_note_tmpvar_type(int tmpvar, int type);
static bool lir_visit_binary_expr(int dst_tmpvar, struct hir_expr *expr, struct hir_block *block);
static bool lir_visit_unary_expr(int dst_tmpvar, struct hir_expr *expr, struct hir_block *block);
static bool lir_patch_u32(uint32_t at, uint32_t value);
static bool lir_cond_needs_normalize(struct hir_expr *expr, struct hir_block *block);
static bool lir_visit_cond_expr(int dst_tmpvar, struct hir_expr *expr, struct hir_block *block);
static bool lir_visit_logical_expr(int dst_tmpvar, struct hir_expr *expr, struct hir_block *block);
static bool lir_visit_dot_expr(int dst_tmpvar, struct hir_expr *expr, struct hir_block *block);
static bool lir_visit_capture_expr(int dst_tmpvar, struct hir_expr *expr, struct hir_block *block);
static bool lir_visit_call_expr(int dst_tmpvar, struct hir_expr *expr, struct hir_block *block);
static bool lir_visit_thiscall_expr(int dst_tmpvar, struct hir_expr *expr, struct hir_block *block);
static bool lir_visit_array_expr(int dst_tmpvar, struct hir_expr *expr, struct hir_block *block);
static bool lir_visit_dict_expr(int dst_tmpvar, struct hir_expr *expr, struct hir_block *block);
static bool lir_visit_new_expr(int dst_tmpvar, struct hir_expr *expr, struct hir_block *block);
static bool lir_visit_term(int dst_tmpvar, struct hir_term *term, struct hir_block *block);
static bool lir_visit_symbol_term(int dst_tmpvar, struct hir_term *term, struct hir_block *block);
static bool lir_visit_int_term(int dst_tmpvar, struct hir_term *term);
static bool lir_visit_long_term(int dst_tmpvar, struct hir_term *term);
static bool lir_visit_float_term(int dst_tmpvar, struct hir_term *term);
static bool lir_visit_double_term(int dst_tmpvar, struct hir_term *term);
static bool lir_visit_string_term(int dst_tmpvar, struct hir_term *term);
static bool lir_visit_empty_array_term(int dst_tmpvar, struct hir_term *term);
static bool lir_visit_empty_dict_term(int dst_tmpvar, struct hir_term *term);
static struct hir_block *lir_root_func(struct hir_block *block);
static bool lir_increment_tmpvar(int *tmpvar_index);
static bool lir_decrement_tmpvar(int tmpvar_index);
static bool lir_put_opcode(uint8_t opcode);
static bool lir_put_tmpvar(uint16_t index);
static bool lir_put_imm8(uint8_t imm);
static bool lir_put_imm32(uint32_t imm);
static bool lir_put_imm64(uint64_t imm);
static bool lir_put_branch_addr(struct hir_block *block);
static bool lir_put_continue_addr(struct hir_block *block);
static bool lir_put_absolute_addr(uint32_t addr);
static bool lir_put_string(const char *s);
static bool lir_put_u8(uint8_t b);
static bool lir_put_u16(uint16_t b);
static bool lir_put_u32(uint32_t b);
static bool lir_put_u64(uint64_t b);
static void patch_block_address(uint32_t prefix);
static void lir_fatal(const char *msg, ...);
static void lir_too_many_slots(void);
static void lir_out_of_memory(void);
static void lir_free_func_body(struct lir_func *func);

#if defined(NOCT_USE_OPTIMIZER)
static bool lir_put_materialize_type(int tmpvar, int type);
static bool lir_prepend_tmpvar_types(uint32_t *prefix);
static bool lir_visit_abce_unary_expr(int dst_tmpvar, struct hir_expr *expr, struct hir_block *block);
static bool lir_visit_abce_typetest_expr(int dst_tmpvar, struct hir_expr *expr, struct hir_block *block);
static int lir_promote_numeric_type(int a, int b);
static int lir_symbol_proven_type(const char *symbol, struct hir_block *block);
static int lir_expr_proven_type(struct hir_expr *expr, struct hir_block *block);
static int lir_typed_binary_opcode(struct hir_expr *expr, struct hir_block *block);
static int lir_typecheck_code(int type, int packed_type, bool restricted, bool is_return, bool is_local);
static bool lir_emit_return_check(struct hir_block *block);
#endif

#ifdef NOCT_USE_OPTIMIZER
static int lir_vfor_local_type(struct vfor_plan *plan, const char *sym);
static int lir_vfor_expr_type(struct vfor_plan *plan, struct hir_expr *e);
static struct hir_expr *lir_vfor_strip_par(struct hir_expr *e);
static bool lir_vfor_expr_equal(struct hir_expr *a, struct hir_expr *b);
static int lir_vfor_expr_size(struct hir_expr *e);
static bool lir_vfor_cache_eligible(struct vfor_plan *plan, struct hir_expr *e);
static bool lir_vfor_cache_reads_body_temp(struct vfor_plan *plan, struct hir_expr *e);
static void lir_vfor_cache_collect(struct vfor_plan *plan, struct hir_expr *e);
static int lir_vfor_expr_occurrences(struct hir_expr *haystack, struct hir_expr *needle);
static int lir_vfor_cached_reg(struct vfor_plan *plan, struct hir_expr *e);
static int lir_vfor_physical_reg(struct vfor_plan *plan, int reg);
static int lir_vfor_term_vreg(struct vfor_plan *plan, struct hir_expr *e);
static int lir_vfor_value_vreg(struct vfor_plan *plan, struct hir_expr *e);
static bool lir_vfor_fma_parts(struct vfor_plan *plan, struct hir_expr *e, struct hir_expr **a, struct hir_expr **b, struct hir_expr **c);
static int lir_vfor_fma_factor_need(struct vfor_plan *plan, struct hir_expr *a, struct hir_expr *b);
static int lir_vfor_scratch_need(struct vfor_plan *plan, struct hir_expr *e);
static bool lir_vfor_plan_fits(struct vfor_plan *plan, struct hir_block *block, int home_count);
static bool lir_vfor_collect(struct vfor_plan *plan, struct hir_expr *e);
static bool lir_vfor_put3(int op, int a_is_imm8, int a, int b_is_imm8, int b, int c_is_imm8, int c, int c_present);
static bool lir_vfor_expr_reads(struct hir_expr *e, const char *sym);
static int lir_vfor_compare_predicate(int hir_type);
static bool lir_vfor_select_minmax(struct vfor_plan *plan, struct hir_expr *e, int *op, struct hir_expr **x, struct hir_expr **bound);
static bool lir_vfor_emit_fma(struct vfor_plan *plan, int dst, int sp, struct hir_expr *e);
static bool lir_vfor_expr(struct vfor_plan *plan, int dst, int sp, struct hir_expr *e);
static bool lir_visit_vfor_block(struct hir_block *block);
static bool lir_ploop_has_control(struct hir_block *loop);
#endif

/*
 * Public function definitions.
 */

/*
 * Builds an LIR function from an HIR function.
 *
 * Lowers all HIR blocks into bytecode, prepends slot-type metadata, patches
 * jump relocations, and populates the output lir_func descriptor.
 */
bool
lir_build(
	struct hir_block *hir_func,
	struct lir_func **lir_func)
{
	struct hir_block *cur_block;
	struct hir_local *local;
	uint32_t prefix;
	uint32_t i;
#if defined(NOCT_USE_OPTIMIZER)
	uint32_t k;
	int check_type;
#endif
	bool ok;
#ifdef DEBUG_DUMP
	uint32_t fixed;
	uint32_t dynamic;
	uint32_t ti;
#endif

	assert(hir_func != NULL);
	assert(hir_func->type == HIR_BLOCK_FUNC);
	assert(lir_func != NULL);

	/* Clears the caller's output pointer before lowering begins. */
	*lir_func = NULL;
	prefix = 0;

	/* Copies the source file name for error reporting. */
	noct_free(lir_file_name);
	lir_file_name = NULL;
	lir_file_name = noct_strdup(hir_func->val.func.file_name);
	if (lir_file_name == NULL) {
		lir_out_of_memory();
		return false;
	}

	/* Allocates a fresh bytecode scratch buffer. */
	if (bytecode != NULL) {
		noct_free(bytecode);
		bytecode = NULL;
	}

	bytecode = noct_calloc(BYTECODE_BUF_SIZE, 1);
	if (bytecode == NULL) {
		lir_out_of_memory();
		noct_free(bytecode);
		bytecode = NULL;
		return false;
	}

	/* Resets per-function bytecode and typed-op emission state. */
	bytecode_top = 0;
	has_vector_ops = false;
	has_fma_ops = false;
	pbase_hint_next = 0;
	typed_emit_int_count = 0;
	typed_emit_float_count = 0;
	typed_generic_count = 0;
	typed_emit_checked_div_count = 0;
	materialize_emit_count = 0;
#ifdef DEBUG_DUMP
	typed_disabled = false;
#else
	typed_disabled = false;
#endif

	/* Names the function in the diagnostics raised before its first block. */
	lir_func_name = hir_func->val.func.name;
	lir_error_line = hir_func->line;
	if (hir_func->val.func.inner != NULL)
		lir_error_line = hir_func->val.func.inner->line;

	/* Rejects locals that do not fit before they index the slot tables. */
	tmpvar_top = lir_count_local(hir_func);
	if (tmpvar_top > LIR_SLOT_MAX) {
		lir_too_many_slots();
		return false;
	}

	/* Initializes temporary-variable slot counts and type-lattice tables. */
	if (tmpvar_top == 0) {
		/* Reserves slot 0 for the return value. */
		tmpvar_top = 1;
	}

	tmpvar_count = tmpvar_top;
	tmpvar_local_count = tmpvar_top;
	memset(tmpvar_type_state, LIR_TMP_TYPE_UNSEEN, sizeof(tmpvar_type_state));
	memset(tmpvar_fixed_type, -1, sizeof(tmpvar_fixed_type));
	memset(tmpvar_contract_type, -1, sizeof(tmpvar_contract_type));
	memset(tmpvar_lifetime_noted, 0, sizeof(tmpvar_lifetime_noted));

	/* Records declared primitive contracts and proven types for locals. */
	local = hir_func->val.func.local;
	while (local != NULL) {
		if ((lir_optimize_level >= 1 ||
		     hir_func->val.func.is_fast) &&
		    !local->is_parameter &&
		    (local->declared_type == NOCT_VALUE_INT ||
		     local->declared_type == NOCT_VALUE_LONG ||
		     local->declared_type == NOCT_VALUE_FLOAT ||
		     local->declared_type == NOCT_VALUE_DOUBLE))
			tmpvar_contract_type[local->index] = (int8_t)local->declared_type;

		lir_note_tmpvar_type(local->index, local->proven_type);
		local = local->next;
	}

	/* Resets the relocation table for this function. */
	loc_count = 0;

#if defined(NOCT_USE_OPTIMIZER)
	/* Emits parameter type checks at entry for -O1+ and __fast functions. */
	if (lir_optimize_level >= 1 || hir_func->val.func.is_fast) {
		/* Checks each typed parameter slot against its declared contract. */
		for (k = 0; k < hir_func->val.func.param_count; k++) {
			if (hir_func->val.func.param_type[k] < 0)
				continue;

			check_type = lir_typecheck_code(hir_func->val.func.param_type[k],
							hir_func->val.func.param_packed_type[k],
							hir_func->val.func.param_restricted[k],
							false,
							false);

			ok = lir_put_opcode(OP_CHECKTYPE);
			if (!ok)
				return false;

			ok = lir_put_tmpvar((uint16_t)k);
			if (!ok)
				return false;

			ok = lir_put_imm8((uint8_t)check_type);
			if (!ok)
				return false;
		}
	}
#endif

	/* Lowers every HIR block in the function body. */
	cur_block = hir_func->val.func.inner;
	while (cur_block != NULL) {
		ok = lir_visit_block(cur_block);
		if (!ok)
			return false;

		if (cur_block->stop) {
			assert(cur_block->succ->type == HIR_BLOCK_END);
			cur_block->succ->addr = (uint32_t)bytecode_top;
			break;
		}

		cur_block = cur_block->succ;
	}

#if defined(NOCT_USE_OPTIMIZER)
	/* Prepends OP_TMPVAR_TYPE metadata before the lowered body. */
	ok = lir_prepend_tmpvar_types(&prefix);
	if (!ok)
		return false;
#endif

	/* Resolves all jump relocations with the final prefix offset. */
	patch_block_address(prefix);

	/* Allocates the output lir_func descriptor. */
	*lir_func = noct_calloc(1, sizeof(struct lir_func));
	if (*lir_func == NULL) {
		lir_out_of_memory();
		return false;
	}

	(*lir_func)->is_fast = false;
	(*lir_func)->fast_info = NULL;

#if defined(NOCT_USE_OPTIMIZER)
	/* Attaches __fast signature metadata when fast optimization succeeded. */
	(*lir_func)->is_fast = hir_func->val.func.fast_optimized;
	if ((*lir_func)->is_fast) {
		if (hir_func->val.func.fast_info == NULL) {
			lir_fatal(N_TR("Invalid __fast function signature."));
			goto fail_func;
		}

		(*lir_func)->fast_info = fast_info_clone(hir_func->val.func.fast_info);
		if ((*lir_func)->fast_info == NULL) {
			lir_out_of_memory();
			goto fail_func;
		}
	}
#endif

	/* Copies the function name. */
	(*lir_func)->func_name = noct_strdup(hir_func->val.func.name);
	if ((*lir_func)->func_name == NULL) {
		lir_out_of_memory();
		goto fail_func;
	}

	/* Initializes parameter type descriptors and return contract fields. */
	(*lir_func)->param_count = hir_func->val.func.param_count;
	for (i = 0; i < LIR_PARAM_SIZE; i++) {
		(*lir_func)->param_type[i] = -1;
		(*lir_func)->param_packed_type[i] = -1;
		(*lir_func)->param_restricted[i] = false;
	}

	/* Copies declared parameter types from HIR. */
	for (i = 0; i < hir_func->val.func.param_count; i++) {
		(*lir_func)->param_type[i] = hir_func->val.func.param_type[i];
		(*lir_func)->param_packed_type[i] = hir_func->val.func.param_packed_type[i];
		(*lir_func)->param_restricted[i] = hir_func->val.func.param_restricted[i];
	}

	(*lir_func)->return_type = hir_func->val.func.return_type;
	(*lir_func)->return_packed_type = hir_func->val.func.return_packed_type;
	(*lir_func)->return_type_checked = false;
	if ((lir_optimize_level >= 2 || hir_func->val.func.is_fast) &&
	    (*lir_func)->return_type >= 0)
		(*lir_func)->return_type_checked = true;

	/* Copies parameter symbol names. */
	for (i = 0; i < hir_func->val.func.param_count; i++) {
		(*lir_func)->param_name[i] = noct_strdup(hir_func->val.func.param_name[i]);
		if ((*lir_func)->param_name[i] == NULL) {
			lir_out_of_memory();
			goto fail_func;
		}
	}

	/* Copies the finished bytecode into the function descriptor. */
	if (bytecode_top != 0) {
		(*lir_func)->bytecode = noct_malloc((size_t)bytecode_top);
		if ((*lir_func)->bytecode == NULL) {
			lir_out_of_memory();
			goto fail_func;
		}

		memcpy((*lir_func)->bytecode, bytecode, (size_t)bytecode_top);
	} else {
		(*lir_func)->bytecode = NULL;
	}

	(*lir_func)->bytecode_size = bytecode_top;
	noct_free(bytecode);
	bytecode = NULL;

	/* Copies the source file name into the function descriptor. */
	(*lir_func)->file_name = noct_strdup(hir_func->val.func.file_name);
	if ((*lir_func)->file_name == NULL) {
		lir_out_of_memory();
		goto fail_func;
	}

	/* Records frame slot high-water mark and vector/FMA flags. */
	(*lir_func)->tmpvar_size = tmpvar_count + 1;
	(*lir_func)->has_vector_ops = has_vector_ops;
	(*lir_func)->has_fma_ops = has_fma_ops;

#ifdef DEBUG_DUMP_LIR
	lir_dump(*lir_func);
#endif

#if !defined(NOCT_TARGET_ANDROID)
#ifdef DEBUG_DUMP
	/* Prints typed-op and tag-store diagnostics when debug dumps are enabled. */
	printf("TYPED: %s: emitted=%d (int=%d float=%d) sites_generic=%d checked_div=%d\n",
	       hir_func->val.func.name != NULL ? hir_func->val.func.name : "?",
	       typed_emit_int_count + typed_emit_float_count,
	       typed_emit_int_count,
	       typed_emit_float_count,
	       typed_generic_count,
	       typed_emit_checked_div_count);

	fixed = 0;
	dynamic = 0;
	for (ti = 0; ti < tmpvar_count; ti++) {
		if (tmpvar_type_state[ti] == LIR_TMP_TYPE_FIXED)
			fixed++;
		else
			dynamic++;
	}

	printf("TAGSTORE: %s: fixed_slots=%u dynamic_slots=%u materialize_ops=%d\n",
	       hir_func->val.func.name != NULL ? hir_func->val.func.name : "?",
	       fixed,
	       dynamic,
	       materialize_emit_count);
#endif
#endif

	/* Succeeded: returns the constructed LIR function. */
	return true;

fail_func:
	lir_free_func_body(*lir_func);
	*lir_func = NULL;

	return false;
}

/*
 * Frees a constructed LIR function and clears the file-name diagnostic state.
 */
void
lir_cleanup(
	struct lir_func *func)
{
	assert(func != NULL);

	/* Releases the function body and diagnostic file-name copy. */
	lir_free_func_body(func);
	noct_free(lir_file_name);
	lir_file_name = NULL;
}

/*
 * Returns the source file name recorded for the current LIR build.
 */
const char *
lir_get_file_name(void)
{
	/* Returns the stored diagnostic file name. */
	return lir_file_name;
}

/*
 * Returns the source line number where the last LIR error occurred.
 */
int
lir_get_error_line(void)
{
	/* Returns the stored diagnostic line number. */
	return lir_error_line;
}

/*
 * Returns the formatted error message from the last LIR failure.
 */
const char *
lir_get_error_message(void)
{
	/* Returns the stored diagnostic message buffer. */
	return lir_error_message;
}

/*
 * Sets the optimization level used during LIR lowering.
 */
void
lir_set_optimize_level(
	int level)
{
	/* Stores the requested optimization level. */
	lir_optimize_level = level;
}

/*
 * Enables or disables OP_LINEINFO emission in generated bytecode.
 */
void
lir_set_lineinfo(
	bool enable)
{
	/* Stores whether line-number opcodes are emitted. */
	lir_lineinfo = enable;
}

/* Local immediate decoders used only by lir_dump(). */
#define IMM1(d) imm1(&pc, &d)
#define IMM2(d) imm2(&pc, &d)
#define IMM4(d) imm4(&pc, &d)
#define IMM8(d) imm8(&pc, &d)
#define IMMS(d) imms(&pc, &d)

/* Reads a 1-byte immediate and advances the dump cursor. */
static INLINE void
imm1(
	uint8_t **pc,
	uint8_t *ret)
{
	*ret = **pc;
	(*pc) += 1;
}

/* Reads a big-endian 2-byte immediate and advances the dump cursor. */
static INLINE void
imm2(
	uint8_t **pc,
	uint16_t *ret)
{
	uint32_t b0;
	uint32_t b1;

	b0 = **pc;
	b1 = *((*pc) + 1);
	*ret = (uint16_t)((b0 << 8) | b1);
	(*pc) += 2;
}

/* Reads a big-endian 4-byte immediate and advances the dump cursor. */
static INLINE void
imm4(
	uint8_t **pc,
	uint32_t *ret)
{
	uint32_t b0;
	uint32_t b1;
	uint32_t b2;
	uint32_t b3;

	b0 = **pc;
	b1 = *((*pc) + 1);
	b2 = *((*pc) + 2);
	b3 = *((*pc) + 3);
	*ret = (uint32_t)((b0 << 24) | (b1 << 16) | (b2 << 8) | b3);
	(*pc) += 4;
}

/* Reads a big-endian 8-byte immediate and advances the dump cursor. */
static INLINE void
imm8(
	uint8_t **pc,
	uint64_t *ret)
{
	uint32_t b0;
	uint32_t b1;
	uint32_t b2;
	uint32_t b3;
	uint32_t b4;
	uint32_t b5;
	uint32_t b6;
	uint32_t b7;

	b0 = **pc;
	b1 = *((*pc) + 1);
	b2 = *((*pc) + 2);
	b3 = *((*pc) + 3);
	b4 = *((*pc) + 4);
	b5 = *((*pc) + 5);
	b6 = *((*pc) + 6);
	b7 = *((*pc) + 7);
	*ret = ((uint64_t)b0 << 56) |
	       ((uint64_t)b1 << 48) |
	       ((uint64_t)b2 << 40) |
	       ((uint64_t)b3 << 32) |
	       ((uint64_t)b4 << 24) |
	       ((uint64_t)b5 << 16) |
	       ((uint64_t)b6 << 8) |
	       ((uint64_t)b7);
	(*pc) += 8;
}

/* Reads a NUL-terminated string immediate and advances the dump cursor. */
static INLINE void
imms(
	uint8_t **pc,
	const char **ret)
{
	(*pc) += 8;
	*ret = (const char *)*pc;
	(*pc) += strlen((const char *)*pc) + 1;
}

/*
 * Dumps a disassembled listing of an LIR function's bytecode to stdout.
 */
void
lir_dump(
	struct lir_func *func)
{
	uint8_t *pc;
	uint8_t *end;
	int opcode;
	int ofs;
	uint32_t line;
	uint16_t dst;
	uint16_t src;
	uint16_t src1;
	uint16_t src2;
	uint32_t val;
	uint64_t val64;
	float val_f;
	double val_d;
	const char *str;
	uint8_t step;
	uint32_t target;
	uint16_t index;
	uint16_t dict;
	const char *symbol;
	uint16_t obj;
	uint16_t func_slot;
	uint8_t arg_count;
	uint16_t arg;
	int i;
#if defined(NOCT_USE_OPTIMIZER)
	static const char *vec_name[] = {
		"VLOADI32X4", "VSTOREI32X4", "VSPLATI32",
		"VGETLANEI32", "VMOV128",
		"VADDI32X4", "VSUBI32X4", "VMULI32X4",
		"VAND128", "VOR128", "VXOR128",
		"VSHLI32X4", "VSHRI32X4",
		"VLOADF32X4", "VSTOREF32X4", "VSPLATF32",
		"VGETLANEF32", "VADDF32X4", "VSUBF32X4",
		"VMULF32X4", "VDIVF32X4",
		"VCVTI32F32X4", "VCVTF32I32X4"
	};
	static const char *typed_name[] = {
		"IADD", "ISUB", "IMUL", "IDIV", "IMOD",
		"IAND", "IOR", "IXOR", "ISHL", "ISHR",
		"ILT", "ILTE", "IGT", "IGTE",
		"FADD", "FSUB", "FMUL", "FDIV",
		"FLT", "FLTE", "FGT", "FGTE"
	};
	uint8_t base_id;
	uint8_t type;
	uint16_t base;
	uint16_t o;
	uint16_t slot;
	const char *nm;
	uint16_t t1;
	uint16_t t2;
	uint8_t i1;
	uint8_t i2;
	uint8_t i3;
	uint16_t index_tmp;
	uint16_t stop_tmp;
	uint16_t remaining_tmp;
	uint8_t required_vregs;
	uint8_t lanes;
	uint8_t flags;
	uint16_t tmp;
	uint16_t value;
	uint8_t decrement;
	uint8_t vd;
	uint8_t vs;
	uint8_t imm;
	uint8_t shift;
	uint8_t va;
	uint8_t vb;
	uint8_t vc;
	uint8_t pred;
	uint8_t vm;
	uint8_t vt;
	uint8_t vf;
	uint8_t vi;
	uint16_t state;
	uint16_t step16;
	uint16_t plen;
#endif

	/* Sets the disassembly range over the function's bytecode buffer. */
	pc = func->bytecode;
	end = func->bytecode + func->bytecode_size;

	/* Decodes and prints each bytecode instruction in sequence. */
	while (pc < end) {
		ofs = (int)(ptrdiff_t)(pc - func->bytecode);
		opcode = *pc++;

		/* Formats the instruction according to its opcode. */
		switch (opcode) {
		case OP_LINEINFO:
			IMM4(line);
			printf("%04d: LINEINFO(line:%d)\n", ofs, line);
			break;
		case OP_NOP:
			pc++;
			break;
		case OP_ASSIGN:
			IMM2(dst);
			IMM2(src);
			printf("%04d: ASSIGN(dst:%d, src:%d)\n", ofs, dst, src);
			break;
		case OP_ICONST:
			IMM2(dst);
			IMM4(val);
			printf("%04d: ICONST(dst:%d, val:%d)\n", ofs, dst, val);
			break;
		case OP_LICONST:
			IMM2(dst);
			IMM8(val64);
			printf("%04d: LICONST(dst:%d, val:%" PRId64 ")\n", ofs, dst, val64);
			break;
		case OP_FCONST:
			val = 0;
			IMM2(dst);
			IMM4(val);
			val_f = *(float *)&val;
			printf("%04d: FCONST(dst:%d, val:%f)\n", ofs, dst, val_f);
			break;
		case OP_LFCONST:
			val64 = 0;
			IMM2(dst);
			IMM8(val64);
			val_d = *(double *)&val64;
			printf("%04d: LFCONST(dst:%d, val:%f)\n", ofs, dst, val_d);
			break;
		case OP_SCONST:
			IMM2(dst);
			IMMS(str);
			printf("%04d: SCONST(dst:%d, val:%s)\n", ofs, dst, str);
			break;
		case OP_ACONST:
			IMM2(dst);
			printf("%04d: ACONST(dst:%d)\n", ofs, dst);
			break;
		case OP_DCONST:
			IMM2(dst);
			printf("%04d: DCONST(dst:%d)\n", ofs, dst);
			break;
		case OP_INC:
			IMM2(dst);
			IMM1(step);
			printf("%04d: INC(dst:%d, step:%u)\n", ofs, dst, (unsigned)step);
			break;
		case OP_NOT:
			IMM2(dst);
			IMM2(src);
			printf("%04d: NOT(dst:%d, src:%d)\n", ofs, dst, src);
			break;
		case OP_COND:
			IMM2(dst);
			IMM2(src);
			printf("%04d: COND(dst:%d, src:%d)\n", ofs, dst, src);
			break;
		case OP_NEG:
			IMM2(dst);
			IMM2(src);
			printf("%04d: NEG(dst:%d, src:%d)\n", ofs, dst, src);
			break;
		case OP_ADD:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: ADD(dst:%d, src1:%d, src2: %d)\n", ofs, dst, src1, src2);
			break;
		case OP_SUB:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: SUB(dst:%d, src1:%d, src2: %d)\n", ofs, dst, src1, src2);
			break;
		case OP_MUL:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: MUL(dst:%d, src1:%d, src2: %d)\n", ofs, dst, src1, src2);
			break;
		case OP_DIV:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: DIV(dst:%d, src1:%d, src2: %d)\n", ofs, dst, src1, src2);
			break;
		case OP_MOD:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: MOD(dst:%d, src1:%d, src2: %d)\n", ofs, dst, src1, src2);
			break;
		case OP_AND:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: AND(dst:%d, src1:%d, src2: %d)\n", ofs, dst, src1, src2);
			break;
		case OP_OR:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: OR(dst:%d, src1:%d, src2: %d)\n", ofs, dst, src1, src2);
			break;
		case OP_XOR:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: XOR(dst:%d, src1:%d, src2: %d)\n", ofs, dst, src1, src2);
			break;
		case OP_SHL:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: SHL(dst:%d, src1:%d, src2: %d)\n", ofs, dst, src1, src2);
			break;
		case OP_SHR:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: SHR(dst:%d, src1:%d, src2: %d)\n", ofs, dst, src1, src2);
			break;
		case OP_LT:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: LT(dst:%d, src1:%d, src2: %d)\n", ofs, dst, src1, src2);
			break;
		case OP_LTE:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: LTE(dst:%d, src1:%d, src2: %d)\n", ofs, dst, src1, src2);
			break;
		case OP_GT:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: GT(dst:%d, src1:%d, src2: %d)\n", ofs, dst, src1, src2);
			break;
		case OP_GTE:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: GTE(dst:%d, src1:%d, src2:%d)\n", ofs, dst, src1, src2);
			break;
		case OP_EQ:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: EQ(dst:%d, src1:%d, src2:%d)\n", ofs, dst, src1, src2);
			break;
		case OP_EQI:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: EQI(dst:%d, src1:%d, src2:%d)\n", ofs, dst, src1, src2);
			break;
		case OP_NEQ:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: NEQ(dst:%d, src1:%d, src2: %d)\n", ofs, dst, src1, src2);
			break;
		case OP_LOADARRAY:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: LOADARRAY(dst:%d, arr:%d, subsc:%d)\n", ofs, dst, src1, src2);
			break;
		case OP_STOREARRAY:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: STOREARRAY(arr:%d, subsc:%d, val:%d)\n", ofs, dst, src1, src2);
			break;
		case OP_LEN:
			IMM2(dst);
			IMM2(src);
			printf("%04d: LEN(dst:%d, src:%d)\n", ofs, dst, src);
			break;
		case OP_GETDICTKEYBYINDEX:
			IMM2(dst);
			IMM2(dict);
			IMM2(index);
			printf("%04d: GETDICTKEYBYINDEX(dst:%d, dict:%d, index:%d)\n", ofs, dst, dict, index);
			break;
		case OP_GETDICTVALBYINDEX:
			IMM2(dst);
			IMM2(dict);
			IMM2(index);
			printf("%04d: GETDICTKEYBYINDEX(dst:%d, dict:%d, index:%d)\n", ofs, dst, dict, index);
			break;
		case OP_STOREDOT:
			IMM2(obj);
			IMMS(symbol);
			IMM2(src);
			printf("%04d: STOREDOT(obj:%d, symbol:%s, src:%d)\n", ofs, obj, symbol, src);
			break;
		case OP_LOADDOT:
			IMM2(dst);
			IMM2(obj);
			IMMS(symbol);
			printf("%04d: LOADDOT(dst: %d, obj:%d, symbol:%s)\n", ofs, dst, obj, symbol);
			break;
		case OP_STORESYMBOL:
			IMMS(symbol);
			IMM2(src);
			printf("%04d: STORESYMBOL(symbol:%s, src:%d)\n", ofs, symbol, src);
			break;
		case OP_LOADSYMBOL:
			IMM2(dst);
			IMMS(symbol);
			printf("%04d: LOADSYMBOL(src: %d, symbol:%s)\n", ofs, dst, symbol);
			break;
		case OP_CALL:
			IMM2(dst);
			IMM2(func_slot);
			IMM1(arg_count);
			printf("%04d: CALL(dst: %d, arg_count:%d", ofs, dst, arg_count);

			/* Prints each call argument slot index. */
			for (i = 0; i < arg_count; i++) {
				IMM2(arg);
				printf(", %d", arg);
			}

			printf(")\n");
			break;
		case OP_THISCALL:
			IMM2(dst);
			IMM2(obj);
			IMM2(func_slot);
			IMM1(arg_count);
			printf("%04d: THISCALL(dst: %d, obj: %d,arg_count:%d", ofs, dst, obj, arg_count);

			/* Prints each method call argument slot index. */
			for (i = 0; i < arg_count; i++) {
				IMM2(arg);
				printf(", %d", arg);
			}

			printf(")\n");
			break;
		case OP_JMP:
			IMM4(target);
			printf("%04d: JMP(target:%d)\n", ofs, target);
			break;
		case OP_JMPIFTRUE:
			IMM2(src);
			IMM4(target);
			printf("%04d: JMPIFTRUE(src:%d, target:%d)\n", ofs, src, target);
			break;
		case OP_JMPIFFALSE:
			IMM2(src);
			IMM4(target);
			printf("%04d: JMPIFFALSE(src:%d, target:%d)\n", ofs, src, target);
			break;
		case OP_JMPIFEQ:
			IMM2(src);
			IMM4(target);
			printf("%04d: JMPIFEQ(src:%d, target:%d)\n", ofs, src, target);
			break;
		case OP_SAFEPOINT:
			printf("%04d: SAFEPOINT()\n", ofs);
			break;
#if defined(NOCT_USE_OPTIMIZER)
		case OP_PBASE:
			IMM2(dst);
			IMM2(src);
			IMM1(base_id);
			printf("%04d: PBASE(dst:%d, src:%d, base:%u)\n", ofs, dst, src, (unsigned)base_id);
			break;
		case OP_PLEN:
			IMM2(dst);
			IMM2(src);
			printf("%04d: PLEN(dst:%d, src:%d)\n", ofs, dst, src);
			break;
		case OP_PCHECK:
			IMM2(dst);
			IMM2(src);
			IMM1(type);
			printf("%04d: PCHECK(dst:%d, src:%d, type:%d)\n", ofs, dst, src, type);
			break;
		case OP_TYPEIS:
			IMM2(dst);
			IMM2(src);
			IMM1(type);
			printf("%04d: TYPEIS(dst:%d, src:%d, type:%d)\n", ofs, dst, src, type);
			break;
		case OP_PLOAD8U:
			IMM2(dst);
			IMM2(base);
			IMM2(o);
			printf("%04d: PLOAD8U(dst:%d, base:%d, ofs:%d)\n", ofs, dst, base, o);
			break;
		case OP_PSTORE8:
			IMM2(base);
			IMM2(o);
			IMM2(src);
			printf("%04d: PSTORE8(base:%d, ofs:%d, src:%d)\n", ofs, base, o, src);
			break;
		case OP_PLOAD8S:
			IMM2(dst);
			IMM2(base);
			IMM2(o);
			printf("%04d: PLOAD8S(dst:%d, base:%d, ofs:%d)\n", ofs, dst, base, o);
			break;
		case OP_PLOAD16U:
			IMM2(dst);
			IMM2(base);
			IMM2(o);
			printf("%04d: PLOAD16U(dst:%d, base:%d, ofs:%d)\n", ofs, dst, base, o);
			break;
		case OP_PLOAD16S:
			IMM2(dst);
			IMM2(base);
			IMM2(o);
			printf("%04d: PLOAD16S(dst:%d, base:%d, ofs:%d)\n", ofs, dst, base, o);
			break;
		case OP_PLOAD32:
			IMM2(dst);
			IMM2(base);
			IMM2(o);
			printf("%04d: PLOAD32(dst:%d, base:%d, ofs:%d)\n", ofs, dst, base, o);
			break;
		case OP_PLOAD64:
			IMM2(dst);
			IMM2(base);
			IMM2(o);
			printf("%04d: PLOAD64(dst:%d, base:%d, ofs:%d)\n", ofs, dst, base, o);
			break;
		case OP_PLOADF32:
			IMM2(dst);
			IMM2(base);
			IMM2(o);
			printf("%04d: PLOADF32(dst:%d, base:%d, ofs:%d)\n", ofs, dst, base, o);
			break;
		case OP_PSTORE16:
			IMM2(base);
			IMM2(o);
			IMM2(src);
			printf("%04d: PSTORE16(base:%d, ofs:%d, src:%d)\n", ofs, base, o, src);
			break;
		case OP_PSTORE32:
			IMM2(base);
			IMM2(o);
			IMM2(src);
			printf("%04d: PSTORE32(base:%d, ofs:%d, src:%d)\n", ofs, base, o, src);
			break;
		case OP_PSTORE64:
			IMM2(base);
			IMM2(o);
			IMM2(src);
			printf("%04d: PSTORE64(base:%d, ofs:%d, src:%d)\n", ofs, base, o, src);
			break;
		case OP_PSTOREF32:
			IMM2(base);
			IMM2(o);
			IMM2(src);
			printf("%04d: PSTOREF32(base:%d, ofs:%d, src:%d)\n", ofs, base, o, src);
			break;
		case OP_CHECKTYPE:
			IMM2(slot);
			IMM1(type);
			printf("%04d: CHECKTYPE(slot:%d, type:%d)\n", ofs, slot, type);
			break;
		case OP_VLOADI32X4:
		case OP_VSTOREI32X4:
		case OP_VSPLATI32:
		case OP_VGETLANEI32:
		case OP_VMOV128:
		case OP_VADDI32X4:
		case OP_VSUBI32X4:
		case OP_VMULI32X4:
		case OP_VAND128:
		case OP_VOR128:
		case OP_VXOR128:
		case OP_VSHLI32X4:
		case OP_VSHRI32X4:
		case OP_VLOADF32X4:
		case OP_VSTOREF32X4:
		case OP_VSPLATF32:
		case OP_VGETLANEF32:
		case OP_VADDF32X4:
		case OP_VSUBF32X4:
		case OP_VMULF32X4:
		case OP_VDIVF32X4:
		case OP_VCVTI32F32X4:
		case OP_VCVTF32I32X4:
			nm = vec_name[opcode - OP_VLOADI32X4];

			/* Decodes the 128-bit SIMD operand shape by opcode. */
			switch (opcode) {
			case OP_VLOADI32X4:
			case OP_VLOADF32X4:
				IMM1(i1);
				IMM2(t1);
				IMM2(t2);
				printf("%04d: %s(vd:%d, base:%d, ofs:%d)\n", ofs, nm, i1, t1, t2);
				break;
			case OP_VSTOREI32X4:
			case OP_VSTOREF32X4:
				IMM2(t1);
				IMM2(t2);
				IMM1(i1);
				printf("%04d: %s(base:%d, ofs:%d, vs:%d)\n", ofs, nm, t1, t2, i1);
				break;
			case OP_VSPLATI32:
			case OP_VSPLATF32:
				IMM1(i1);
				IMM2(t1);
				printf("%04d: %s(vd:%d, src:%d)\n", ofs, nm, i1, t1);
				break;
			case OP_VGETLANEI32:
			case OP_VGETLANEF32:
				IMM2(t1);
				IMM1(i1);
				IMM1(i2);
				printf("%04d: %s(dst:%d, vs:%d, lane:%d)\n", ofs, nm, t1, i1, i2);
				break;
			case OP_VMOV128:
			case OP_VCVTI32F32X4:
			case OP_VCVTF32I32X4:
				IMM1(i1);
				IMM1(i2);
				printf("%04d: %s(vd:%d, vs:%d)\n", ofs, nm, i1, i2);
				break;
			default:
				IMM1(i1);
				IMM1(i2);
				IMM1(i3);
				printf("%04d: %s(vd:%d, va:%d, vb:%d)\n", ofs, nm, i1, i2, i3);
				break;
			}
			break;
		case OP_VINDEX_HINT:
			IMM2(index_tmp);
			IMM2(stop_tmp);
			IMM2(remaining_tmp);
			IMM1(required_vregs);
			IMM1(lanes);
			IMM1(flags);
			printf("%04d: VINDEX_HINT(index:%d, stop:%d, remaining:%d, vregs:%u, lanes:%u, flags:0x%02x)\n",
			       ofs,
			       index_tmp,
			       stop_tmp,
			       remaining_tmp,
			       (unsigned)required_vregs,
			       (unsigned)lanes,
			       (unsigned)flags);
			break;
		case OP_PLOOP_HINT:
			IMM2(index_tmp);
			IMM2(stop_tmp);
			IMM2(remaining_tmp);
			IMM1(lanes);
			IMM1(flags);
			printf("%04d: PLOOP_HINT(index:%d, stop:%d, remaining:%d, lanes:%u, flags:0x%02x)\n",
			       ofs,
			       index_tmp,
			       stop_tmp,
			       remaining_tmp,
			       (unsigned)lanes,
			       (unsigned)flags);
			break;
		case OP_TMPVAR_TYPE:
			IMM2(tmp);
			IMM1(type);
			printf("%04d: TMPVAR_TYPE(tmp:%d, type:%u, compiler:%u)\n",
			       ofs,
			       tmp,
			       (unsigned)(type & 0x7f),
			       (unsigned)((type & TMPVAR_TYPE_COMPILER_TEMP) != 0));
			break;
		case OP_MATERIALIZE_TYPE:
			IMM2(tmp);
			IMM1(type);
			printf("%04d: MATERIALIZE_TYPE(tmp:%d, type:%u)\n", ofs, tmp, (unsigned)type);
			break;
		case OP_SUBJNZ:
			IMM2(value);
			IMM1(decrement);
			IMM4(target);
			printf("%04d: SUBJNZ(value:%d, decrement:%u, target:%u)\n",
			       ofs,
			       value,
			       (unsigned)decrement,
			       (unsigned)target);
			break;
		case OP_VORI32X4I:
			IMM1(vd);
			IMM1(vs);
			IMM1(imm);
			IMM1(shift);
			printf("%04d: VORI32X4I(vd:%u, vs:%u, imm:0x%02x, shift:%u)\n",
			       ofs,
			       (unsigned)vd,
			       (unsigned)vs,
			       (unsigned)imm,
			       (unsigned)shift);
			break;
		case OP_VFMAF32X4:
			IMM1(vd);
			IMM1(va);
			IMM1(vb);
			IMM1(vc);
			printf("%04d: VFMAF32X4(vd:%u, va:%u, vb:%u, vc:%u)\n",
			       ofs,
			       (unsigned)vd,
			       (unsigned)va,
			       (unsigned)vb,
			       (unsigned)vc);
			break;
		case OP_VCMPI32X4:
		case OP_VCMPF32X4:
			IMM1(vd);
			IMM1(va);
			IMM1(vb);
			IMM1(pred);
			printf("%04d: %s(vd:%u, va:%u, vb:%u, pred:%u)\n",
			       ofs,
			       opcode == OP_VCMPF32X4 ? "VCMPF32X4" : "VCMPI32X4",
			       (unsigned)vd,
			       (unsigned)va,
			       (unsigned)vb,
			       (unsigned)pred);
			break;
		case OP_VSELECT128:
			IMM1(vd);
			IMM1(vm);
			IMM1(vt);
			IMM1(vf);
			printf("%04d: VSELECT128(vd:%u, vm:%u, vt:%u, vf:%u)\n",
			       ofs,
			       (unsigned)vd,
			       (unsigned)vm,
			       (unsigned)vt,
			       (unsigned)vf);
			break;
		case OP_VMINS32X4:
		case OP_VMAXS32X4:
			IMM1(vd);
			IMM1(va);
			IMM1(vb);
			printf("%04d: %s(vd:%u, va:%u, vb:%u)\n",
			       ofs,
			       opcode == OP_VMINS32X4 ? "VMINS32X4" : "VMAXS32X4",
			       (unsigned)vd,
			       (unsigned)va,
			       (unsigned)vb);
			break;
		case OP_VMASKSTOREI32X4:
			IMM2(base);
			IMM2(index);
			IMM1(vs);
			IMM1(vm);
			printf("%04d: VMASKSTOREI32X4(base:%u, index:%u, vs:%u, vm:%u)\n",
			       ofs,
			       (unsigned)base,
			       (unsigned)index,
			       (unsigned)vs,
			       (unsigned)vm);
			break;
		case OP_VINDUCTF32X4:
			IMM1(vd);
			IMM2(state);
			IMM2(step16);
			printf("%04d: VINDUCTF32X4(vd:%u, state:%u, step:%u)\n",
			       ofs,
			       (unsigned)vd,
			       (unsigned)state,
			       (unsigned)step16);
			break;
		case OP_VGATHERI32X4_CHECKED:
			IMM1(vd);
			IMM2(base);
			IMM2(plen);
			IMM1(vi);
			printf("%04d: VGATHERI32X4_CHECKED(vd:%u, base:%u, plen:%u, vi:%u)\n",
			       ofs,
			       (unsigned)vd,
			       (unsigned)base,
			       (unsigned)plen,
			       (unsigned)vi);
			break;
		case OP_ISHL:
		case OP_ISHR:
			IMM2(dst);
			IMM2(src1);
			IMM1(imm);
			printf("%04d: %s(dst:%d, src1:%d, imm:%d)\n",
			       ofs,
			       opcode == OP_ISHL ? "ISHL" : "ISHR",
			       dst,
			       src1,
			       imm);
			break;
		case OP_IDIV_CHECKED:
		case OP_IMOD_CHECKED:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: %s(dst:%d, src1:%d, src2:%d)\n",
			       ofs,
			       opcode == OP_IDIV_CHECKED ? "IDIV_CHECKED" : "IMOD_CHECKED",
			       dst,
			       src1,
			       src2);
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
		case OP_FADD:
		case OP_FSUB:
		case OP_FMUL:
		case OP_FDIV:
		case OP_FLT:
		case OP_FLTE:
		case OP_FGT:
		case OP_FGTE:
			IMM2(dst);
			IMM2(src1);
			IMM2(src2);
			printf("%04d: %s(dst:%d, src1:%d, src2:%d)\n",
			       ofs,
			       typed_name[opcode - OP_IADD],
			       dst,
			       src1,
			       src2);
			break;
#endif
		default:
			printf("Unknown Opcode: 0x%x\n", opcode);
			assert(INVALID_OPCODE);
			break;
		}
	}
}

/*
 * Static function definitions.
 */

/* Counts the local variables in an HIR function block. */
static uint32_t
lir_count_local(
	struct hir_block *func)
{
	struct hir_local *local;
	uint32_t count;

	/* Walks the function's local variable list. */
	count = 0;
	local = func->val.func.local;
	while (local != NULL) {
		count++;
		local = local->next;
	}

	/* Succeeded: returns the number of local variable slots. */
	return count;
}

/* Lowers one HIR block according to its control-flow kind. */
static bool
lir_visit_block(
	struct hir_block *block)
{
	bool ok;

	assert(block != NULL);

#ifdef DEBUG_DUMP_BLOCK_ORDER
	printf("LIR-pass: BLOCK %d\n", block->id);
#endif

	/* Records the current source line for error reporting. */
	lir_error_line = block->line;

	/* Dispatches lowering to the handler for this block kind. */
	switch (block->type) {
	case HIR_BLOCK_BASIC:
		ok = lir_visit_basic_block(block);
		if (!ok)
			return false;
		break;
	case HIR_BLOCK_IF:
		ok = lir_visit_if_block(block);
		if (!ok)
			return false;
		break;
	case HIR_BLOCK_FOR:
		ok = lir_visit_for_block(block);
		if (!ok)
			return false;
		break;
	case HIR_BLOCK_WHILE:
		ok = lir_visit_while_block(block);
		if (!ok)
			return false;
		break;
	case HIR_BLOCK_END:
		return true;
	default:
		assert(NEVER_COME_HERE);
		break;
	}

	/* Succeeded: lowered the HIR block. */
	return true;
}

/* Lowers a basic block of sequential statements and its exit edge. */
static bool
lir_visit_basic_block(
	struct hir_block *block)
{
	struct hir_stmt *stmt;
	struct hir_block *loop;
	struct hir_block *parent;
	bool falls_through;
	bool has_continue;
	bool ok;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_BASIC);
	assert(block->parent != NULL);

	/* Records the bytecode address of this basic block. */
	block->addr = (uint32_t)bytecode_top;

	/* Emits a line-number marker when lineinfo is enabled. */
	if (lir_lineinfo) {
		ok = lir_put_opcode(OP_LINEINFO);
		if (!ok)
			return false;

		ok = lir_put_imm32((uint32_t)block->line);
		if (!ok)
			return false;
	}

	/* Lowers each statement in the basic block in source order. */
	stmt = block->val.basic.stmt_list;
	while (stmt != NULL) {
		ok = lir_visit_stmt(block, stmt);
		if (!ok)
			return false;

		stmt = stmt->next;
	}

	/*
	 * A source-level fallthrough has no return statement to lower.
	 * Give the function its implicit value only on that edge.
	 */
	if (block->succ != NULL &&
	    block->succ->type == HIR_BLOCK_END &&
	    !block->is_return_edge) {
		ok = lir_emit_implicit_return();
		if (!ok)
			return false;

#if defined(NOCT_USE_OPTIMIZER)
		/* Checks the implicit value against the declared return type. */
		ok = lir_emit_return_check(block);
		if (!ok)
			return false;
#endif
	}

	/*
	 * If the block is the tail of the siblings, it needs an explicit
	 * jump unless its successor is the block control would reach by
	 * falling through anyway.
	 *
	 * Falling through is correct only in two cases:
	 *
	 *  - The block ends a loop body and continues that same loop:
	 *    the loop emitter appends the incrementer and the back edge
	 *    right after this block.
	 *
	 *  - The block ends the function body and goes to the end block,
	 *    which is emitted next.
	 *
	 * Everything else (a break, a return from inside a loop, or a
	 * continue targeting an outer loop) has to jump.  Treating those
	 * as fall-through is what used to make a "return" at the tail of
	 * a loop body run the rest of the loop instead of returning.
	 */
	if (block->stop) {
		parent = block->parent;
		falls_through = false;
		if (parent->type == HIR_BLOCK_FOR) {
			if (block->succ == parent->val.for_.inner)
				falls_through = true;
		} else if (parent->type == HIR_BLOCK_WHILE) {
			if (block->succ == parent->val.while_.inner)
				falls_through = true;
		} else if (parent->type == HIR_BLOCK_FUNC) {
			if (block->succ != NULL && block->succ->type == HIR_BLOCK_END)
				falls_through = true;
		}

		if (!falls_through) {
			has_continue = lir_check_succ_loop_head(block, &loop);
			if (has_continue) {
				/* Emits a safepoint and jumps to the loop continue target. */
				ok = lir_put_opcode(OP_SAFEPOINT);
				if (!ok)
					return false;

				ok = lir_put_opcode(OP_JMP);
				if (!ok)
					return false;

				ok = lir_put_continue_addr(loop);
				if (!ok)
					return false;
			} else {
				/* Emits a break or return jump to the successor block. */
				ok = lir_put_opcode(OP_JMP);
				if (!ok)
					return false;

				ok = lir_put_branch_addr(block->succ);
				if (!ok)
					return false;
			}
		}
	}

	/* Succeeded: lowered the basic block. */
	return true;
}

/*
 * Emits the integer 0 that a function returns without a return statement.
 *
 * The return slot is also the first argument or the first local variable,
 * so it holds an unrelated value until it is written here.
 */
static bool
lir_emit_implicit_return(void)
{
	bool ok;

	ok = lir_put_opcode(OP_ICONST);
	if (!ok)
		return false;

	ok = lir_put_tmpvar(0);
	if (!ok)
		return false;

	ok = lir_put_imm32(0);
	if (!ok)
		return false;

#if defined(NOCT_USE_OPTIMIZER)
	/* Emits the same tag as the path of a return statement with a value. */
	lir_note_tmpvar_type(0, NOCT_VALUE_INT);
	ok = lir_put_materialize_type(0, NOCT_VALUE_INT);
	if (!ok)
		return false;
#endif

	/* Succeeded: the return slot holds the integer 0. */
	return true;
}

/* Checks whether a block's successor is an enclosing loop head. */
static bool
lir_check_succ_loop_head(
	struct hir_block *block,
	struct hir_block **loop)
{
	struct hir_block *b;

	/* Walks enclosing blocks to see if succ matches any loop body head. */
	b = block;
	while (b != NULL) {
		if (b->type == HIR_BLOCK_FOR) {
			if (b->val.for_.inner == block->succ) {
				*loop = b;
				return true;
			}
		}

		if (b->type == HIR_BLOCK_WHILE) {
			if (b->val.while_.inner == block->succ) {
				*loop = b;
				return true;
			}
		}

		b = b->parent;
	}

	/* Reports that the successor is not an enclosing loop head. */
	return false;
}

/* Lowers an if / else-if / else block chain. */
static bool
lir_visit_if_block(
	struct hir_block *block)
{
	int cond_tmpvar;
	bool is_else;
	bool ok;
	struct hir_block *b;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_IF);

	/* Records the bytecode address of this conditional block. */
	block->addr = (uint32_t)bytecode_top;

	/* Emits a line-number marker when lineinfo is enabled. */
	if (lir_lineinfo) {
		ok = lir_put_opcode(OP_LINEINFO);
		if (!ok)
			return false;

		ok = lir_put_imm32((uint32_t)block->line);
		if (!ok)
			return false;
	}

	/* Distinguishes an unconditional else arm from a guarded branch. */
	if (block->val.if_.cond == NULL) {
		is_else = true;
	} else {
		is_else = false;
	}

	/* Evaluates the branch condition and skips this arm when false. */
	if (!is_else) {
		ok = lir_increment_tmpvar(&cond_tmpvar);
		if (!ok)
			return false;

		ok = lir_visit_cond_expr(cond_tmpvar, block->val.if_.cond, block);
		if (!ok)
			return false;

		ok = lir_put_opcode(OP_JMPIFFALSE);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)cond_tmpvar);
		if (!ok)
			return false;

		if (block->val.if_.chain_next != NULL) {
			/* Jumps to the next chained else-if or else block. */
			ok = lir_put_branch_addr(block->val.if_.chain_next);
			if (!ok)
				return false;
		} else {
			/* Jumps past the if-chain to the first following block. */
			if (block->succ != NULL) {
				ok = lir_put_branch_addr(block->succ);
				if (!ok)
					return false;
			} else {
				ok = lir_put_branch_addr(block->parent->succ);
				if (!ok)
					return false;
			}
		}

		lir_decrement_tmpvar(cond_tmpvar);
	}

	/* Lowers all inner blocks of this branch arm. */
	b = block->val.if_.inner;
	while (b != NULL) {
		ok = lir_visit_block(b);
		if (!ok)
			return false;

		if (b->stop)
			break;

		b = b->succ;
	}

	/* Jumps over the remaining else-if/else arms after a taken branch. */
	if (!is_else) {
		ok = lir_put_opcode(OP_JMP);
		if (!ok)
			return false;

		if (block->succ != NULL) {
			ok = lir_put_branch_addr(block->succ);
			if (!ok)
				return false;
		} else {
			ok = lir_put_branch_addr(block->parent->succ);
			if (!ok)
				return false;
		}
	}

	/* Lowers the next chained else-if or else block if present. */
	if (block->val.if_.chain_next != NULL) {
		ok = lir_visit_block(block->val.if_.chain_next);
		if (!ok)
			return false;
	}

	/* Succeeded: lowered the conditional block. */
	return true;
}

/* Dispatches lowering of a for-loop block by iteration kind. */
static bool
lir_visit_for_block(
	struct hir_block *block)
{
	bool ok;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_FOR);

	/* Dispatches to the vectorized, ranged, kv, or value loop lowerer. */
#ifdef NOCT_USE_OPTIMIZER
	if (block->val.for_.is_vector) {
		ok = lir_visit_vfor_block(block);
		if (!ok)
			return false;
	} else
#endif
	if (block->val.for_.is_ranged) {
		ok = lir_visit_for_range_block(block);
		if (!ok)
			return false;
	} else if (block->val.for_.key_symbol != NULL) {
		ok = lir_visit_for_kv_block(block);
		if (!ok)
			return false;
	} else {
		ok = lir_visit_for_v_block(block);
		if (!ok)
			return false;
	}

	/* Succeeded: lowered the for-loop block. */
	return true;
}

/* Lowers a ranged for-loop block. */
static bool
lir_visit_for_range_block(
	struct hir_block *block)
{
	uint32_t loop_addr;
	int start_tmpvar;
	int stop_tmpvar;
	int loop_tmpvar;
	int cmp_tmpvar;
	int guard_tmpvar;
#if defined(NOCT_USE_OPTIMIZER)
	int remaining_tmpvar;
	int packed_flags;
	int packed_factor;
	bool has_control;
#endif
	bool ok;
	struct hir_block *b;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_FOR);
	assert(block->val.for_.is_ranged);
	assert(block->val.for_.counter_symbol);
	assert(block->val.for_.start);
	assert(block->val.for_.stop);

	/* Records the bytecode address of this loop block. */
	block->addr = (uint32_t)bytecode_top;

	/* Emits a line-number marker when lineinfo is enabled. */
	if (lir_lineinfo) {
		ok = lir_put_opcode(OP_LINEINFO);
		if (!ok)
			return false;

		ok = lir_put_imm32((uint32_t)block->line);
		if (!ok)
			return false;
	}

	/* Evaluates the loop start expression. */
	ok = lir_increment_tmpvar(&start_tmpvar);
	if (!ok)
		return false;

	ok = lir_visit_expr(start_tmpvar, block->val.for_.start, block);
	if (!ok)
		return false;

	/* Evaluates the loop stop expression. */
	ok = lir_increment_tmpvar(&stop_tmpvar);
	if (!ok)
		return false;

	ok = lir_visit_expr(stop_tmpvar, block->val.for_.stop, block);
	if (!ok)
		return false;

	/*
	 * Skip the whole loop when the range is empty.
	 *
	 * The per-iteration test below is an equality (OP_EQI/OP_JMPIFEQ,
	 * a pair the JIT backends fuse): the loop ends when the counter
	 * reaches the stop value.  A range whose start is already past its
	 * stop never satisfies that, and the loop runs away.  This is not an
	 * exotic case -- "for (i in 1..n)" is the ordinary way to write an
	 * insertion sort, and it becomes "1..0" every time the collection
	 * is empty.
	 *
	 * One comparison before the loop settles it, and the fused test in
	 * the body stays as it was.
	 */
	ok = lir_increment_tmpvar(&guard_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_GTE);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)guard_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)start_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)stop_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_JMPIFTRUE);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)guard_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_branch_addr(block->succ);
	if (!ok)
		return false;

	lir_decrement_tmpvar(guard_tmpvar);

	/* Initializes the loop counter variable to the start value. */
	loop_tmpvar = lir_get_local_index(block, block->val.for_.counter_symbol);
	ok = lir_put_opcode(OP_ASSIGN);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)loop_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)start_tmpvar);
	if (!ok)
		return false;

#if defined(NOCT_USE_OPTIMIZER)
	/*
	 * ABCE-proven scalar Packed loops use the same countdown latch as a
	 * vector remainder.  OP_PLOOP_HINT is semantic no-op metadata; an older
	 * or resource-constrained backend may ignore it and emit the ordinary
	 * scalar operations below.
	 */
	if (block->val.for_.packed_lanes == 1) {
		if (block->val.for_.scalar_unroll == 4)
			packed_factor = 4;
		else
			packed_factor = 1;

		assert(block->val.for_.scalar_unroll == 0 ||
		       block->val.for_.scalar_unroll == 1 ||
		       block->val.for_.scalar_unroll == 4);

		ok = lir_increment_tmpvar(&remaining_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_opcode(OP_ISUB);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)remaining_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)stop_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)start_tmpvar);
		if (!ok)
			return false;

		packed_flags = PLOOP_ALLOW_REGCACHE;
		if (block->val.for_.typed_int_region)
			packed_flags |= PLOOP_TYPED_INT;

		has_control = lir_ploop_has_control(block);
		if (has_control)
			packed_flags |= PLOOP_HAS_CONTROL;
		if (packed_factor == 4)
			packed_flags |= PLOOP_UNROLL4;

		ok = lir_put_opcode(OP_PLOOP_HINT);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)loop_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)stop_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)remaining_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_imm8(1);
		if (!ok)
			return false;

		ok = lir_put_imm8((uint8_t)packed_flags);
		if (!ok)
			return false;

		/* Lowers the inner blocks of the packed scalar loop. */
		loop_addr = (uint32_t)bytecode_top;
		b = block->val.for_.inner;
		while (b != NULL) {
			ok = lir_visit_block(b);
			if (!ok)
				return false;

			if (b->stop)
				break;

			b = b->succ;
		}

		/* Emits the countdown increment and back-edge branch. */
		block->val.for_.inc_addr = (uint32_t)bytecode_top;
		block->cont_addr = (uint32_t)bytecode_top;
		ok = lir_put_opcode(OP_INC);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)loop_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_imm8((uint8_t)packed_factor);
		if (!ok)
			return false;

		ok = lir_put_opcode(OP_SUBJNZ);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)remaining_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_imm8((uint8_t)packed_factor);
		if (!ok)
			return false;

		ok = lir_put_absolute_addr(loop_addr);
		if (!ok)
			return false;

		lir_decrement_tmpvar(remaining_tmpvar);
		lir_decrement_tmpvar(stop_tmpvar);
		lir_decrement_tmpvar(start_tmpvar);

		/* Succeeded: lowered the packed scalar ranged loop. */
		return true;
	}
#endif

	/* Emits the loop-header equality check against the stop value. */
	loop_addr = (uint32_t)bytecode_top;
	ok = lir_increment_tmpvar(&cmp_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_EQI);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)cmp_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)loop_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)stop_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_JMPIFEQ);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)cmp_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_branch_addr(block->succ);
	if (!ok)
		return false;

	/* Lowers all inner blocks of the loop body. */
	b = block->val.for_.inner;
	while (b != NULL) {
		ok = lir_visit_block(b);
		if (!ok)
			return false;

		if (b->stop)
			break;

		b = b->succ;
	}

	/* Records the incrementer address where continue jumps land. */
	block->val.for_.inc_addr = (uint32_t)bytecode_top;
	block->cont_addr = (uint32_t)bytecode_top;

	/* Increments the loop counter variable. */
	ok = lir_put_opcode(OP_INC);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)loop_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm8(1);
	if (!ok)
		return false;

	/* Emits the back-edge jump to the loop header. */
	ok = lir_put_opcode(OP_JMP);
	if (!ok)
		return false;

	ok = lir_put_absolute_addr(loop_addr);
	if (!ok)
		return false;

	/* Releases the loop-control temporary variables. */
	lir_decrement_tmpvar(cmp_tmpvar);
	lir_decrement_tmpvar(stop_tmpvar);
	lir_decrement_tmpvar(start_tmpvar);

	/* Succeeded: lowered the ranged for-loop. */
	return true;
}

/* Lowers a dictionary key-value for-loop block. */
static bool
lir_visit_for_kv_block(
	struct hir_block *block)
{
	uint32_t loop_addr;
	int col_tmpvar;
	int size_tmpvar;
	int i_tmpvar;
	int key_tmpvar;
	int val_tmpvar;
	int cmp_tmpvar;
	bool ok;
	struct hir_block *b;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_FOR);
	assert(!block->val.for_.is_ranged);
	assert(block->val.for_.key_symbol != NULL);
	assert(block->val.for_.value_symbol != NULL);
	assert(block->val.for_.collection != NULL);

	/* Records the bytecode address of this loop block. */
	block->addr = (uint32_t)bytecode_top;

	/* Emits a line-number marker when lineinfo is enabled. */
	if (lir_lineinfo) {
		ok = lir_put_opcode(OP_LINEINFO);
		if (!ok)
			return false;

		ok = lir_put_imm32((uint32_t)block->line);
		if (!ok)
			return false;
	}

	/* Evaluates the collection expression. */
	ok = lir_increment_tmpvar(&col_tmpvar);
	if (!ok)
		return false;

	ok = lir_visit_expr(col_tmpvar, block->val.for_.collection, block);
	if (!ok)
		return false;

	/* Computes the collection size. */
	ok = lir_increment_tmpvar(&size_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_LEN);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)size_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)col_tmpvar);
	if (!ok)
		return false;

	/* Initializes the iteration index to zero. */
	ok = lir_increment_tmpvar(&i_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_ICONST);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)i_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm32(0);
	if (!ok)
		return false;

	/* Resolves the key and value local slots and allocates a compare temp. */
	key_tmpvar = lir_get_local_index(block, block->val.for_.key_symbol);
	val_tmpvar = lir_get_local_index(block, block->val.for_.value_symbol);
	ok = lir_increment_tmpvar(&cmp_tmpvar);
	if (!ok)
		return false;

	/* Emits the loop header, key/value fetch, and index advance. */
	loop_addr = (uint32_t)bytecode_top;
	ok = lir_put_opcode(OP_EQI);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)cmp_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)i_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)size_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_JMPIFEQ);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)cmp_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_branch_addr(block->succ);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_GETDICTKEYBYINDEX);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)key_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)col_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)i_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_GETDICTVALBYINDEX);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)val_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)col_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)i_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_INC);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)i_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm8(1);
	if (!ok)
		return false;

	/*
	 * A "continue" jumps to the loop head: the cursor has already
	 * been advanced above, before the body runs.
	 */
	block->cont_addr = loop_addr;

	/* Lowers all inner blocks of the loop body. */
	b = block->val.for_.inner;
	while (b != NULL) {
		ok = lir_visit_block(b);
		if (!ok)
			return false;

		if (b->stop)
			break;

		b = b->succ;
	}

	/* Emits the back-edge jump to the loop header. */
	ok = lir_put_opcode(OP_JMP);
	if (!ok)
		return false;

	ok = lir_put_absolute_addr(loop_addr);
	if (!ok)
		return false;

	/* Releases the loop-control temporary variables. */
	lir_decrement_tmpvar(cmp_tmpvar);
	lir_decrement_tmpvar(i_tmpvar);
	lir_decrement_tmpvar(size_tmpvar);
	lir_decrement_tmpvar(col_tmpvar);

	/* Succeeded: lowered the key-value for-loop. */
	return true;
}

/* Lowers a value-only array for-loop block. */
static bool
lir_visit_for_v_block(
	struct hir_block *block)
{
	uint32_t loop_addr;
	int arr_tmpvar;
	int size_tmpvar;
	int i_tmpvar;
	int val_tmpvar;
	int cmp_tmpvar;
	bool ok;
	struct hir_block *b;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_FOR);
	assert(!block->val.for_.is_ranged);
	assert(block->val.for_.value_symbol != NULL);
	assert(block->val.for_.collection != NULL);

	/* Records the bytecode address of this loop block. */
	block->addr = (uint32_t)bytecode_top;

	/* Emits a line-number marker when lineinfo is enabled. */
	if (lir_lineinfo) {
		ok = lir_put_opcode(OP_LINEINFO);
		if (!ok)
			return false;

		ok = lir_put_imm32((uint32_t)block->line);
		if (!ok)
			return false;
	}

	/* Evaluates the array collection expression. */
	ok = lir_increment_tmpvar(&arr_tmpvar);
	if (!ok)
		return false;

	ok = lir_visit_expr(arr_tmpvar, block->val.for_.collection, block);
	if (!ok)
		return false;

	/* Computes the array length. */
	ok = lir_increment_tmpvar(&size_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_LEN);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)size_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)arr_tmpvar);
	if (!ok)
		return false;

	/* Initializes the iteration index to zero. */
	ok = lir_increment_tmpvar(&i_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_ICONST);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)i_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm32(0);
	if (!ok)
		return false;

	/* Resolves the value local slot and allocates a compare temp. */
	val_tmpvar = lir_get_local_index(block, block->val.for_.value_symbol);
	ok = lir_increment_tmpvar(&cmp_tmpvar);
	if (!ok)
		return false;

	/* Emits the loop header, element load, and index advance. */
	loop_addr = (uint32_t)bytecode_top;
	ok = lir_put_opcode(OP_EQI);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)cmp_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)i_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)size_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_JMPIFEQ);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)cmp_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_branch_addr(block->succ);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_LOADARRAY);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)val_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)arr_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)i_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_INC);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)i_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm8(1);
	if (!ok)
		return false;

	/*
	 * A "continue" jumps to the loop head: the cursor has already
	 * been advanced above, before the body runs.
	 */
	block->cont_addr = loop_addr;

	/* Lowers all inner blocks of the loop body. */
	b = block->val.for_.inner;
	while (b != NULL) {
		ok = lir_visit_block(b);
		if (!ok)
			return false;

		if (b->stop)
			break;

		b = b->succ;
	}

	/* Emits the back-edge jump to the loop header. */
	ok = lir_put_opcode(OP_JMP);
	if (!ok)
		return false;

	ok = lir_put_absolute_addr(loop_addr);
	if (!ok)
		return false;

	/* Releases the loop-control temporary variables. */
	lir_decrement_tmpvar(cmp_tmpvar);
	lir_decrement_tmpvar(i_tmpvar);
	lir_decrement_tmpvar(size_tmpvar);
	lir_decrement_tmpvar(arr_tmpvar);

	/* Succeeded: lowered the value for-loop. */
	return true;
}

/* Looks up the frame slot index of a named local variable. */
static int
lir_get_local_index(
	struct hir_block *block,
	const char *symbol)
{
	struct hir_block *func;
	struct hir_local *local;

	/* Walks up to the enclosing function block. */
	func = block;
	while (func->type != HIR_BLOCK_FUNC)
		func = func->parent;

	/* Searches the explicit local variable list for the symbol. */
	local = func->val.func.local;
	while (local != NULL) {
		if (strcmp(local->symbol, symbol) == 0)
			break;

		local = local->next;
	}

	assert(local != NULL);

	/* Succeeded: returns the local variable's slot index. */
	return local->index;
}

#if defined(NOCT_USE_OPTIMIZER)
/* Looks up a local variable descriptor by its frame slot index. */
static struct hir_local *
lir_get_local_by_index(
	struct hir_block *block,
	int index)
{
	struct hir_block *func;
	struct hir_local *local;

	/* Resolves the enclosing function block. */
	func = lir_root_func(block);
	if (func == NULL)
		return NULL;

	/* Searches the local variable list for a matching slot index. */
	local = func->val.func.local;
	while (local != NULL) {
		if (local->index == index)
			return local;

		local = local->next;
	}

	/* Reports that no local owns this slot index. */
	return NULL;
}
#endif /* NOCT_USE_OPTIMIZER */

/* Lowers a while-loop block. */
static bool
lir_visit_while_block(
	struct hir_block *block)
{
	uint32_t loop_addr;
	int cmp_tmpvar;
	bool ok;
	struct hir_block *b;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_WHILE);

	/* Records the bytecode address of this while-loop block. */
	block->addr = (uint32_t)bytecode_top;

	/* Emits a line-number marker when lineinfo is enabled. */
	if (lir_lineinfo) {
		ok = lir_put_opcode(OP_LINEINFO);
		if (!ok)
			return false;

		ok = lir_put_imm32((uint32_t)block->line);
		if (!ok)
			return false;
	}

	/* Emits the loop condition test and exit branch. */
	loop_addr = (uint32_t)bytecode_top;
	ok = lir_increment_tmpvar(&cmp_tmpvar);
	if (!ok)
		return false;

	ok = lir_visit_cond_expr(cmp_tmpvar, block->val.while_.cond, block);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_JMPIFFALSE);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)cmp_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_branch_addr(block->succ);
	if (!ok)
		return false;

	lir_decrement_tmpvar(cmp_tmpvar);

	/* A "continue" jumps to the loop head, re-testing the condition. */
	block->cont_addr = loop_addr;

	/* Lowers all inner blocks of the loop body. */
	b = block->val.while_.inner;
	while (b != NULL) {
		ok = lir_visit_block(b);
		if (!ok)
			return false;

		if (b->stop)
			break;

		b = b->succ;
	}

	/* Emits the back-edge jump to the loop condition. */
	ok = lir_put_opcode(OP_JMP);
	if (!ok)
		return false;

	ok = lir_put_absolute_addr(loop_addr);
	if (!ok)
		return false;

	/* Succeeded: lowered the while-loop block. */
	return true;
}

/* Lowers one HIR statement into LIR bytecode. */
static bool
lir_visit_stmt(
	struct hir_block *parent,
	struct hir_stmt *stmt)
{
	struct hir_block *func;
	int rhs_tmpvar;
	int obj_tmpvar;
	int access_tmpvar;
#if defined(NOCT_USE_OPTIMIZER)
	struct hir_local *local;
	int declared;
	int proven;
	int code;
	int pst;
	int proven_rhs;
	int proven_sub;
	bool checked_annotations;
	bool widening;
#endif
	bool is_lhs_local;
	bool is_return;
	bool ok;

	assert(stmt != NULL);
	assert(stmt->rhs != NULL);

	/* Resolves the enclosing function and whether type annotations are checked. */
	func = lir_root_func(parent);
	assert(func != NULL);
#if defined(NOCT_USE_OPTIMIZER)
	checked_annotations = false;
	if (lir_optimize_level >= 1 || func->val.func.is_fast)
		checked_annotations = true;
#endif

	/* Emits a line-number marker when lineinfo is enabled. */
	if (lir_lineinfo) {
		ok = lir_put_opcode(OP_LINEINFO);
		if (!ok)
			return false;

		ok = lir_put_imm32((uint32_t)stmt->line);
		if (!ok)
			return false;
	}

	/* Checks whether the LHS targets a local slot or the $return slot. */
	is_lhs_local = lir_check_lhs_local(parent, stmt->lhs, &rhs_tmpvar);
	is_return = false;
	if (is_lhs_local &&
	    stmt->lhs != NULL &&
	    stmt->lhs->type == HIR_EXPR_TERM &&
	    stmt->lhs->val.term.term->type == HIR_TERM_SYMBOL &&
	    strcmp(stmt->lhs->val.term.term->val.symbol, "$return") == 0)
		is_return = true;

	/* Allocates a temporary slot for RHS when LHS is not a local slot. */
	if (!is_lhs_local) {
		ok = lir_increment_tmpvar(&rhs_tmpvar);
		if (!ok)
			return false;
	}

	/* Evaluates the right-hand side expression into rhs_tmpvar. */
	ok = lir_visit_expr(rhs_tmpvar, stmt->rhs, parent);
	if (!ok)
		return false;

#if defined(NOCT_USE_OPTIMIZER)
	/*
	 * Primitive annotations are checked at -O1 and above.  A source fast
	 * hint keeps this ordinary checked path even without optimization.
	 */
	if (is_lhs_local && !is_return && checked_annotations) {
		local = lir_get_local_by_index(parent, rhs_tmpvar);
		declared = local != NULL ? local->declared_type : -1;
		if (local != NULL &&
		    !local->is_parameter &&
		    (declared == NOCT_VALUE_INT ||
		     declared == NOCT_VALUE_LONG ||
		     declared == NOCT_VALUE_FLOAT ||
		     declared == NOCT_VALUE_DOUBLE)) {
			proven = lir_expr_proven_type(stmt->rhs, parent);
			widening = false;
			if ((declared == NOCT_VALUE_LONG && proven == NOCT_VALUE_INT) ||
			    (declared == NOCT_VALUE_DOUBLE && proven == NOCT_VALUE_FLOAT))
				widening = true;

			if (proven >= 0 && proven != declared && !widening) {
				lir_error_line = stmt->line;
				lir_fatal(N_TR("Local initializer or assignment does not match its declared type."));
				return false;
			}

			if (proven < 0 || widening) {
				code = lir_typecheck_code(declared, -1, false, false, true);
				ok = lir_put_opcode(OP_CHECKTYPE);
				if (!ok)
					return false;

				ok = lir_put_tmpvar((uint16_t)rhs_tmpvar);
				if (!ok)
					return false;

				ok = lir_put_imm8((uint8_t)code);
				if (!ok)
					return false;
			}
		}
	}
#endif

	/*
	 * Return contracts are checked at level 2, or on the ordinary checked
	 * path for a source fast hint.
	 */
	if (is_return && (lir_optimize_level >= 2 || func->val.func.is_fast)) {
		if (func->val.func.return_type == HIR_TYPE_VOID && !stmt->is_bare_return) {
			lir_error_line = stmt->line;
			lir_fatal(N_TR("A void function cannot return a value."));
			return false;
		}

		if (func->val.func.return_type >= 0 && stmt->is_bare_return) {
			lir_error_line = stmt->line;
			lir_fatal(N_TR("A typed function must return a value."));
			return false;
		}

#if defined(NOCT_USE_OPTIMIZER)
		if (func->val.func.return_type >= 0) {
			proven = lir_expr_proven_type(stmt->rhs, parent);
			if (proven >= 0 && proven != func->val.func.return_type) {
				lir_error_line = stmt->line;
				lir_fatal(N_TR("Return operand does not match the declared type."));
				return false;
			}

			if (proven < 0) {
				ok = lir_emit_return_check(parent);
				if (!ok)
					return false;
			}
		}
#endif
	}

#if defined(NOCT_USE_OPTIMIZER)
	/* Materializes a proven primitive tag on the return slot if needed. */
	if (is_return) {
		proven_rhs = lir_expr_proven_type(stmt->rhs, parent);
		ok = lir_put_materialize_type(rhs_tmpvar, proven_rhs);
		if (!ok)
			return false;
	}
#endif

	/* Stores RHS into a non-local target (symbol, subscript, raw store, dot). */
	if (stmt->lhs != NULL && !is_lhs_local) {
		if (stmt->lhs->type == HIR_EXPR_TERM) {
			assert(stmt->lhs->val.term.term->type == HIR_TERM_SYMBOL);

#if defined(NOCT_USE_OPTIMIZER)
			proven_rhs = lir_expr_proven_type(stmt->rhs, parent);
			ok = lir_put_materialize_type(rhs_tmpvar, proven_rhs);
			if (!ok)
				return false;
#endif

			ok = lir_put_opcode(OP_STORESYMBOL);
			if (!ok)
				return false;

			ok = lir_put_string(stmt->lhs->val.term.term->val.symbol);
			if (!ok)
				return false;

			ok = lir_put_tmpvar((uint16_t)rhs_tmpvar);
			if (!ok)
				return false;
		} else if (stmt->lhs->type == HIR_EXPR_SUBSCR) {
			assert(stmt->lhs->val.binary.expr[0] != NULL);
			assert(stmt->lhs->val.binary.expr[1] != NULL);

			/* Evaluates the container expression. */
			ok = lir_increment_tmpvar(&obj_tmpvar);
			if (!ok)
				return false;

			ok = lir_visit_expr(obj_tmpvar, stmt->lhs->val.binary.expr[0], parent);
			if (!ok)
				return false;

			/* Evaluates the subscript expression. */
			ok = lir_increment_tmpvar(&access_tmpvar);
			if (!ok)
				return false;

			ok = lir_visit_expr(access_tmpvar, stmt->lhs->val.binary.expr[1], parent);
			if (!ok)
				return false;

#if defined(NOCT_USE_OPTIMIZER)
			proven_sub = lir_expr_proven_type(stmt->lhs->val.binary.expr[1], parent);
			ok = lir_put_materialize_type(access_tmpvar, proven_sub);
			if (!ok)
				return false;

			proven_rhs = lir_expr_proven_type(stmt->rhs, parent);
			ok = lir_put_materialize_type(rhs_tmpvar, proven_rhs);
			if (!ok)
				return false;
#endif

			/* Emits the array/dictionary element store. */
			ok = lir_put_opcode(OP_STOREARRAY);
			if (!ok)
				return false;

			ok = lir_put_tmpvar((uint16_t)obj_tmpvar);
			if (!ok)
				return false;

			ok = lir_put_tmpvar((uint16_t)access_tmpvar);
			if (!ok)
				return false;

			ok = lir_put_tmpvar((uint16_t)rhs_tmpvar);
			if (!ok)
				return false;

			lir_decrement_tmpvar(access_tmpvar);
			lir_decrement_tmpvar(obj_tmpvar);
		}
#if defined(NOCT_USE_OPTIMIZER)
		else if (stmt->lhs->type == HIR_EXPR_PSTORE8 ||
			   stmt->lhs->type == HIR_EXPR_PSTORE16 ||
			   stmt->lhs->type == HIR_EXPR_PSTORE32 ||
			   stmt->lhs->type == HIR_EXPR_PSTORE64 ||
			   stmt->lhs->type == HIR_EXPR_PSTOREF32) {
			assert(stmt->lhs->val.binary.expr[0] != NULL);
			assert(stmt->lhs->val.binary.expr[1] != NULL);

			/* Evaluates the packed base address. */
			ok = lir_increment_tmpvar(&obj_tmpvar);
			if (!ok)
				return false;

			ok = lir_visit_expr(obj_tmpvar, stmt->lhs->val.binary.expr[0], parent);
			if (!ok)
				return false;

			/* Evaluates the byte/element offset. */
			ok = lir_increment_tmpvar(&access_tmpvar);
			if (!ok)
				return false;

			ok = lir_visit_expr(access_tmpvar, stmt->lhs->val.binary.expr[1], parent);
			if (!ok)
				return false;

			/* Selects the raw packed store opcode for this width. */
			switch (stmt->lhs->type) {
			case HIR_EXPR_PSTORE16:
				pst = OP_PSTORE16;
				break;
			case HIR_EXPR_PSTORE32:
				pst = OP_PSTORE32;
				break;
			case HIR_EXPR_PSTORE64:
				pst = OP_PSTORE64;
				break;
			case HIR_EXPR_PSTOREF32:
				pst = OP_PSTOREF32;
				break;
			default:
				pst = OP_PSTORE8;
				break;
			}

			ok = lir_put_opcode((uint8_t)pst);
			if (!ok)
				return false;

			ok = lir_put_tmpvar((uint16_t)obj_tmpvar);
			if (!ok)
				return false;

			ok = lir_put_tmpvar((uint16_t)access_tmpvar);
			if (!ok)
				return false;

			ok = lir_put_tmpvar((uint16_t)rhs_tmpvar);
			if (!ok)
				return false;

			lir_decrement_tmpvar(access_tmpvar);
			lir_decrement_tmpvar(obj_tmpvar);
		}
#endif
		else if (stmt->lhs->type == HIR_EXPR_DOT) {
			assert(stmt->lhs->val.dot.obj != NULL);
			assert(stmt->lhs->val.dot.symbol != NULL);

			/* Evaluates the target object expression. */
			ok = lir_increment_tmpvar(&obj_tmpvar);
			if (!ok)
				return false;

			ok = lir_visit_expr(obj_tmpvar, stmt->lhs->val.dot.obj, parent);
			if (!ok)
				return false;

#if defined(NOCT_USE_OPTIMIZER)
			proven_rhs = lir_expr_proven_type(stmt->rhs, parent);
			ok = lir_put_materialize_type(rhs_tmpvar, proven_rhs);
			if (!ok)
				return false;
#endif

			/* Emits the property store. */
			ok = lir_put_opcode(OP_STOREDOT);
			if (!ok)
				return false;

			ok = lir_put_tmpvar((uint16_t)obj_tmpvar);
			if (!ok)
				return false;

			ok = lir_put_string(stmt->lhs->val.dot.symbol);
			if (!ok)
				return false;

			ok = lir_put_tmpvar((uint16_t)rhs_tmpvar);
			if (!ok)
				return false;

			lir_decrement_tmpvar(obj_tmpvar);
		} else {
			lir_fatal(N_TR("LHS is not a term or an array element."));
			return false;
		}
	}

	/* Releases the RHS scratch slot when LHS was not a local slot. */
	if (!is_lhs_local)
		lir_decrement_tmpvar(rhs_tmpvar);

	/* Succeeded: lowered the statement. */
	return true;
}

/* Checks whether LHS is a local variable or $return and outputs its slot. */
static bool
lir_check_lhs_local(
	struct hir_block *block,
	struct hir_expr *lhs,
	int *rhs_tmpvar)
{
	struct hir_block *func;
	struct hir_local *local;
	const char *symbol;

	/* Rejects non-symbol LHS expressions. */
	if (lhs == NULL)
		return false;
	if (lhs->type != HIR_EXPR_TERM)
		return false;
	if (lhs->val.term.term->type != HIR_TERM_SYMBOL)
		return false;

	/* Maps $return directly to frame slot 0. */
	symbol = lhs->val.term.term->val.symbol;
	if (strcmp(symbol, "$return") == 0) {
		*rhs_tmpvar = 0;
		return true;
	}

	/* Walks up to the enclosing function block. */
	func = block->parent;
	while (func->type != HIR_BLOCK_FUNC)
		func = func->parent;

	/* Searches the function's local variable list. */
	local = func->val.func.local;
	while (local != NULL) {
		if (strcmp(local->symbol, symbol) == 0)
			break;

		local = local->next;
	}

	if (local == NULL)
		return false;

	/* Returns the matching local variable's slot index. */
	*rhs_tmpvar = local->index;

	/* Succeeded: LHS is a local variable slot. */
	return true;
}

/* Lowers an HIR expression into LIR bytecode writing dst_tmpvar. */
static bool
lir_visit_expr(
	int dst_tmpvar,
	struct hir_expr *expr,
	struct hir_block *block)
{
#if defined(NOCT_USE_OPTIMIZER)
	struct hir_expr sub;
	int proven_type;
#endif
	bool ok;

	assert(expr != NULL);

	/* Dispatches lowering by HIR expression kind. */
	switch (expr->type) {
	case HIR_EXPR_TERM:
		ok = lir_visit_term(dst_tmpvar, expr->val.term.term, block);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_PAR:
		ok = lir_visit_expr(dst_tmpvar, expr->val.unary.expr, block);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_NEG:
	case HIR_EXPR_NOT:
		ok = lir_visit_unary_expr(dst_tmpvar, expr, block);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_LT:
	case HIR_EXPR_LTE:
	case HIR_EXPR_GT:
	case HIR_EXPR_GTE:
	case HIR_EXPR_EQ:
	case HIR_EXPR_NEQ:
	case HIR_EXPR_PLUS:
	case HIR_EXPR_MINUS:
	case HIR_EXPR_MUL:
	case HIR_EXPR_DIV:
	case HIR_EXPR_MOD:
	case HIR_EXPR_AND:
	case HIR_EXPR_OR:
	case HIR_EXPR_XOR:
	case HIR_EXPR_SHL:
	case HIR_EXPR_SHR:
	case HIR_EXPR_SUBSCR:
		ok = lir_visit_binary_expr(dst_tmpvar, expr, block);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_LAND:
	case HIR_EXPR_LOR:
		ok = lir_visit_logical_expr(dst_tmpvar, expr, block);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_DOT:
		ok = lir_visit_dot_expr(dst_tmpvar, expr, block);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_CAPTURE:
		ok = lir_visit_capture_expr(dst_tmpvar, expr, block);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_CALL:
		ok = lir_visit_call_expr(dst_tmpvar, expr, block);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_THISCALL:
		ok = lir_visit_thiscall_expr(dst_tmpvar, expr, block);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_ARRAY:
		ok = lir_visit_array_expr(dst_tmpvar, expr, block);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_DICT:
		ok = lir_visit_dict_expr(dst_tmpvar, expr, block);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_NEW:
		ok = lir_visit_new_expr(dst_tmpvar, expr, block);
		if (!ok)
			return false;
		break;
#if defined(NOCT_USE_OPTIMIZER)
	case HIR_EXPR_PBASE:
	case HIR_EXPR_PLEN:
		ok = lir_visit_abce_unary_expr(dst_tmpvar, expr, block);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_PCHECK:
	case HIR_EXPR_TYPEIS:
		ok = lir_visit_abce_typetest_expr(dst_tmpvar, expr, block);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_PLOAD8U:
	case HIR_EXPR_PLOAD8S:
	case HIR_EXPR_PLOAD16U:
	case HIR_EXPR_PLOAD16S:
	case HIR_EXPR_PLOAD32:
	case HIR_EXPR_PLOAD64:
	case HIR_EXPR_PLOADF32:
		ok = lir_visit_binary_expr(dst_tmpvar, expr, block);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_PGATHER32:
		/*
		 * Scalar remainder/fallback retains the ordinary checked
		 * subscript semantics through the owner packed object.
		 */
		memset(&sub, 0, sizeof(sub));
		sub.type = HIR_EXPR_SUBSCR;
		sub.val.binary.expr[0] = expr->val.gather.packed;
		sub.val.binary.expr[1] = expr->val.gather.index;
		ok = lir_visit_binary_expr(dst_tmpvar, &sub, block);
		if (!ok)
			return false;
		break;
#endif
	default:
		assert(NEVER_COME_HERE);
		abort();
		break;
	}

#if defined(NOCT_USE_OPTIMIZER)
	/*
	 * Aggregate all definitions of a VM-frame slot.  A slot reused by
	 * multiple compiler-temporary lifetimes remains fixed only when every
	 * observed definition has the same primitive runtime tag.
	 */
	proven_type = lir_expr_proven_type(expr, block);
	lir_note_tmpvar_type(dst_tmpvar, proven_type);
#endif

	/* Succeeded: lowered the expression. */
	return true;
}

/* Records a definition's runtime tag in the slot-type meet lattice. */
static void
lir_note_tmpvar_type(
	int tmpvar,
	int type)
{
	if (tmpvar < 0 || tmpvar >= LIR_TMPVAR_MAX)
		return;
	if (tmpvar >= (int)tmpvar_local_count)
		tmpvar_lifetime_noted[tmpvar] = true;

	/* -O0 preserves the canonical tag+payload producer behavior. */
	if (lir_optimize_level < 1) {
		tmpvar_type_state[tmpvar] = LIR_TMP_TYPE_DYNAMIC;
		return;
	}

	/*
	 * Every definition of a checked ordinary local is either proven to
	 * match or followed by OP_CHECKTYPE.  Its canonical post-definition
	 * tag is therefore the declared primitive type even when the producer
	 * itself was dynamic.
	 */
	if (tmpvar_contract_type[tmpvar] >= 0) {
		tmpvar_type_state[tmpvar] = LIR_TMP_TYPE_FIXED;
		tmpvar_fixed_type[tmpvar] = tmpvar_contract_type[tmpvar];
		return;
	}

	/* Non-primitive or unknown types force the slot to dynamic. */
	if (type != NOCT_VALUE_INT &&
	    type != NOCT_VALUE_LONG &&
	    type != NOCT_VALUE_FLOAT &&
	    type != NOCT_VALUE_DOUBLE) {
		tmpvar_type_state[tmpvar] = LIR_TMP_TYPE_DYNAMIC;
		return;
	}

	/* Updates the slot lattice state with the observed primitive type. */
	if (tmpvar_type_state[tmpvar] == LIR_TMP_TYPE_UNSEEN) {
		tmpvar_type_state[tmpvar] = LIR_TMP_TYPE_FIXED;
		tmpvar_fixed_type[tmpvar] = (int8_t)type;
	} else if (tmpvar_type_state[tmpvar] == LIR_TMP_TYPE_FIXED &&
		   tmpvar_fixed_type[tmpvar] != type) {
		tmpvar_type_state[tmpvar] = LIR_TMP_TYPE_DYNAMIC;
	}
}

/* Lowers a unary negation or logical-not expression. */
static bool
lir_visit_unary_expr(
	int dst_tmpvar,
	struct hir_expr *expr,
	struct hir_block *block)
{
	int opr_tmpvar;
#if defined(NOCT_USE_OPTIMIZER)
	int proven_type;
#endif
	bool ok;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_NEG || expr->type == HIR_EXPR_NOT);

	/* Evaluates the operand expression into a scratch slot. */
	ok = lir_increment_tmpvar(&opr_tmpvar);
	if (!ok)
		return false;

	ok = lir_visit_expr(opr_tmpvar, expr->val.unary.expr, block);
	if (!ok)
		return false;

#if defined(NOCT_USE_OPTIMIZER)
	proven_type = lir_expr_proven_type(expr->val.unary.expr, block);
	ok = lir_put_materialize_type(opr_tmpvar, proven_type);
	if (!ok)
		return false;
#endif

	/* Emits the unary opcode for NEG or NOT. */
	switch (expr->type) {
	case HIR_EXPR_NEG:
		ok = lir_put_opcode(OP_NEG);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)opr_tmpvar);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_NOT:
		ok = lir_put_opcode(OP_NOT);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)opr_tmpvar);
		if (!ok)
			return false;
		break;
	default:
		assert(NEVER_COME_HERE);
		break;
	}

	lir_decrement_tmpvar(opr_tmpvar);

	/* Succeeded: lowered the unary expression. */
	return true;
}

/* Backpatches a 32-bit absolute jump target and registers its relocation. */
static bool
lir_patch_u32(
	uint32_t at,
	uint32_t value)
{
	if (loc_count >= LOC_MAX) {
		lir_fatal(N_TR("Too many jumps."));
		return false;
	}

	/* Writes the 32-bit target in big-endian byte order. */
	bytecode[at]     = (uint8_t)((value >> 24) & 0xff);
	bytecode[at + 1] = (uint8_t)((value >> 16) & 0xff);
	bytecode[at + 2] = (uint8_t)((value >> 8) & 0xff);
	bytecode[at + 3] = (uint8_t)(value & 0xff);

	/* Records an absolute relocation for prefix adjustment. */
	loc_tbl[loc_count].type = LOC_ABSOLUTE;
	loc_tbl[loc_count].offset = at;
	loc_tbl[loc_count].block = NULL;
	loc_tbl[loc_count].addr = value;
	loc_count++;

	/* Succeeded: backpatched and recorded the jump target. */
	return true;
}

/*
 * Checks whether a branch condition expression needs OP_COND normalization.
 *
 * Comparison, logical, and provably-integer expressions already produce a
 * NOCT_VALUE_INT tag, so they can branch directly with zero overhead.
 */
static bool
lir_cond_needs_normalize(
	struct hir_expr *expr,
	struct hir_block *block)
{
	/* Unwraps parenthesized subexpressions. */
	while (expr != NULL && expr->type == HIR_EXPR_PAR)
		expr = expr->val.unary.expr;

	if (expr == NULL)
		return true;

	/* Comparisons and boolean ops always yield NOCT_VALUE_INT (0 or 1). */
	switch (expr->type) {
	case HIR_EXPR_LT:
	case HIR_EXPR_LTE:
	case HIR_EXPR_GT:
	case HIR_EXPR_GTE:
	case HIR_EXPR_EQ:
	case HIR_EXPR_NEQ:
	case HIR_EXPR_NOT:
	case HIR_EXPR_LAND:
	case HIR_EXPR_LOR:
		return false;
	case HIR_EXPR_TERM:
		if (expr->val.term.term->type == HIR_TERM_INT)
			return false;
		break;
	default:
		break;
	}

#if defined(NOCT_USE_OPTIMIZER)
	if (lir_expr_proven_type(expr, block) == TYPED_INT)
		return false;
#else
	(void)block;
#endif

	return true;
}

/*
 * Evaluates a branch condition and normalizes non-int values via OP_COND.
 */
static bool
lir_visit_cond_expr(
	int dst_tmpvar,
	struct hir_expr *expr,
	struct hir_block *block)
{
	bool ok;
#if defined(NOCT_USE_OPTIMIZER)
	int proven_type;
#endif

	/* Evaluates the condition expression into dst_tmpvar. */
	ok = lir_visit_expr(dst_tmpvar, expr, block);
	if (!ok)
		return false;

#if defined(NOCT_USE_OPTIMIZER)
	proven_type = lir_expr_proven_type(expr, block);
	ok = lir_put_materialize_type(dst_tmpvar, proven_type);
	if (!ok)
		return false;
#endif

	/* Normalizes non-int/non-boolean conditions to NOCT_VALUE_INT 0 or 1. */
	if (lir_cond_needs_normalize(expr, block)) {
		ok = lir_put_opcode(OP_COND);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
		if (!ok)
			return false;
	}

	return true;
}

/*
 * Lowers a short-circuiting logical operator (&& or ||).
 *
 * The result is a boolean 1 or 0, and the second operand is evaluated
 * only when the first has not already decided the result.  Jump targets
 * inside the expression are backpatched here, because the block-level
 * patch table only handles jumps to whole HIR blocks.
 *
 *   &&:  eval a; if false -> Lzero
 *        eval b; if false -> Lzero
 *        dst = 1; jmp Lend
 *   Lzero: dst = 0
 *   Lend:
 *
 *   ||:  eval a; if true -> Lone
 *        eval b; if true -> Lone
 *        dst = 0; jmp Lend
 *   Lone: dst = 1
 *   Lend:
 */
static bool
lir_visit_logical_expr(
	int dst_tmpvar,
	struct hir_expr *expr,
	struct hir_block *block)
{
	int cond_tmpvar;
	bool is_and;
	bool ok;
	uint8_t short_op;
	uint32_t patch0;
	uint32_t patch1;
	uint32_t patch_skip;
	uint32_t decided_addr;
	uint32_t end_addr;

	/* Selects the short-circuit branch polarity for && vs ||. */
	is_and = false;
	if (expr->type == HIR_EXPR_LAND)
		is_and = true;

	short_op = is_and ? OP_JMPIFFALSE : OP_JMPIFTRUE;

	ok = lir_increment_tmpvar(&cond_tmpvar);
	if (!ok)
		return false;

	/* Evaluates operand 0 and short-circuits if it decides the result. */
	ok = lir_visit_cond_expr(cond_tmpvar, expr->val.binary.expr[0], block);
	if (!ok)
		return false;

	ok = lir_put_opcode(short_op);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)cond_tmpvar);
	if (!ok)
		return false;

	patch0 = bytecode_top;
	ok = lir_put_u32(0);
	if (!ok)
		return false;

	/* Evaluates operand 1 and short-circuits if it decides the result. */
	ok = lir_visit_cond_expr(cond_tmpvar, expr->val.binary.expr[1], block);
	if (!ok)
		return false;

	ok = lir_put_opcode(short_op);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)cond_tmpvar);
	if (!ok)
		return false;

	patch1 = bytecode_top;
	ok = lir_put_u32(0);
	if (!ok)
		return false;

	/* Emits the fallthrough result when neither operand short-circuited. */
	ok = lir_put_opcode(OP_ICONST);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm32(is_and ? 1u : 0u);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_JMP);
	if (!ok)
		return false;

	patch_skip = bytecode_top;
	ok = lir_put_u32(0);
	if (!ok)
		return false;

	/* Emits the short-circuit target result (0 for &&, 1 for ||). */
	decided_addr = bytecode_top;
	ok = lir_put_opcode(OP_ICONST);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm32(is_and ? 0u : 1u);
	if (!ok)
		return false;

	end_addr = bytecode_top;

	/* Backpatches the three internal branch targets. */
	ok = lir_patch_u32(patch0, decided_addr);
	if (!ok)
		return false;

	ok = lir_patch_u32(patch1, decided_addr);
	if (!ok)
		return false;

	ok = lir_patch_u32(patch_skip, end_addr);
	if (!ok)
		return false;

	lir_decrement_tmpvar(cond_tmpvar);

	/* Succeeded: lowered the short-circuiting logical expression. */
	return true;
}

/* Lowers a binary expression into typed or generic LIR bytecode. */
static bool
lir_visit_binary_expr(
	int dst_tmpvar,
	struct hir_expr *expr,
	struct hir_block *block)
{
	int opr1_tmpvar;
	int opr2_tmpvar;
	int opcode;
#if defined(NOCT_USE_OPTIMIZER)
	struct hir_expr *rhs;
	int lhs_type;
	int proven1;
	int proven2;
	bool typed_op;
#endif
	bool ok;

	assert(expr != NULL);

#if defined(NOCT_USE_OPTIMIZER)
	typed_op = false;

	/*
	 * Typed shifts (design 07): different operand shape -- the
	 * shift count is a compile-time immediate in operand 3, so the
	 * count operand is never materialized.  Requirements: proven
	 * int lhs and an int literal count in [0, 31] (an out-of-range
	 * literal stays generic and errors at runtime, unchanged).
	 */
	if ((expr->type == HIR_EXPR_SHL || expr->type == HIR_EXPR_SHR) &&
	    lir_optimize_level >= 1 &&
	    !typed_disabled) {
		rhs = expr->val.binary.expr[1];
		if (rhs->type == HIR_EXPR_TERM &&
		    rhs->val.term.term->type == HIR_TERM_INT &&
		    rhs->val.term.term->val.i >= 0 &&
		    rhs->val.term.term->val.i <= 31) {
			lhs_type = lir_expr_proven_type(expr->val.binary.expr[0], block);
			if (lhs_type == TYPED_INT) {
				ok = lir_increment_tmpvar(&opr1_tmpvar);
				if (!ok)
					return false;

				ok = lir_visit_expr(opr1_tmpvar, expr->val.binary.expr[0], block);
				if (!ok)
					return false;

				ok = lir_put_opcode((uint8_t)(expr->type == HIR_EXPR_SHL ? OP_ISHL : OP_ISHR));
				if (!ok)
					return false;

				ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
				if (!ok)
					return false;

				ok = lir_put_tmpvar((uint16_t)opr1_tmpvar);
				if (!ok)
					return false;

				/*
				 * The count is an imm8, NOT a tmpvar: the
				 * operand validators reject tmpvar indices
				 * beyond the frame size.
				 */
				ok = lir_put_imm8((uint8_t)rhs->val.term.term->val.i);
				if (!ok)
					return false;

				lir_decrement_tmpvar(opr1_tmpvar);
				typed_emit_int_count++;

				/* Succeeded: emitted a typed immediate shift. */
				return true;
			}
		}
	}
#endif

	/* Evaluates operand 1 into a scratch slot. */
	ok = lir_increment_tmpvar(&opr1_tmpvar);
	if (!ok)
		return false;

	ok = lir_visit_expr(opr1_tmpvar, expr->val.binary.expr[0], block);
	if (!ok)
		return false;

	/* Evaluates operand 2 into a scratch slot. */
	ok = lir_increment_tmpvar(&opr2_tmpvar);
	if (!ok)
		return false;

	ok = lir_visit_expr(opr2_tmpvar, expr->val.binary.expr[1], block);
	if (!ok)
		return false;

#if defined(NOCT_USE_OPTIMIZER)
	/*
	 * Typed arithmetic (design 07): same operand shape as the
	 * generic ops, so only the opcode differs.
	 */
	opcode = lir_typed_binary_opcode(expr, block);
	if (opcode >= 0) {
		typed_op = true;
		if (opcode == OP_IDIV_CHECKED || opcode == OP_IMOD_CHECKED) {
			typed_emit_int_count++;
			typed_emit_checked_div_count++;
		} else if (opcode >= OP_FADD) {
			typed_emit_float_count++;
		} else {
			typed_emit_int_count++;
		}

		goto put;
	}
#endif

	/* Counts binary sites that fell back to generic dispatch. */
	switch (expr->type) {
	case HIR_EXPR_LT:
	case HIR_EXPR_LTE:
	case HIR_EXPR_GT:
	case HIR_EXPR_GTE:
	case HIR_EXPR_EQ:
	case HIR_EXPR_NEQ:
	case HIR_EXPR_PLUS:
	case HIR_EXPR_MINUS:
	case HIR_EXPR_MUL:
	case HIR_EXPR_DIV:
	case HIR_EXPR_MOD:
	case HIR_EXPR_AND:
	case HIR_EXPR_OR:
	case HIR_EXPR_XOR:
	case HIR_EXPR_SHL:
	case HIR_EXPR_SHR:
		if (lir_optimize_level >= 1 && !typed_disabled)
			typed_generic_count++;
		break;
	default:
		break;
	}

	/* Selects the generic binary or packed-load opcode. */
	switch (expr->type) {
	case HIR_EXPR_LT:
		opcode = OP_LT;
		break;
	case HIR_EXPR_LTE:
		opcode = OP_LTE;
		break;
	case HIR_EXPR_EQ:
		opcode = OP_EQ;
		break;
	case HIR_EXPR_NEQ:
		opcode = OP_NEQ;
		break;
	case HIR_EXPR_GTE:
		opcode = OP_GTE;
		break;
	case HIR_EXPR_GT:
		opcode = OP_GT;
		break;
	case HIR_EXPR_PLUS:
		opcode = OP_ADD;
		break;
	case HIR_EXPR_MINUS:
		opcode = OP_SUB;
		break;
	case HIR_EXPR_MUL:
		opcode = OP_MUL;
		break;
	case HIR_EXPR_DIV:
		opcode = OP_DIV;
		break;
	case HIR_EXPR_MOD:
		opcode = OP_MOD;
		break;
	case HIR_EXPR_AND:
		opcode = OP_AND;
		break;
	case HIR_EXPR_OR:
		opcode = OP_OR;
		break;
	case HIR_EXPR_XOR:
		opcode = OP_XOR;
		break;
	case HIR_EXPR_SHL:
		opcode = OP_SHL;
		break;
	case HIR_EXPR_SHR:
		opcode = OP_SHR;
		break;
	case HIR_EXPR_SUBSCR:
		opcode = OP_LOADARRAY;
		break;
#if defined(NOCT_USE_OPTIMIZER)
	case HIR_EXPR_PLOAD8U:
		opcode = OP_PLOAD8U;
		break;
	case HIR_EXPR_PLOAD8S:
		opcode = OP_PLOAD8S;
		break;
	case HIR_EXPR_PLOAD16U:
		opcode = OP_PLOAD16U;
		break;
	case HIR_EXPR_PLOAD16S:
		opcode = OP_PLOAD16S;
		break;
	case HIR_EXPR_PLOAD32:
		opcode = OP_PLOAD32;
		break;
	case HIR_EXPR_PLOAD64:
		opcode = OP_PLOAD64;
		break;
	case HIR_EXPR_PLOADF32:
		opcode = OP_PLOADF32;
		break;
#endif
	default:
		opcode = -1;
		assert(NEVER_COME_HERE);
		break;
	}

#if defined(NOCT_USE_OPTIMIZER)
put:
	/* Materializes operand tags before generic binary instructions. */
	if (!typed_op) {
		proven1 = lir_expr_proven_type(expr->val.binary.expr[0], block);
		ok = lir_put_materialize_type(opr1_tmpvar, proven1);
		if (!ok)
			return false;

		proven2 = lir_expr_proven_type(expr->val.binary.expr[1], block);
		ok = lir_put_materialize_type(opr2_tmpvar, proven2);
		if (!ok)
			return false;
	}
#endif

	/* Emits the selected binary opcode and its three slot operands. */
	ok = lir_put_opcode((uint8_t)opcode);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)opr1_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)opr2_tmpvar);
	if (!ok)
		return false;

	lir_decrement_tmpvar(opr2_tmpvar);
	lir_decrement_tmpvar(opr1_tmpvar);

	/* Succeeded: lowered the binary expression. */
	return true;
}

/* Lowers a dot-access expression into OP_LOADDOT. */
static bool
lir_visit_dot_expr(
	int dst_tmpvar,
	struct hir_expr *expr,
	struct hir_block *block)
{
	int opr_tmpvar;
	bool ok;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_DOT);
	assert(expr->val.dot.obj != NULL);
	assert(expr->val.dot.symbol != NULL);

	/* Evaluates the object expression into a scratch slot. */
	ok = lir_increment_tmpvar(&opr_tmpvar);
	if (!ok)
		return false;

	ok = lir_visit_expr(opr_tmpvar, expr->val.dot.obj, block);
	if (!ok)
		return false;

	/* Emits the property-load instruction. */
	ok = lir_put_opcode(OP_LOADDOT);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)opr_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_string(expr->val.dot.symbol);
	if (!ok)
		return false;

	lir_decrement_tmpvar(opr_tmpvar);

	/* Succeeded: lowered the dot expression. */
	return true;
}

/*
 * Lowers a CSE capture expression (docs/design/05-cse.md).
 * Evaluates the inner expression into dst, then copies into the home local.
 */
static bool
lir_visit_capture_expr(
	int dst_tmpvar,
	struct hir_expr *expr,
	struct hir_block *block)
{
	int local_index;
	bool ok;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_CAPTURE);
	assert(expr->val.capture.expr != NULL);
	assert(expr->val.capture.symbol != NULL);

	/* Evaluates the captured inner expression into dst_tmpvar. */
	ok = lir_visit_expr(dst_tmpvar, expr->val.capture.expr, block);
	if (!ok)
		return false;

	/* Copies the computed value into the home local variable slot. */
	local_index = lir_get_local_index(block, expr->val.capture.symbol);
	assert(local_index >= 0);

	ok = lir_put_opcode(OP_ASSIGN);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)local_index);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	/* Succeeded: lowered the CSE capture expression. */
	return true;
}

/* Lowers a function-call expression into OP_CALL. */
static bool
lir_visit_call_expr(
	int dst_tmpvar,
	struct hir_expr *expr,
	struct hir_block *block)
{
	int arg_tmpvar[HIR_PARAM_SIZE];
	uint32_t arg_count;
	int func_tmpvar;
#if defined(NOCT_USE_OPTIMIZER)
	int proven_type;
#endif
	int i;
	bool ok;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_CALL);
	assert(expr->val.call.func != NULL);
	assert(expr->val.call.arg_count <= HIR_PARAM_SIZE);

	arg_count = expr->val.call.arg_count;

	/* Evaluates the callee expression into a scratch slot. */
	ok = lir_increment_tmpvar(&func_tmpvar);
	if (!ok)
		return false;

	ok = lir_visit_expr(func_tmpvar, expr->val.call.func, block);
	if (!ok)
		return false;

	/* Evaluates each call argument left-to-right into scratch slots. */
	for (i = 0; i < (int)arg_count; i++) {
		ok = lir_increment_tmpvar(&arg_tmpvar[i]);
		if (!ok)
			return false;

		ok = lir_visit_expr(arg_tmpvar[i], expr->val.call.arg[i], block);
		if (!ok)
			return false;
	}

#if defined(NOCT_USE_OPTIMIZER)
	/* Materializes proven primitive tags for all call arguments. */
	for (i = 0; i < (int)arg_count; i++) {
		proven_type = lir_expr_proven_type(expr->val.call.arg[i], block);
		ok = lir_put_materialize_type(arg_tmpvar[i], proven_type);
		if (!ok)
			return false;
	}
#endif

	/* Emits OP_CALL with destination, callee, count, and argument slots. */
	ok = lir_put_opcode(OP_CALL);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)func_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm8((uint8_t)arg_count);
	if (!ok)
		return false;

	/* Writes each argument slot index in order. */
	for (i = 0; i < (int)arg_count; i++) {
		ok = lir_put_tmpvar((uint16_t)arg_tmpvar[i]);
		if (!ok)
			return false;
	}

	/* Releases argument and callee scratch slots in reverse allocation order. */
	for (i = (int)arg_count - 1; i >= 0; i--)
		lir_decrement_tmpvar(arg_tmpvar[i]);

	lir_decrement_tmpvar(func_tmpvar);

	/* Succeeded: lowered the call expression. */
	return true;
}

/* Lowers a method-call expression into OP_THISCALL. */
static bool
lir_visit_thiscall_expr(
	int dst_tmpvar,
	struct hir_expr *expr,
	struct hir_block *block)
{
	int arg_tmpvar[HIR_PARAM_SIZE];
	int arg_count;
	int obj_tmpvar;
	int func_tmpvar;
#if defined(NOCT_USE_OPTIMIZER)
	int proven_type;
#endif
	int i;
	bool ok;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_THISCALL);
	assert(expr->val.thiscall.func != NULL);
	assert(expr->val.thiscall.arg_count <= HIR_PARAM_SIZE);

	arg_count = (int)expr->val.thiscall.arg_count;

	/* Evaluates the receiver object expression into a scratch slot. */
	ok = lir_increment_tmpvar(&obj_tmpvar);
	if (!ok)
		return false;

	ok = lir_visit_expr(obj_tmpvar, expr->val.thiscall.obj, block);
	if (!ok)
		return false;

	/* Resolves and roots the callee before evaluating arguments. */
	ok = lir_increment_tmpvar(&func_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_LOADDOT);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)func_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)obj_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_string(expr->val.thiscall.func);
	if (!ok)
		return false;

	/* Evaluates each method argument left-to-right into scratch slots. */
	for (i = 0; i < arg_count; i++) {
		ok = lir_increment_tmpvar(&arg_tmpvar[i]);
		if (!ok)
			return false;

		ok = lir_visit_expr(arg_tmpvar[i], expr->val.thiscall.arg[i], block);
		if (!ok)
			return false;
	}

#if defined(NOCT_USE_OPTIMIZER)
	/* Materializes proven primitive tags for all method arguments. */
	for (i = 0; i < arg_count; i++) {
		proven_type = lir_expr_proven_type(expr->val.thiscall.arg[i], block);
		ok = lir_put_materialize_type(arg_tmpvar[i], proven_type);
		if (!ok)
			return false;
	}
#endif

	/* Emits OP_THISCALL with destination, receiver, callee, and args. */
	ok = lir_put_opcode(OP_THISCALL);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)obj_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)func_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm8((uint8_t)arg_count);
	if (!ok)
		return false;

	/* Writes each argument slot index in order. */
	for (i = 0; i < arg_count; i++) {
		ok = lir_put_tmpvar((uint16_t)arg_tmpvar[i]);
		if (!ok)
			return false;
	}

	/* Releases argument, callee, and receiver scratch slots. */
	for (i = arg_count - 1; i >= 0; i--)
		lir_decrement_tmpvar(arg_tmpvar[i]);

	lir_decrement_tmpvar(func_tmpvar);
	lir_decrement_tmpvar(obj_tmpvar);

	/* Succeeded: lowered the method-call expression. */
	return true;
}

/* Lowers an array literal expression into OP_ACONST and element stores. */
static bool
lir_visit_array_expr(
	int dst_tmpvar,
	struct hir_expr *expr,
	struct hir_block *block)
{
	size_t elem_count;
	size_t i;
	int build_tmpvar;
	int elem_tmpvar;
	int index_tmpvar;
#if defined(NOCT_USE_OPTIMIZER)
	int proven_type;
#endif
	bool ok;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_ARRAY);
	assert(expr->val.array.elem_count > 0);

	elem_count = expr->val.array.elem_count;

	/* Builds in a scratch tmpvar; see lir_visit_dict_expr. */
	ok = lir_increment_tmpvar(&build_tmpvar);
	if (!ok)
		return false;

	/*
	 * build_tmpvar is written by EMPTYARRAY directly rather than through
	 * lir_visit_expr(); record the reference definition in the slot meet.
	 */
	lir_note_tmpvar_type(build_tmpvar, NOCT_VALUE_ARRAY);

	/* Allocates the empty array object. */
	ok = lir_put_opcode(OP_ACONST);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)build_tmpvar);
	if (!ok)
		return false;

	/* Allocates scratch slots for element values and indices. */
	ok = lir_increment_tmpvar(&elem_tmpvar);
	if (!ok)
		return false;

	ok = lir_increment_tmpvar(&index_tmpvar);
	if (!ok)
		return false;

	/* Evaluates and stores each array literal element in order. */
	for (i = 0; i < elem_count; i++) {
		ok = lir_visit_expr(elem_tmpvar, expr->val.array.elem[i], block);
		if (!ok)
			return false;

		ok = lir_put_opcode(OP_ICONST);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)index_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_imm32((uint32_t)i);
		if (!ok)
			return false;

#if defined(NOCT_USE_OPTIMIZER)
		ok = lir_put_materialize_type(index_tmpvar, NOCT_VALUE_INT);
		if (!ok)
			return false;

		proven_type = lir_expr_proven_type(expr->val.array.elem[i], block);
		ok = lir_put_materialize_type(elem_tmpvar, proven_type);
		if (!ok)
			return false;
#endif

		ok = lir_put_opcode(OP_STOREARRAY);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)build_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)index_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)elem_tmpvar);
		if (!ok)
			return false;
	}

	/* Moves the finished array into dst_tmpvar. */
	ok = lir_put_opcode(OP_ASSIGN);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)build_tmpvar);
	if (!ok)
		return false;

	lir_decrement_tmpvar(index_tmpvar);
	lir_decrement_tmpvar(elem_tmpvar);
	lir_decrement_tmpvar(build_tmpvar);

	/* Succeeded: lowered the array literal expression. */
	return true;
}

/* Lowers a dictionary literal expression into OP_DCONST and key stores. */
static bool
lir_visit_dict_expr(
	int dst_tmpvar,
	struct hir_expr *expr,
	struct hir_block *block)
{
	size_t kv_count;
	size_t i;
	int build_tmpvar;
	int key_tmpvar;
	int value_tmpvar;
	int index_tmpvar;
#if defined(NOCT_USE_OPTIMIZER)
	int proven_type;
#endif
	bool ok;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_DICT);

	kv_count = expr->val.dict.kv_count;

	/*
	 * Build the dictionary in a scratch tmpvar, not in dst: dst may
	 * alias a slot the value expressions still read (the $return
	 * slot is parameter 0's slot, so "return {k: param};" would
	 * otherwise store the dictionary into itself).
	 */
	ok = lir_increment_tmpvar(&build_tmpvar);
	if (!ok)
		return false;

	/*
	 * build_tmpvar is written by EMPTYDICT directly rather than through
	 * lir_visit_expr(); record the reference definition in the slot meet.
	 */
	lir_note_tmpvar_type(build_tmpvar, NOCT_VALUE_DICT);
	ok = lir_put_opcode(OP_DCONST);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)build_tmpvar);
	if (!ok)
		return false;

	/* Allocates scratch slots for keys, values, and unused index slot. */
	ok = lir_increment_tmpvar(&key_tmpvar);
	if (!ok)
		return false;

	/* key_tmpvar is written by SCONST directly in the loop. */
	lir_note_tmpvar_type(key_tmpvar, NOCT_VALUE_STRING);
	ok = lir_increment_tmpvar(&value_tmpvar);
	if (!ok)
		return false;

	ok = lir_increment_tmpvar(&index_tmpvar);
	if (!ok)
		return false;

	/* Evaluates and stores each dictionary key-value pair in order. */
	for (i = 0; i < kv_count; i++) {
		ok = lir_visit_expr(value_tmpvar, expr->val.dict.value[i], block);
		if (!ok)
			return false;

		ok = lir_put_opcode(OP_SCONST);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)key_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_string(expr->val.dict.key[i]);
		if (!ok)
			return false;

#if defined(NOCT_USE_OPTIMIZER)
		proven_type = lir_expr_proven_type(expr->val.dict.value[i], block);
		ok = lir_put_materialize_type(value_tmpvar, proven_type);
		if (!ok)
			return false;
#endif

		ok = lir_put_opcode(OP_STOREARRAY);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)build_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)key_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)value_tmpvar);
		if (!ok)
			return false;
	}

	/* Moves the finished dictionary into dst_tmpvar. */
	ok = lir_put_opcode(OP_ASSIGN);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)build_tmpvar);
	if (!ok)
		return false;

	lir_decrement_tmpvar(index_tmpvar);
	lir_decrement_tmpvar(value_tmpvar);
	lir_decrement_tmpvar(key_tmpvar);
	lir_decrement_tmpvar(build_tmpvar);

	/* Succeeded: lowered the dictionary literal expression. */
	return true;
}

/* Lowers a new-object expression into a Dict.merge call. */
static bool
lir_visit_new_expr(
	int dst_tmpvar,
	struct hir_expr *expr,
	struct hir_block *block)
{
	int new_tmpvar;
	int cls_tmpvar;
	int init_tmpvar;
	bool ok;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_NEW);
	assert(expr->val.new_.cls != NULL);

	/* Loads the Dict.merge helper function. */
	ok = lir_increment_tmpvar(&new_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_LOADSYMBOL);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)new_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_string("Dict.merge");
	if (!ok)
		return false;

	/* Loads the class prototype dictionary by name. */
	ok = lir_increment_tmpvar(&cls_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_LOADSYMBOL);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)cls_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_string(expr->val.new_.cls);
	if (!ok)
		return false;

	/* Evaluates the initializer dictionary or creates an empty one. */
	ok = lir_increment_tmpvar(&init_tmpvar);
	if (!ok)
		return false;

	if (expr->val.new_.init != NULL) {
		ok = lir_visit_expr(init_tmpvar, expr->val.new_.init, block);
		if (!ok)
			return false;
	} else {
		ok = lir_put_opcode(OP_DCONST);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)init_tmpvar);
		if (!ok)
			return false;
	}

	/* Calls Dict.merge(cls, init) into dst_tmpvar. */
	ok = lir_put_opcode(OP_CALL);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)new_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm8((uint8_t)2);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)cls_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)init_tmpvar);
	if (!ok)
		return false;

	lir_decrement_tmpvar(init_tmpvar);
	lir_decrement_tmpvar(cls_tmpvar);
	lir_decrement_tmpvar(new_tmpvar);

	/* Succeeded: lowered the new-object expression. */
	return true;
}

/* Lowers a terminal HIR node into LIR bytecode writing dst_tmpvar. */
static bool
lir_visit_term(
	int dst_tmpvar,
	struct hir_term *term,
	struct hir_block *block)
{
	bool ok;

	assert(term != NULL);

	/* Dispatches lowering by terminal kind. */
	switch (term->type) {
	case HIR_TERM_SYMBOL:
		ok = lir_visit_symbol_term(dst_tmpvar, term, block);
		if (!ok)
			return false;
		break;
	case HIR_TERM_INT:
		ok = lir_visit_int_term(dst_tmpvar, term);
		if (!ok)
			return false;
		break;
	case HIR_TERM_LONG:
		ok = lir_visit_long_term(dst_tmpvar, term);
		if (!ok)
			return false;
		break;
	case HIR_TERM_FLOAT:
		ok = lir_visit_float_term(dst_tmpvar, term);
		if (!ok)
			return false;
		break;
	case HIR_TERM_DOUBLE:
		ok = lir_visit_double_term(dst_tmpvar, term);
		if (!ok)
			return false;
		break;
	case HIR_TERM_STRING:
		ok = lir_visit_string_term(dst_tmpvar, term);
		if (!ok)
			return false;
		break;
	case HIR_TERM_EMPTY_ARRAY:
		ok = lir_visit_empty_array_term(dst_tmpvar, term);
		if (!ok)
			return false;
		break;
	case HIR_TERM_EMPTY_DICT:
		ok = lir_visit_empty_dict_term(dst_tmpvar, term);
		if (!ok)
			return false;
		break;
	default:
		assert(NEVER_COME_HERE);
		break;
	}

	/* Succeeded: lowered the terminal node. */
	return true;
}

/* Lowers a symbol reference terminal into OP_ASSIGN or OP_LOADSYMBOL. */
static bool
lir_visit_symbol_term(
	int dst_tmpvar,
	struct hir_term *term,
	struct hir_block *block)
{
	struct hir_block *func;
	struct hir_local *local;
	bool ok;

	assert(term != NULL);
	assert(term->type == HIR_TERM_SYMBOL);

	/* Walks up to the enclosing function block. */
	func = block->parent;
	while (func->type != HIR_BLOCK_FUNC)
		func = func->parent;

	/* Searches the function's local variable list for the symbol. */
	local = func->val.func.local;
	while (local != NULL) {
		if (strcmp(local->symbol, term->val.symbol) == 0)
			break;

		local = local->next;
	}

	/* Emits a local slot copy or a global symbol load. */
	if (local != NULL) {
		ok = lir_put_opcode(OP_ASSIGN);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)local->index);
		if (!ok)
			return false;
	} else {
		ok = lir_put_opcode(OP_LOADSYMBOL);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
		if (!ok)
			return false;

		ok = lir_put_string(term->val.symbol);
		if (!ok)
			return false;
	}

	/* Succeeded: lowered the symbol terminal. */
	return true;
}

/* Lowers a 32-bit integer literal terminal into OP_ICONST. */
static bool
lir_visit_int_term(
	int dst_tmpvar,
	struct hir_term *term)
{
	bool ok;

	assert(term != NULL);
	assert(term->type == HIR_TERM_INT);

	/* Emits OP_ICONST with the destination slot and 32-bit value. */
	ok = lir_put_opcode(OP_ICONST);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm32((uint32_t)term->val.i);
	if (!ok)
		return false;

	/* Succeeded: lowered the int literal terminal. */
	return true;
}

/* Lowers a 64-bit integer literal terminal into OP_LICONST. */
static bool
lir_visit_long_term(
	int dst_tmpvar,
	struct hir_term *term)
{
	bool ok;

	assert(term != NULL);
	assert(term->type == HIR_TERM_LONG);

	/* Emits OP_LICONST with the destination slot and 64-bit value. */
	ok = lir_put_opcode(OP_LICONST);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm64((uint64_t)term->val.l);
	if (!ok)
		return false;

	/* Succeeded: lowered the long literal terminal. */
	return true;
}

/* Lowers a 32-bit float literal terminal into OP_FCONST. */
static bool
lir_visit_float_term(
	int dst_tmpvar,
	struct hir_term *term)
{
	uint32_t data;
	bool ok;

	assert(term != NULL);
	assert(term->type == HIR_TERM_FLOAT);

	/* Copies the IEEE-754 bit pattern for bytecode serialization. */
	data = *(uint32_t *)&term->val.f;

	/* Emits OP_FCONST with the destination slot and 32-bit bits. */
	ok = lir_put_opcode(OP_FCONST);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm32(data);
	if (!ok)
		return false;

	/* Succeeded: lowered the float literal terminal. */
	return true;
}

/* Lowers a 64-bit double literal terminal into OP_LFCONST. */
static bool
lir_visit_double_term(
	int dst_tmpvar,
	struct hir_term *term)
{
	uint64_t data;
	bool ok;

	assert(term != NULL);
	assert(term->type == HIR_TERM_DOUBLE);

	/* Copies the IEEE-754 bit pattern for bytecode serialization. */
	data = *(uint64_t *)&term->val.lf;

	/* Emits OP_LFCONST with the destination slot and 64-bit bits. */
	ok = lir_put_opcode(OP_LFCONST);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm64(data);
	if (!ok)
		return false;

	/* Succeeded: lowered the double literal terminal. */
	return true;
}

/* Lowers a string literal terminal into OP_SCONST. */
static bool
lir_visit_string_term(
	int dst_tmpvar,
	struct hir_term *term)
{
	bool ok;

	assert(term != NULL);
	assert(term->type == HIR_TERM_STRING);

	/* Emits OP_SCONST with the destination slot and string bytes. */
	ok = lir_put_opcode(OP_SCONST);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_string(term->val.s);
	if (!ok)
		return false;

	/* Succeeded: lowered the string literal terminal. */
	return true;
}

/* Lowers an empty-array literal terminal into OP_ACONST. */
static bool
lir_visit_empty_array_term(
	int dst_tmpvar,
	struct hir_term *term)
{
	bool ok;

	UNUSED_PARAMETER(term);

	assert(term != NULL);
	assert(term->type == HIR_TERM_EMPTY_ARRAY);

	/* Emits OP_ACONST for the destination slot. */
	ok = lir_put_opcode(OP_ACONST);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	/* Succeeded: lowered the empty-array literal terminal. */
	return true;
}

/* Lowers an empty-dictionary literal terminal into OP_DCONST. */
static bool
lir_visit_empty_dict_term(
	int dst_tmpvar,
	struct hir_term *term)
{
	bool ok;

	UNUSED_PARAMETER(term);

	assert(term != NULL);
	assert(term->type == HIR_TERM_EMPTY_DICT);

	/* Emits OP_DCONST for the destination slot. */
	ok = lir_put_opcode(OP_DCONST);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	/* Succeeded: lowered the empty-dictionary literal terminal. */
	return true;
}

#if defined(NOCT_USE_OPTIMIZER)
/* Encodes a declared type and flags for OP_CHECKTYPE. */
static int
lir_typecheck_code(
	int type,
	int packed_type,
	bool restricted,
	bool is_return,
	bool is_local)
{
	int code;

	code = type;
	if (type == NOCT_VALUE_PACKED &&
	    packed_type >= 0 &&
	    packed_type != NOCT_PACKED_ANY) {
		if (restricted)
			code = TYPECHECK_RPACKED_BASE + packed_type;
		else
			code = TYPECHECK_PACKED_BASE + packed_type;
	}

	if (is_return)
		code |= TYPECHECK_RETURN_FLAG;
	if (is_local)
		code |= TYPECHECK_LOCAL_FLAG;

	/* Succeeded: returns the encoded type-check byte. */
	return code;
}
#endif /* NOCT_USE_OPTIMIZER */

/* Walks parent links to return the enclosing HIR function block. */
static struct hir_block *
lir_root_func(
	struct hir_block *block)
{
	/* Advances up the block parent chain until the function root. */
	while (block != NULL && block->type != HIR_BLOCK_FUNC)
		block = block->parent;

	/* Returns the enclosing function block, or NULL. */
	return block;
}

/* Allocates the next scratch temporary slot from the frame stack. */
static bool
lir_increment_tmpvar(
	int *tmpvar_index)
{
	if (tmpvar_top >= LIR_SLOT_MAX) {
		lir_too_many_slots();
		return false;
	}

	/* Assigns the next slot and updates the high-water mark. */
	*tmpvar_index = (int)tmpvar_top;
	tmpvar_lifetime_noted[*tmpvar_index] = false;
	tmpvar_top++;
	if (tmpvar_top > tmpvar_count)
		tmpvar_count = tmpvar_top;

	/* Succeeded: allocated a scratch temporary slot. */
	return true;
}

/* Releases the top scratch temporary slot and finalizes its lifetime tag. */
static bool
lir_decrement_tmpvar(
	int tmpvar_index)
{
	assert(tmpvar_index == (int)tmpvar_top - 1);
	assert(tmpvar_top > 0);

	/*
	 * Visitors that write a scratch slot without going through
	 * lir_visit_expr() must explicitly call lir_note_tmpvar_type().
	 * Otherwise that lifetime is dynamic, preventing an earlier fixed
	 * lifetime of the same physical slot from being trusted by the JIT.
	 */
	if (tmpvar_index >= (int)tmpvar_local_count &&
	    !tmpvar_lifetime_noted[tmpvar_index])
		tmpvar_type_state[tmpvar_index] = LIR_TMP_TYPE_DYNAMIC;

	tmpvar_top--;

	/* Succeeded: released the scratch temporary slot. */
	return true;
}

/* Appends one opcode byte and updates vector/FMA function metadata flags. */
static bool
lir_put_opcode(
	uint8_t opcode)
{
	bool ok;

#if defined(NOCT_USE_OPTIMIZER)
	/* Tracks whether the function uses vector or FMA instructions. */
	if ((opcode >= OP_VLOADI32X4 && opcode <= OP_VCVTF32I32X4) ||
	    opcode == OP_VORI32X4I ||
	    opcode == OP_VFMAF32X4 ||
	    opcode == OP_VCMPI32X4 ||
	    opcode == OP_VCMPF32X4 ||
	    opcode == OP_VSELECT128 ||
	    opcode == OP_VMINS32X4 ||
	    opcode == OP_VMAXS32X4)
		has_vector_ops = true;

	if (opcode == OP_VMASKSTOREI32X4)
		has_vector_ops = true;
	if (opcode == OP_VINDUCTF32X4 || opcode == OP_VGATHERI32X4_CHECKED)
		has_vector_ops = true;
	if (opcode == OP_VFMAF32X4)
		has_fma_ops = true;
#endif

	/* Writes the opcode byte into the bytecode buffer. */
	ok = lir_put_u8(opcode);
	if (!ok)
		return false;

	/* Succeeded: emitted the opcode byte. */
	return true;
}

/* Appends a 16-bit temporary-slot index to the bytecode buffer. */
static bool
lir_put_tmpvar(
	uint16_t index)
{
	bool ok;

	/* Writes the 16-bit slot index in big-endian order. */
	ok = lir_put_u16(index);
	if (!ok)
		return false;

	/* Succeeded: emitted the tmpvar operand. */
	return true;
}

/* Appends an 8-bit immediate value to the bytecode buffer. */
static bool
lir_put_imm8(
	uint8_t imm)
{
	bool ok;

	/* Writes the 8-bit immediate operand. */
	ok = lir_put_u8(imm);
	if (!ok)
		return false;

	/* Succeeded: emitted the 8-bit immediate. */
	return true;
}

/* Appends a 32-bit immediate value to the bytecode buffer. */
static bool
lir_put_imm32(
	uint32_t imm)
{
	bool ok;

	/* Writes the 32-bit immediate operand. */
	ok = lir_put_u32(imm);
	if (!ok)
		return false;

	/* Succeeded: emitted the 32-bit immediate. */
	return true;
}

/* Appends a 64-bit immediate value to the bytecode buffer. */
static bool
lir_put_imm64(
	uint64_t imm)
{
	bool ok;

	/* Writes the 64-bit immediate operand. */
	ok = lir_put_u64(imm);
	if (!ok)
		return false;

	/* Succeeded: emitted the 64-bit immediate. */
	return true;
}

/* Reserves a 32-bit branch target to a block's entry address. */
static bool
lir_put_branch_addr(
	struct hir_block *block)
{
	assert(block != NULL);

	if (loc_count >= LOC_MAX) {
		lir_fatal(N_TR("Too many jumps."));
		return false;
	}

	/* Records a block-top relocation and emits a placeholder offset. */
	loc_tbl[loc_count].type = LOC_BLOCK_TOP;
	loc_tbl[loc_count].offset = (uint32_t)bytecode_top;
	loc_tbl[loc_count].block = block;
	loc_count++;

	bytecode[bytecode_top] = 0xff;
	bytecode[bytecode_top + 1] = 0xff;
	bytecode[bytecode_top + 2] = 0xff;
	bytecode[bytecode_top + 3] = 0xff;
	bytecode_top += 4;

	/* Succeeded: reserved the block branch target. */
	return true;
}

/* Reserves a 32-bit branch target to a loop block's continue address. */
static bool
lir_put_continue_addr(
	struct hir_block *block)
{
	assert(block != NULL);
	assert(block->type == HIR_BLOCK_FOR || block->type == HIR_BLOCK_WHILE);

	if (loc_count >= LOC_MAX) {
		lir_fatal(N_TR("Too many jumps."));
		return false;
	}

	/* Records a loop-continue relocation and emits a placeholder offset. */
	loc_tbl[loc_count].type = LOC_BLOCK_CONTINUE;
	loc_tbl[loc_count].offset = (uint32_t)bytecode_top;
	loc_tbl[loc_count].block = block;
	loc_count++;

	bytecode[bytecode_top] = 0xff;
	bytecode[bytecode_top + 1] = 0xff;
	bytecode[bytecode_top + 2] = 0xff;
	bytecode[bytecode_top + 3] = 0xff;
	bytecode_top += 4;

	/* Succeeded: reserved the loop continue target. */
	return true;
}

/* Emits a 32-bit absolute branch target and records its relocation. */
static bool
lir_put_absolute_addr(
	uint32_t addr)
{
	bool ok;

	if (loc_count >= LOC_MAX) {
		lir_fatal(N_TR("Too many jumps."));
		return false;
	}

	/* Records an absolute relocation before writing the address. */
	loc_tbl[loc_count].type = LOC_ABSOLUTE;
	loc_tbl[loc_count].offset = (uint32_t)bytecode_top;
	loc_tbl[loc_count].block = NULL;
	loc_tbl[loc_count].addr = addr;
	loc_count++;

	ok = lir_put_imm32(addr);
	if (!ok)
		return false;

	/* Succeeded: emitted and recorded the absolute address. */
	return true;
}

/* Appends a length- and hash-prefixed NUL-terminated string to bytecode. */
static bool
lir_put_string(
	const char *s)
{
	uint32_t len;
	uint32_t hash;
	uint32_t i;
	bool ok;

	/* Writes the string byte length including the NUL terminator. */
	len = (uint32_t)strlen(s) + 1;
	ok = lir_put_u32(len);
	if (!ok)
		return false;

	/* Writes the precomputed string hash. */
	hash = noct_string_hash(s);
	ok = lir_put_u32(hash);
	if (!ok)
		return false;

	/* Writes each character byte including the NUL terminator. */
	for (i = 0; i < len; i++) {
		ok = lir_put_u8((uint8_t)*s++);
		if (!ok)
			return false;
	}

	/* Succeeded: serialized the string immediate. */
	return true;
}

/* Appends one byte to the bytecode buffer if space remains. */
static bool
lir_put_u8(
	uint8_t b)
{
	if (bytecode_top + 1 > BYTECODE_BUF_SIZE)
		return false;

	bytecode[bytecode_top] = b;
	bytecode_top++;

	/* Succeeded: wrote one byte. */
	return true;
}

/* Appends a big-endian 16-bit integer to the bytecode buffer. */
static bool
lir_put_u16(
	uint16_t b)
{
	if (bytecode_top + 2 > BYTECODE_BUF_SIZE)
		return false;

	bytecode[bytecode_top] = (uint8_t)((b >> 8) & 0xff);
	bytecode[bytecode_top + 1] = (uint8_t)(b & 0xff);
	bytecode_top += 2;

	/* Succeeded: wrote two bytes. */
	return true;
}

/* Appends a big-endian 32-bit integer to the bytecode buffer. */
static bool
lir_put_u32(
	uint32_t b)
{
	if (bytecode_top + 4 > BYTECODE_BUF_SIZE)
		return false;

	bytecode[bytecode_top] = (uint8_t)((b >> 24) & 0xff);
	bytecode[bytecode_top + 1] = (uint8_t)((b >> 16) & 0xff);
	bytecode[bytecode_top + 2] = (uint8_t)((b >> 8) & 0xff);
	bytecode[bytecode_top + 3] = (uint8_t)(b & 0xff);
	bytecode_top += 4;

	/* Succeeded: wrote four bytes. */
	return true;
}

/* Appends a big-endian 64-bit integer to the bytecode buffer. */
static bool
lir_put_u64(
	uint64_t b)
{
	if (bytecode_top + 8 > BYTECODE_BUF_SIZE)
		return false;

	bytecode[bytecode_top] = (uint8_t)((b >> 56) & 0xff);
	bytecode[bytecode_top + 1] = (uint8_t)((b >> 48) & 0xff);
	bytecode[bytecode_top + 2] = (uint8_t)((b >> 40) & 0xff);
	bytecode[bytecode_top + 3] = (uint8_t)((b >> 32) & 0xff);
	bytecode[bytecode_top + 4] = (uint8_t)((b >> 24) & 0xff);
	bytecode[bytecode_top + 5] = (uint8_t)((b >> 16) & 0xff);
	bytecode[bytecode_top + 6] = (uint8_t)((b >> 8) & 0xff);
	bytecode[bytecode_top + 7] = (uint8_t)(b & 0xff);
	bytecode_top += 8;

	/* Succeeded: wrote eight bytes. */
	return true;
}

/* Resolves all jump relocations after prepending the type-metadata prefix. */
static void
patch_block_address(
	uint32_t prefix)
{
	uint32_t offset;
	uint32_t addr;
	int i;

	/* Patches each recorded jump-target slot with its final byte offset. */
	for (i = 0; i < loc_count; i++) {
		switch (loc_tbl[i].type) {
		case LOC_BLOCK_TOP:
			offset = loc_tbl[i].offset + prefix;
			addr = loc_tbl[i].block->addr + prefix;
			bytecode[offset] = (uint8_t)((addr >> 24) & 0xff);
			bytecode[offset + 1] = (uint8_t)((addr >> 16) & 0xff);
			bytecode[offset + 2] = (uint8_t)((addr >> 8) & 0xff);
			bytecode[offset + 3] = (uint8_t)(addr & 0xff);
			break;
		case LOC_BLOCK_CONTINUE:
			offset = loc_tbl[i].offset + prefix;
			addr = loc_tbl[i].block->cont_addr + prefix;
			bytecode[offset] = (uint8_t)((addr >> 24) & 0xff);
			bytecode[offset + 1] = (uint8_t)((addr >> 16) & 0xff);
			bytecode[offset + 2] = (uint8_t)((addr >> 8) & 0xff);
			bytecode[offset + 3] = (uint8_t)(addr & 0xff);
			break;
		case LOC_ABSOLUTE:
			offset = loc_tbl[i].offset + prefix;
			addr = loc_tbl[i].addr + prefix;
			bytecode[offset] = (uint8_t)((addr >> 24) & 0xff);
			bytecode[offset + 1] = (uint8_t)((addr >> 16) & 0xff);
			bytecode[offset + 2] = (uint8_t)((addr >> 8) & 0xff);
			bytecode[offset + 3] = (uint8_t)(addr & 0xff);
			break;
		default:
			assert(NEVER_COME_HERE);
			break;
		}
	}
}

/* Formats and stores a fatal LIR lowering error message. */
static void
lir_fatal(
	const char *msg,
	...)
{
	va_list ap;

	va_start(ap, msg);
	vsnprintf(lir_error_message,
		  sizeof(lir_error_message),
		  msg,
		  ap);
	va_end(ap);
}

/* Reports that the function being built needs more slots than a frame has. */
static void
lir_too_many_slots(void)
{
	lir_fatal("%s(): %s", lir_func_name, N_TR("Too many local variables."));
}

/* Stores the out-of-memory error message in the LIR error buffer. */
static void
lir_out_of_memory(void)
{
	snprintf(lir_error_message,
		 sizeof(lir_error_message),
		 "%s",
		 N_TR("LIR: Out of memory error."));
}

/* Releases an LIR function without changing diagnostic state. */
static void
lir_free_func_body(
	struct lir_func *func)
{
	uint32_t i;

	if (func == NULL)
		return;

	noct_free(func->func_name);

	/* Releases every possibly constructed parameter name. */
	for (i = 0; i < LIR_PARAM_SIZE; i++)
		noct_free(func->param_name[i]);

	noct_free(func->file_name);
	noct_free(func->bytecode);

#if defined(NOCT_USE_OPTIMIZER)
	fast_info_free(func->fast_info);
#endif

	noct_free(func);
}

/*
 * Type Optimizer
 */
#if defined(NOCT_USE_OPTIMIZER)

/* Emits OP_MATERIALIZE_TYPE when a slot carries a proven primitive type. */
static bool
lir_put_materialize_type(
	int tmpvar,
	int type)
{
	bool ok;

	if (lir_optimize_level < 1)
		return true;

	/* Only primitive numeric slots need tag materialization. */
	if (type != NOCT_VALUE_INT &&
	    type != NOCT_VALUE_LONG &&
	    type != NOCT_VALUE_FLOAT &&
	    type != NOCT_VALUE_DOUBLE)
		return true;

	/* Writes the materialize-type instruction and operands. */
	ok = lir_put_opcode(OP_MATERIALIZE_TYPE);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm8((uint8_t)type);
	if (!ok)
		return false;

	materialize_emit_count++;

	/* Succeeded: emitted type materialization. */
	return true;
}

/*
 * Prepends OP_TMPVAR_TYPE metadata before the lowered bytecode body.
 *
 * OP_TMPVAR_TYPE is metadata and therefore may be prepended after the body
 * has established the complete slot-type meet.  Relocation offsets and
 * targets are adjusted by patch_block_address(prefix).
 */
static bool
lir_prepend_tmpvar_types(
	uint32_t *prefix)
{
	uint32_t i;
	uint32_t count;
	uint32_t p;
	uint8_t type_byte;

	/* Counts how many frame slots require a type-metadata prefix entry. */
	count = 0;
	for (i = 0; i < tmpvar_count; i++) {
		if (tmpvar_type_state[i] == LIR_TMP_TYPE_FIXED ||
		    i >= tmpvar_local_count)
			count++;
	}

	*prefix = count * 4;
	if (*prefix == 0)
		return true;

	if (bytecode_top > BYTECODE_BUF_SIZE - *prefix) {
		lir_fatal(N_TR("Bytecode is too large."));
		return false;
	}

	/* Shifts the lowered body forward to make room for the prefix. */
	memmove(bytecode + *prefix, bytecode, bytecode_top);
	bytecode_top += *prefix;

	/* Writes one 4-byte OP_TMPVAR_TYPE record per selected slot. */
	p = 0;
	for (i = 0; i < tmpvar_count; i++) {
		if (tmpvar_type_state[i] != LIR_TMP_TYPE_FIXED &&
		    i < tmpvar_local_count)
			continue;

		if (tmpvar_type_state[i] == LIR_TMP_TYPE_FIXED)
			type_byte = (uint8_t)tmpvar_fixed_type[i];
		else
			type_byte = TMPVAR_TYPE_DYNAMIC;

		if (i >= tmpvar_local_count)
			type_byte |= TMPVAR_TYPE_COMPILER_TEMP;

		bytecode[p++] = OP_TMPVAR_TYPE;
		bytecode[p++] = (uint8_t)(i >> 8);
		bytecode[p++] = (uint8_t)i;
		bytecode[p++] = type_byte;
	}

	assert(p == *prefix);

	/* Succeeded: prepended slot-type metadata. */
	return true;
}

/* Lowers an ABCE unary expression (PBASE or PLEN). */
static bool
lir_visit_abce_unary_expr(
	int dst_tmpvar,
	struct hir_expr *expr,
	struct hir_block *block)
{
	int opr_tmpvar;
	int opcode;
	uint8_t base_id;
	bool ok;

	assert(expr != NULL);

	/* Evaluates the packed-object operand into a scratch slot. */
	ok = lir_increment_tmpvar(&opr_tmpvar);
	if (!ok)
		return false;

	ok = lir_visit_expr(opr_tmpvar, expr->val.unary.expr, block);
	if (!ok)
		return false;

	/* Emits OP_PBASE or OP_PLEN and its operands. */
	opcode = (expr->type == HIR_EXPR_PBASE) ? OP_PBASE : OP_PLEN;
	ok = lir_put_opcode((uint8_t)opcode);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)opr_tmpvar);
	if (!ok)
		return false;

	if (opcode == OP_PBASE) {
		if (pbase_hint_next < 2) {
			base_id = pbase_hint_next;
			pbase_hint_next++;
		} else {
			base_id = 0xff;
		}

		ok = lir_put_imm8(base_id);
		if (!ok)
			return false;
	}

	lir_decrement_tmpvar(opr_tmpvar);

	/* Succeeded: lowered the ABCE unary expression. */
	return true;
}

/* Lowers an ABCE type-test expression (PCHECK or TYPEIS). */
static bool
lir_visit_abce_typetest_expr(
	int dst_tmpvar,
	struct hir_expr *expr,
	struct hir_block *block)
{
	int opr_tmpvar;
	int opcode;
	int imm;
	int proven_type;
	bool ok;

	assert(expr != NULL);
	assert(expr->val.binary.expr[1]->type == HIR_EXPR_TERM);
	assert(expr->val.binary.expr[1]->val.term.term->type == HIR_TERM_INT);

	/* Evaluates the tested value expression into a scratch slot. */
	ok = lir_increment_tmpvar(&opr_tmpvar);
	if (!ok)
		return false;

	ok = lir_visit_expr(opr_tmpvar, expr->val.binary.expr[0], block);
	if (!ok)
		return false;

	proven_type = lir_expr_proven_type(expr->val.binary.expr[0], block);
	ok = lir_put_materialize_type(opr_tmpvar, proven_type);
	if (!ok)
		return false;

	/* Emits OP_PCHECK or OP_TYPEIS with the constant type immediate. */
	imm = expr->val.binary.expr[1]->val.term.term->val.i;
	opcode = (expr->type == HIR_EXPR_PCHECK) ? OP_PCHECK : OP_TYPEIS;
	ok = lir_put_opcode((uint8_t)opcode);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)dst_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)opr_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm8((uint8_t)imm);
	if (!ok)
		return false;

	lir_decrement_tmpvar(opr_tmpvar);

	/* Succeeded: lowered the ABCE type-test expression. */
	return true;
}

/* Promotes two proven numeric types according to Noct arithmetic widening. */
static int
lir_promote_numeric_type(
	int a,
	int b)
{
	/* Rejects non-numeric or unknown operands. */
	if ((a != TYPED_INT &&
	     a != TYPED_LONG &&
	     a != TYPED_FLOAT &&
	     a != TYPED_DOUBLE) ||
	    (b != TYPED_INT &&
	     b != TYPED_LONG &&
	     b != TYPED_FLOAT &&
	     b != TYPED_DOUBLE))
		return TYPED_UNKNOWN;

	/* Widens to the widest numeric type present. */
	if (a == TYPED_DOUBLE || b == TYPED_DOUBLE)
		return TYPED_DOUBLE;
	if (a == TYPED_FLOAT || b == TYPED_FLOAT)
		return TYPED_FLOAT;
	if (a == TYPED_LONG || b == TYPED_LONG)
		return TYPED_LONG;
	if (a == TYPED_INT && b == TYPED_INT)
		return TYPED_INT;

	/* Reports an unknown promoted type. */
	return TYPED_UNKNOWN;
}

/* Returns the proven runtime tag for a symbol reference, or TYPED_UNKNOWN. */
static int
lir_symbol_proven_type(
	const char *symbol,
	struct hir_block *block)
{
	struct hir_block *func;
	struct hir_block *b;
	struct hir_local *local;
	bool in_region;

	/*
	 * Stage A: an enclosing ABCE fast loop proves int for every
	 * local/param read under it (globals cannot appear there, but
	 * the local-list check below keeps this safe regardless).
	 */
	in_region = false;
	b = block;
	while (b != NULL && b->type != HIR_BLOCK_FUNC) {
		if (b->type == HIR_BLOCK_FOR && b->val.for_.typed_int_region)
			in_region = true;

		b = b->parent;
	}

	if (b == NULL)
		return TYPED_UNKNOWN;

	func = b;

	/* Globals prove nothing. */
	local = func->val.func.local;
	while (local != NULL) {
		if (strcmp(local->symbol, symbol) == 0)
			break;

		local = local->next;
	}

	if (local == NULL)
		return TYPED_UNKNOWN;
	if (in_region)
		return TYPED_INT;

	/*
	 * Stage B lattice proof (rule 5b), computed by
	 * hir_opt_typed_func().  This subsumes the plain "annotated
	 * parameter" rule 5a: the lattice seeds parameters from their
	 * (CHECKTYPE-backed) annotations and then meets every body
	 * assignment in, so a reassigned parameter correctly loses
	 * its proof -- consulting the annotation directly here would
	 * be unsound (found in review: "func f(a: int) { a = 1.5;
	 * ... }" changes a's runtime tag after the entry check).
	 * Without the optimizer, proven_type stays -1 and no typed op
	 * is ever emitted.
	 */
	if (local->proven_type == NOCT_VALUE_INT)
		return TYPED_INT;
	if (local->proven_type == NOCT_VALUE_LONG)
		return TYPED_LONG;
	if (local->proven_type == NOCT_VALUE_FLOAT)
		return TYPED_FLOAT;
	if (local->proven_type == NOCT_VALUE_DOUBLE)
		return TYPED_DOUBLE;

	/* Reports that the symbol has no proven primitive tag. */
	return TYPED_UNKNOWN;
}

/* Returns the proven runtime tag of an HIR expression, or TYPED_UNKNOWN. */
static int
lir_expr_proven_type(
	struct hir_expr *expr,
	struct hir_block *block)
{
	int a;
	int b;
	int intrinsic;

	/* Classifies the expression's proven runtime tag by node kind. */
	switch (expr->type) {
	case HIR_EXPR_TERM:
		switch (expr->val.term.term->type) {
		case HIR_TERM_INT:
			return TYPED_INT;
		case HIR_TERM_LONG:
			return NOCT_VALUE_LONG;
		case HIR_TERM_FLOAT:
			return TYPED_FLOAT;
		case HIR_TERM_DOUBLE:
			return NOCT_VALUE_DOUBLE;
		case HIR_TERM_STRING:
			return NOCT_VALUE_STRING;
		case HIR_TERM_EMPTY_ARRAY:
			return NOCT_VALUE_ARRAY;
		case HIR_TERM_EMPTY_DICT:
			return NOCT_VALUE_DICT;
		case HIR_TERM_SYMBOL:
			return lir_symbol_proven_type(expr->val.term.term->val.symbol, block);
		default:
			return TYPED_UNKNOWN;
		}
	case HIR_EXPR_PAR:
		return lir_expr_proven_type(expr->val.unary.expr, block);
	case HIR_EXPR_NEG:
		return lir_expr_proven_type(expr->val.unary.expr, block);
	case HIR_EXPR_NOT:
		a = lir_expr_proven_type(expr->val.unary.expr, block);
		if (a == TYPED_UNKNOWN)
			return TYPED_UNKNOWN;

		return TYPED_INT;
	case HIR_EXPR_CAPTURE:
		return lir_expr_proven_type(expr->val.capture.expr, block);
	case HIR_EXPR_PLUS:
	case HIR_EXPR_MINUS:
	case HIR_EXPR_MUL:
	case HIR_EXPR_DIV:
		a = lir_expr_proven_type(expr->val.binary.expr[0], block);
		b = lir_expr_proven_type(expr->val.binary.expr[1], block);
		return lir_promote_numeric_type(a, b);
	case HIR_EXPR_MOD:
	case HIR_EXPR_AND:
	case HIR_EXPR_OR:
	case HIR_EXPR_XOR:
	case HIR_EXPR_SHL:
	case HIR_EXPR_SHR:
		a = lir_expr_proven_type(expr->val.binary.expr[0], block);
		b = lir_expr_proven_type(expr->val.binary.expr[1], block);
		if ((a == TYPED_INT || a == TYPED_LONG) &&
		    (b == TYPED_INT || b == TYPED_LONG)) {
			if (a == TYPED_LONG || b == TYPED_LONG)
				return TYPED_LONG;

			return TYPED_INT;
		}

		return TYPED_UNKNOWN;
	case HIR_EXPR_LT:
	case HIR_EXPR_LTE:
	case HIR_EXPR_GT:
	case HIR_EXPR_GTE:
	case HIR_EXPR_EQ:
	case HIR_EXPR_NEQ:
		/*
		 * Comparisons yield an int 0/1 when they yield at all;
		 * conservatively require proven operands (rule 3).
		 */
		a = lir_expr_proven_type(expr->val.binary.expr[0], block);
		b = lir_expr_proven_type(expr->val.binary.expr[1], block);
		if (a != TYPED_UNKNOWN && b != TYPED_UNKNOWN)
			return TYPED_INT;

		return TYPED_UNKNOWN;
	case HIR_EXPR_PLOAD8U:
	case HIR_EXPR_PLOAD8S:
	case HIR_EXPR_PLOAD16U:
	case HIR_EXPR_PLOAD16S:
	case HIR_EXPR_PLOAD32:
	case HIR_EXPR_PLEN:
	case HIR_EXPR_PCHECK:
	case HIR_EXPR_TYPEIS:
		return TYPED_INT;
	case HIR_EXPR_PLOADF32:
		return TYPED_FLOAT;
	case HIR_EXPR_PLOAD64:
	case HIR_EXPR_PBASE:
		return TYPED_LONG;
	case HIR_EXPR_CALL:
		intrinsic = hir_get_intrinsic_call(expr);
		switch (intrinsic) {
		case HIR_INTRINSIC_INT_FROM:
			return TYPED_INT;
		case HIR_INTRINSIC_FLOAT_FROM:
			return TYPED_FLOAT;
		default:
			return TYPED_UNKNOWN;
		}
	case HIR_EXPR_ARRAY:
		return NOCT_VALUE_ARRAY;
	case HIR_EXPR_DICT:
		return NOCT_VALUE_DICT;
	default:
		return TYPED_UNKNOWN;
	}
}

/*
 * Selects a typed opcode for a binary expression, or returns -1 for generic.
 * Never called for SHL/SHR (handled inline in lir_visit_binary_expr).
 */
static int
lir_typed_binary_opcode(
	struct hir_expr *expr,
	struct hir_block *block)
{
	int a;
	int b;
	struct hir_expr *rhs;

	if (lir_optimize_level < 1 || typed_disabled)
		return -1;

	/* Filters to operators that have typed bytecode forms. */
	switch (expr->type) {
	case HIR_EXPR_PLUS:
	case HIR_EXPR_MINUS:
	case HIR_EXPR_MUL:
	case HIR_EXPR_DIV:
	case HIR_EXPR_MOD:
	case HIR_EXPR_AND:
	case HIR_EXPR_OR:
	case HIR_EXPR_XOR:
	case HIR_EXPR_LT:
	case HIR_EXPR_LTE:
	case HIR_EXPR_GT:
	case HIR_EXPR_GTE:
		break;
	default:
		return -1;
	}

	/* Queries proven operand types before selecting an opcode. */
	a = lir_expr_proven_type(expr->val.binary.expr[0], block);
	b = lir_expr_proven_type(expr->val.binary.expr[1], block);

	if (a == TYPED_INT && b == TYPED_INT) {
		/* Selects the proven-int binary opcode. */
		switch (expr->type) {
		case HIR_EXPR_PLUS:
			return OP_IADD;
		case HIR_EXPR_MINUS:
			return OP_ISUB;
		case HIR_EXPR_MUL:
			return OP_IMUL;
		case HIR_EXPR_DIV:
		case HIR_EXPR_MOD:
			/*
			 * Keep statically error-free literal divisions on the
			 * unchecked fast path.  All other proven-int divisions
			 * use the checked typed op rather than generic dispatch.
			 */
			rhs = expr->val.binary.expr[1];
			if (rhs->type == HIR_EXPR_TERM &&
			    rhs->val.term.term->type == HIR_TERM_INT &&
			    rhs->val.term.term->val.i != 0 &&
			    rhs->val.term.term->val.i != -1)
				return expr->type == HIR_EXPR_DIV ? OP_IDIV : OP_IMOD;

			return expr->type == HIR_EXPR_DIV ? OP_IDIV_CHECKED : OP_IMOD_CHECKED;
		case HIR_EXPR_AND:
			return OP_IAND;
		case HIR_EXPR_OR:
			return OP_IOR;
		case HIR_EXPR_XOR:
			return OP_IXOR;
		case HIR_EXPR_LT:
			return OP_ILT;
		case HIR_EXPR_LTE:
			return OP_ILTE;
		case HIR_EXPR_GT:
			return OP_IGT;
		case HIR_EXPR_GTE:
			return OP_IGTE;
		default:
			return -1;
		}
	}

	if (a == TYPED_FLOAT && b == TYPED_FLOAT) {
		/* Selects the proven-float binary opcode. */
		switch (expr->type) {
		case HIR_EXPR_PLUS:
			return OP_FADD;
		case HIR_EXPR_MINUS:
			return OP_FSUB;
		case HIR_EXPR_MUL:
			return OP_FMUL;
		case HIR_EXPR_DIV:
			return OP_FDIV;
		case HIR_EXPR_LT:
			return OP_FLT;
		case HIR_EXPR_LTE:
			return OP_FLTE;
		case HIR_EXPR_GT:
			return OP_FGT;
		case HIR_EXPR_GTE:
			return OP_FGTE;
		default:
			return -1;
		}
	}

	/* Falls back to generic dispatch when operands are not matching int/float. */
	return -1;
}

/* Emits a runtime return-type check on slot 0 when required. */
static bool
lir_emit_return_check(
	struct hir_block *block)
{
	struct hir_block *func;
	int code;
	bool ok;

	func = lir_root_func(block);
	assert(func != NULL);

	/* Skips return checks when optimization is below -O2 and not __fast. */
	if (lir_optimize_level < 2 && !func->val.func.is_fast)
		return true;
	if (func->val.func.return_type < 0)
		return true;

	/* Encodes and emits OP_CHECKTYPE for return slot 0. */
	code = lir_typecheck_code(func->val.func.return_type,
				  func->val.func.return_packed_type,
				  false,
				  true,
				  false);

	ok = lir_put_opcode(OP_CHECKTYPE);
	if (!ok)
		return false;

	ok = lir_put_tmpvar(0);
	if (!ok)
		return false;

	ok = lir_put_imm8((uint8_t)code);
	if (!ok)
		return false;

	/* Succeeded: emitted the return type check. */
	return true;
}
#endif

/*
 * SIMD Optimizer
 */
#ifdef NOCT_USE_OPTIMIZER

/* Looks up the proven type of a local symbol in the enclosing function. */
static int
lir_vfor_local_type(
	struct vfor_plan *plan,
	const char *sym)
{
	struct hir_block *b;
	struct hir_local *local;

	/* Walks up to the enclosing function block. */
	b = plan->loop;
	while (b->parent != NULL)
		b = b->parent;

	/* Refuses blocks without a function local table. */
	if (b->type != HIR_BLOCK_FUNC)
		return -1;

	/* Searches the function's local list for a matching symbol. */
	local = b->val.func.local;
	while (local != NULL) {
		if (strcmp(local->symbol, sym) == 0)
			return local->proven_type;

		local = local->next;
	}

	/* Reports an unknown symbol. */
	return -1;
}

/* Infers the Noct value type produced by a vector expression. */
static int
lir_vfor_expr_type(
	struct vfor_plan *plan,
	struct hir_expr *e)
{
	int a;
	int b;
	int i;
	int intrinsic;

	/* Strips redundant grouping parentheses before inspecting the node. */
	e = lir_vfor_strip_par(e);

	/* Classifies the expression type by its HIR operator. */
	switch (e->type) {
	case HIR_EXPR_TERM:
		if (e->val.term.term->type == HIR_TERM_INT)
			return NOCT_VALUE_INT;
		if (e->val.term.term->type == HIR_TERM_FLOAT)
			return NOCT_VALUE_FLOAT;

		if (e->val.term.term->type == HIR_TERM_SYMBOL) {
			/* Checks planned invariant locals first. */
			for (i = 0; i < plan->inv_count; i++) {
				if (strcmp(plan->inv[i], e->val.term.term->val.symbol) == 0)
					return plan->inv_type[i];
			}

			/* Checks planned body temporaries next. */
			for (i = 0; i < plan->temp_count; i++) {
				if (strcmp(plan->temp[i], e->val.term.term->val.symbol) == 0)
					return plan->temp_type[i];
			}

			/* Falls back to the enclosing function's local table. */
			return lir_vfor_local_type(plan, e->val.term.term->val.symbol);
		}

		return -1;
	case HIR_EXPR_PLOAD32:
	case HIR_EXPR_PGATHER32:
		return NOCT_VALUE_INT;
	case HIR_EXPR_PLOADF32:
		return NOCT_VALUE_FLOAT;
	case HIR_EXPR_VINDUCTF32:
		return NOCT_VALUE_FLOAT;
	case HIR_EXPR_CALL:
		intrinsic = hir_get_intrinsic_call(e);
		if (intrinsic == HIR_INTRINSIC_INT_FROM)
			return NOCT_VALUE_INT;

		return NOCT_VALUE_FLOAT;
	case HIR_EXPR_SELECT:
		return lir_vfor_expr_type(plan, e->val.select.if_true);
	case HIR_EXPR_PLUS:
	case HIR_EXPR_MINUS:
	case HIR_EXPR_MUL:
	case HIR_EXPR_DIV:
		a = lir_vfor_expr_type(plan, e->val.binary.expr[0]);
		b = lir_vfor_expr_type(plan, e->val.binary.expr[1]);
		if (a == NOCT_VALUE_FLOAT || b == NOCT_VALUE_FLOAT)
			return NOCT_VALUE_FLOAT;

		return NOCT_VALUE_INT;
	default:
		return NOCT_VALUE_INT;
	}
}

/* Strips outer HIR_EXPR_PAR wrappers from an expression. */
static struct hir_expr *
lir_vfor_strip_par(
	struct hir_expr *e)
{
	/* Advances through consecutive parenthesis nodes. */
	while (e->type == HIR_EXPR_PAR)
		e = e->val.unary.expr;

	/* Returns the underlying expression. */
	return e;
}

/* Checks structural equality for the pure vector-expression grammar. */
static bool
lir_vfor_expr_equal(
	struct hir_expr *a,
	struct hir_expr *b)
{
	bool eq;

	/* Strips grouping parentheses from both operands. */
	a = lir_vfor_strip_par(a);
	b = lir_vfor_strip_par(b);

	/* Rejects nodes with different operators. */
	if (a->type != b->type)
		return false;

	/* Compares operands according to the node kind. */
	switch (a->type) {
	case HIR_EXPR_TERM:
		if (a->val.term.term->type != b->val.term.term->type)
			return false;

		/* Compares terminal values by term kind. */
		switch (a->val.term.term->type) {
		case HIR_TERM_INT:
			if (a->val.term.term->val.i == b->val.term.term->val.i)
				return true;

			return false;
		case HIR_TERM_FLOAT:
			if (memcmp(&a->val.term.term->val.f,
				   &b->val.term.term->val.f,
				   sizeof(float)) == 0)
				return true;

			return false;
		case HIR_TERM_SYMBOL:
			if (strcmp(a->val.term.term->val.symbol,
				   b->val.term.term->val.symbol) == 0)
				return true;

			return false;
		default:
			break;
		}

		return false;
	case HIR_EXPR_CALL:
		if (hir_get_intrinsic_call(a) != hir_get_intrinsic_call(b))
			return false;
		if (a->val.call.arg_count != 1 || b->val.call.arg_count != 1)
			return false;

		eq = lir_vfor_expr_equal(a->val.call.arg[0], b->val.call.arg[0]);
		if (!eq)
			return false;

		return true;
	case HIR_EXPR_SELECT:
		eq = lir_vfor_expr_equal(a->val.select.cond, b->val.select.cond);
		if (!eq)
			return false;

		eq = lir_vfor_expr_equal(a->val.select.if_true, b->val.select.if_true);
		if (!eq)
			return false;

		eq = lir_vfor_expr_equal(a->val.select.if_false, b->val.select.if_false);
		if (!eq)
			return false;

		return true;
	case HIR_EXPR_PGATHER32:
		eq = lir_vfor_expr_equal(a->val.gather.base, b->val.gather.base);
		if (!eq)
			return false;

		eq = lir_vfor_expr_equal(a->val.gather.length, b->val.gather.length);
		if (!eq)
			return false;

		eq = lir_vfor_expr_equal(a->val.gather.index, b->val.gather.index);
		if (!eq)
			return false;

		return true;
	case HIR_EXPR_PLOAD32:
	case HIR_EXPR_PLOADF32:
	case HIR_EXPR_LT:
	case HIR_EXPR_LTE:
	case HIR_EXPR_GT:
	case HIR_EXPR_GTE:
	case HIR_EXPR_EQ:
	case HIR_EXPR_NEQ:
	case HIR_EXPR_PLUS:
	case HIR_EXPR_MINUS:
	case HIR_EXPR_MUL:
	case HIR_EXPR_DIV:
	case HIR_EXPR_AND:
	case HIR_EXPR_OR:
	case HIR_EXPR_XOR:
	case HIR_EXPR_SHL:
	case HIR_EXPR_SHR:
		eq = lir_vfor_expr_equal(a->val.binary.expr[0], b->val.binary.expr[0]);
		if (!eq)
			return false;

		eq = lir_vfor_expr_equal(a->val.binary.expr[1], b->val.binary.expr[1]);
		if (!eq)
			return false;

		return true;
	default:
		return false;
	}
}

/* Counts AST nodes in a vector expression for cache ranking. */
static int
lir_vfor_expr_size(
	struct hir_expr *e)
{
	int size;

	/* Strips grouping parentheses before counting nodes. */
	e = lir_vfor_strip_par(e);

	/* Sums subtree sizes by expression kind. */
	switch (e->type) {
	case HIR_EXPR_TERM:
		return 1;
	case HIR_EXPR_CALL:
		size = lir_vfor_expr_size(e->val.call.arg[0]);
		return 1 + size;
	case HIR_EXPR_SELECT:
		size = 1 + lir_vfor_expr_size(e->val.select.cond);
		size += lir_vfor_expr_size(e->val.select.if_true);
		size += lir_vfor_expr_size(e->val.select.if_false);
		return size;
	case HIR_EXPR_PGATHER32:
		size = lir_vfor_expr_size(e->val.gather.index);
		return 1 + size;
	case HIR_EXPR_VINDUCTF32:
		return 1;
	default:
		size = 1 + lir_vfor_expr_size(e->val.binary.expr[0]);
		size += lir_vfor_expr_size(e->val.binary.expr[1]);
		return size;
	}
}

/* Determines whether an expression is eligible for loop-header caching. */
static bool
lir_vfor_cache_eligible(
	struct vfor_plan *plan,
	struct hir_expr *e)
{
	int intrinsic;
	int expr_type;

	/* Strips grouping parentheses before checking eligibility. */
	e = lir_vfor_strip_par(e);

	/* Packed loads are always eligible for caching. */
	if (e->type == HIR_EXPR_PLOAD32 || e->type == HIR_EXPR_PLOADF32)
		return true;

	/* Float/int conversion intrinsics are eligible for caching. */
	if (e->type == HIR_EXPR_CALL) {
		intrinsic = hir_get_intrinsic_call(e);
		if (intrinsic == HIR_INTRINSIC_INT_FROM ||
		    intrinsic == HIR_INTRINSIC_FLOAT_FROM)
			return true;

		return false;
	}

	/* Only float arithmetic expressions qualify among remaining ops. */
	if (e->type != HIR_EXPR_PLUS &&
	    e->type != HIR_EXPR_MINUS &&
	    e->type != HIR_EXPR_MUL &&
	    e->type != HIR_EXPR_DIV)
		return false;

	expr_type = lir_vfor_expr_type(plan, e);
	if (expr_type == NOCT_VALUE_FLOAT)
		return true;

	return false;
}

/* Checks whether a candidate cache expression reads any body-local temp. */
static bool
lir_vfor_cache_reads_body_temp(
	struct vfor_plan *plan,
	struct hir_expr *e)
{
	int i;
	bool reads;

	/*
	 * Caches are materialized at the loop header, before body-local
	 * assignments.  Hoisting any expression that reads such a home is
	 * invalid, not only the visibly stateful induction case.
	 */
	for (i = 0; i < plan->temp_count; i++) {
		reads = lir_vfor_expr_reads(e, plan->temp[i]);
		if (reads)
			return true;
	}

	/* Reports that no body-local temp is referenced. */
	return false;
}

/* Collects repeated cacheable subexpressions from an expression tree. */
static void
lir_vfor_cache_collect(
	struct vfor_plan *plan,
	struct hir_expr *e)
{
	int i;
	bool eligible;
	bool eq;

	/* Strips grouping parentheses before inspecting the node. */
	e = lir_vfor_strip_par(e);

	/* Records eligible nodes in the candidate table. */
	eligible = lir_vfor_cache_eligible(plan, e);
	if (eligible) {
		for (i = 0; i < plan->cache_candidate_count; i++) {
			eq = lir_vfor_expr_equal(plan->cache_candidate[i].expr, e);
			if (eq) {
				plan->cache_candidate[i].count++;
				break;
			}
		}

		/* Adds a newly seen candidate when table space remains. */
		if (i == plan->cache_candidate_count && i < VFOR_CACHE_CANDIDATE_MAX) {
			plan->cache_candidate[i].expr = e;
			plan->cache_candidate[i].count = 1;
			plan->cache_candidate[i].size = lir_vfor_expr_size(e);
			plan->cache_candidate_count++;
		}
	}

	/* Recurses into child subexpressions. */
	switch (e->type) {
	case HIR_EXPR_TERM:
		break;
	case HIR_EXPR_CALL:
		lir_vfor_cache_collect(plan, e->val.call.arg[0]);
		break;
	case HIR_EXPR_SELECT:
		lir_vfor_cache_collect(plan, e->val.select.cond);
		lir_vfor_cache_collect(plan, e->val.select.if_true);
		lir_vfor_cache_collect(plan, e->val.select.if_false);
		break;
	case HIR_EXPR_PGATHER32:
		lir_vfor_cache_collect(plan, e->val.gather.index);
		break;
	case HIR_EXPR_VINDUCTF32:
		break;
	default:
		lir_vfor_cache_collect(plan, e->val.binary.expr[0]);
		lir_vfor_cache_collect(plan, e->val.binary.expr[1]);
		break;
	}
}

/*
 * Counts occurrences of needle in the same pure-expression walk used by
 * cache collection.  Once a selected parent is materialized, all but one of
 * its repeated evaluations disappear; this lets cache ranking charge that
 * saving to nested candidates instead of selecting both parent and child.
 */
static int
lir_vfor_expr_occurrences(
	struct hir_expr *haystack,
	struct hir_expr *needle)
{
	bool eq;
	int count;

	/* Strips grouping parentheses from both trees. */
	haystack = lir_vfor_strip_par(haystack);
	needle = lir_vfor_strip_par(needle);

	/* Stops at an exact match so nested copies are not double-counted. */
	eq = lir_vfor_expr_equal(haystack, needle);
	if (eq)
		return 1;

	/* Sums occurrences across child subexpressions. */
	switch (haystack->type) {
	case HIR_EXPR_TERM:
	case HIR_EXPR_VINDUCTF32:
		return 0;
	case HIR_EXPR_CALL:
		return lir_vfor_expr_occurrences(haystack->val.call.arg[0], needle);
	case HIR_EXPR_SELECT:
		count = lir_vfor_expr_occurrences(haystack->val.select.cond, needle);
		count += lir_vfor_expr_occurrences(haystack->val.select.if_true, needle);
		count += lir_vfor_expr_occurrences(haystack->val.select.if_false, needle);
		return count;
	case HIR_EXPR_PGATHER32:
		return lir_vfor_expr_occurrences(haystack->val.gather.index, needle);
	default:
		count = lir_vfor_expr_occurrences(haystack->val.binary.expr[0], needle);
		count += lir_vfor_expr_occurrences(haystack->val.binary.expr[1], needle);
		return count;
	}
}

/* Returns the vreg of an already-emitted cached subexpression, or -1. */
static int
lir_vfor_cached_reg(
	struct vfor_plan *plan,
	struct hir_expr *e)
{
	int i;
	bool eq;

	/* Searches emitted cache entries for a structural match. */
	for (i = 0; i < plan->cache_count; i++) {
		if (!plan->cache[i].emitted)
			continue;

		eq = lir_vfor_expr_equal(plan->cache[i].expr, e);
		if (eq)
			return plan->cache[i].reg;
	}

	/* Reports that no emitted cache holds this expression. */
	return -1;
}

/* Validates a logical vector register index against the architectural limit. */
static int
lir_vfor_physical_reg(
	struct vfor_plan *plan,
	int reg)
{
	UNUSED_PARAMETER(plan);

	/* Accepts indices inside the 16-register vector file. */
	if (reg >= 0 && reg < VFOR_VREG_MAX)
		return reg;

	/* Rejects out-of-range register indices. */
	return -1;
}

/* Maps a TERM to its home vreg (constant or local). */
static int
lir_vfor_term_vreg(
	struct vfor_plan *plan,
	struct hir_expr *e)
{
	struct hir_term *t;
	int i;
	uint32_t bits;
	int type;

	t = e->val.term.term;

	/* Looks up integer or float constants by raw bit pattern and type. */
	if (t->type == HIR_TERM_INT || t->type == HIR_TERM_FLOAT) {
		if (t->type == HIR_TERM_INT) {
			type = NOCT_VALUE_INT;
			bits = (uint32_t)t->val.i;
		} else {
			type = NOCT_VALUE_FLOAT;
			memcpy(&bits, &t->val.f, sizeof(bits));
		}

		for (i = 0; i < plan->const_count; i++) {
			if (plan->consts[i] == bits &&
			    plan->const_type[i] == type)
				return i;
		}

		return -1;
	}

	/* Looks up invariant and body-temporary locals by symbol name. */
	if (t->type == HIR_TERM_SYMBOL) {
		for (i = 0; i < plan->inv_count; i++) {
			if (strcmp(plan->inv[i], t->val.symbol) == 0)
				return plan->const_count + i;
		}

		for (i = 0; i < plan->temp_count; i++) {
			if (strcmp(plan->temp[i], t->val.symbol) == 0)
				return plan->const_count + plan->inv_count + i;
		}
	}

	/* Reports an unplanned terminal. */
	return -1;
}

/* Returns the resident home or cache vreg for an expression, or -1. */
static int
lir_vfor_value_vreg(
	struct vfor_plan *plan,
	struct hir_expr *e)
{
	/* Strips grouping parentheses before inspecting the node. */
	e = lir_vfor_strip_par(e);

	/* Resolves terminals directly to their home vreg. */
	if (e->type == HIR_EXPR_TERM)
		return lir_vfor_term_vreg(plan, e);

	/* Resolves non-term expressions only when already cached. */
	return lir_vfor_cached_reg(plan, e);
}

/*
 * Selects A*B+C for the O3-only fused operation.  For two products the
 * cheaper product to materialize as C is selected by the scratch model.
 */
static bool
lir_vfor_fma_parts(
	struct vfor_plan *plan,
	struct hir_expr *e,
	struct hir_expr **a,
	struct hir_expr **b,
	struct hir_expr **c)
{
	struct hir_expr *l;
	struct hir_expr *r;
	bool lm;
	bool rm;
	int expr_type;
	int l_type;
	int r_type;
	int l_need;
	int r_need;

	/* Strips grouping parentheses before inspecting the addition. */
	e = lir_vfor_strip_par(e);
	if (lir_optimize_level < 3 || e->type != HIR_EXPR_PLUS)
		return false;

	expr_type = lir_vfor_expr_type(plan, e);
	if (expr_type != NOCT_VALUE_FLOAT)
		return false;

	/* Checks whether either addend is a float multiplication. */
	l = lir_vfor_strip_par(e->val.binary.expr[0]);
	r = lir_vfor_strip_par(e->val.binary.expr[1]);
	lm = false;
	if (l->type == HIR_EXPR_MUL) {
		l_type = lir_vfor_expr_type(plan, l);
		if (l_type == NOCT_VALUE_FLOAT)
			lm = true;
	}

	rm = false;
	if (r->type == HIR_EXPR_MUL) {
		r_type = lir_vfor_expr_type(plan, r);
		if (r_type == NOCT_VALUE_FLOAT)
			rm = true;
	}

	/* Refuses additions without a float product operand. */
	if (!lm && !rm)
		return false;

	/* Picks the more expensive product as the fused multiplication. */
	if (lm && rm) {
		l_need = lir_vfor_scratch_need(plan, l);
		r_need = lir_vfor_scratch_need(plan, r);
		if (l_need < r_need) {
			*a = lir_vfor_strip_par(r->val.binary.expr[0]);
			*b = lir_vfor_strip_par(r->val.binary.expr[1]);
			*c = l;
		} else {
			*a = lir_vfor_strip_par(l->val.binary.expr[0]);
			*b = lir_vfor_strip_par(l->val.binary.expr[1]);
			*c = r;
		}
	} else if (lm) {
		*a = lir_vfor_strip_par(l->val.binary.expr[0]);
		*b = lir_vfor_strip_par(l->val.binary.expr[1]);
		*c = r;
	} else {
		*a = lir_vfor_strip_par(r->val.binary.expr[0]);
		*b = lir_vfor_strip_par(r->val.binary.expr[1]);
		*c = l;
	}

	/* Succeeded: returns the chosen fused multiply-add operands. */
	return true;
}

/* Computes scratch slots needed for simultaneously resident FMA factors. */
static int
lir_vfor_fma_factor_need(
	struct vfor_plan *plan,
	struct hir_expr *a,
	struct hir_expr *b)
{
	int an;
	int bn;
	int ab;
	int ba;
	int va;
	int vb;
	bool av;
	bool bv;

	/* Checks whether either factor already resides in a vreg. */
	va = lir_vfor_value_vreg(plan, a);
	vb = lir_vfor_value_vreg(plan, b);
	av = va >= 0;
	bv = vb >= 0;
	if (av && bv)
		return 0;

	/* Computes scratch depths when one or both factors must be built. */
	an = lir_vfor_scratch_need(plan, a);
	bn = lir_vfor_scratch_need(plan, b);
	if (av)
		return 1 + bn;
	if (bv)
		return 1 + an;

	/* Evaluates whichever factor ordering requires fewer peak slots. */
	if (1 + an > 2 + bn)
		ab = 1 + an;
	else
		ab = 2 + bn;

	if (1 + bn > 2 + an)
		ba = 1 + bn;
	else
		ba = 2 + an;

	if (ab < ba)
		return ab;

	return ba;
}

/*
 * Computes scratch vregs needed in addition to the destination.
 * Cached values and terms are already resident; this mirrors lir_vfor_expr().
 */
static int
lir_vfor_scratch_need(
	struct vfor_plan *plan,
	struct hir_expr *e)
{
	struct hir_expr *l;
	struct hir_expr *r;
	struct hir_expr *fa;
	struct hir_expr *fb;
	struct hir_expr *fc;
	int ln;
	int rn;
	int cn;
	int fn;
	int tn;
	int fn2;
	int need;
	int cached;
	int va;
	int vb;
	bool lv;
	bool rv;
	bool is_fma;

	/* Strips grouping parentheses and returns 0 for resident values. */
	e = lir_vfor_strip_par(e);
	if (e->type == HIR_EXPR_TERM)
		return 0;

	cached = lir_vfor_cached_reg(plan, e);
	if (cached >= 0)
		return 0;

	/* Accounts for fused multiply-add scratch demand at O3. */
	is_fma = lir_vfor_fma_parts(plan, e, &fa, &fb, &fc);
	if (is_fma) {
		cn = lir_vfor_scratch_need(plan, fc);
		fn = lir_vfor_fma_factor_need(plan, fa, fb);
		if (cn > fn)
			return cn;

		return fn;
	}

	/* Computes scratch need by operator shape. */
	switch (e->type) {
	case HIR_EXPR_PLOAD32:
	case HIR_EXPR_PLOADF32:
	case HIR_EXPR_VINDUCTF32:
		return 0;
	case HIR_EXPR_PGATHER32:
		return lir_vfor_scratch_need(plan, e->val.gather.index);
	case HIR_EXPR_CALL:
		return lir_vfor_scratch_need(plan, e->val.call.arg[0]);
	case HIR_EXPR_SELECT:
		cn = lir_vfor_scratch_need(plan, e->val.select.cond);
		tn = 1 + lir_vfor_scratch_need(plan, e->val.select.if_true);
		fn2 = 2 + lir_vfor_scratch_need(plan, e->val.select.if_false);
		if (cn > tn)
			need = cn;
		else
			need = tn;
		if (need > fn2)
			return need;

		return fn2;
	case HIR_EXPR_LT:
	case HIR_EXPR_LTE:
	case HIR_EXPR_GT:
	case HIR_EXPR_GTE:
	case HIR_EXPR_EQ:
	case HIR_EXPR_NEQ:
		ln = lir_vfor_scratch_need(plan, e->val.binary.expr[0]);
		rn = 1 + lir_vfor_scratch_need(plan, e->val.binary.expr[1]);
		if (ln > rn)
			return ln;

		return rn;
	case HIR_EXPR_SHL:
	case HIR_EXPR_SHR:
		return lir_vfor_scratch_need(plan, e->val.binary.expr[0]);
	default:
		break;
	}

	/* Computes scratch need for general binary arithmetic/bitwise ops. */
	l = lir_vfor_strip_par(e->val.binary.expr[0]);
	r = lir_vfor_strip_par(e->val.binary.expr[1]);
	va = lir_vfor_value_vreg(plan, l);
	vb = lir_vfor_value_vreg(plan, r);
	lv = va >= 0;
	rv = vb >= 0;
	ln = lir_vfor_scratch_need(plan, l);
	rn = lir_vfor_scratch_need(plan, r);
	if (lv && rv)
		return 0;
	if (!lv && rv)
		return ln;
	if (lv && !rv) {
		if (e->type != HIR_EXPR_MINUS && e->type != HIR_EXPR_DIV)
			return rn;

		return 1 + rn;
	}

	if (ln > 1 + rn)
		return ln;

	return 1 + rn;
}

/* Verifies that homes, caches, and expression scratch fit in 16 vregs. */
static bool
lir_vfor_plan_fits(
	struct vfor_plan *plan,
	struct hir_block *block,
	int home_count)
{
	struct hir_stmt *stmt;
	struct hir_expr *rhs;
	const char *sym;
	int i;
	int need;
	int peak;
	int mn;
	bool reads_self;

	/* Reserves homes and header caches before the expression stack. */
	plan->stack_base = home_count + plan->cache_count;
	if (plan->stack_base > VFOR_VREG_MAX)
		return false;

	peak = plan->stack_base;
	for (i = 0; i < plan->cache_count; i++) {
		plan->cache[i].reg = home_count + i;
		plan->cache[i].emitted = false;
	}

	/* A cache may consume only caches materialized before it. */
	for (i = 0; i < plan->cache_count; i++) {
		need = lir_vfor_scratch_need(plan, plan->cache[i].expr);
		if (need > 0 && plan->stack_base + need > VFOR_VREG_MAX)
			return false;
		if (plan->stack_base + need > peak)
			peak = plan->stack_base + need;

		plan->cache[i].emitted = true;
	}

	/* Checks peak stack usage across every statement in the loop body. */
	for (stmt = block->val.for_.inner->val.basic.stmt_list;
	     stmt != NULL;
	     stmt = stmt->next) {
		rhs = lir_vfor_strip_par(stmt->rhs);
		need = lir_vfor_scratch_need(plan, rhs);
		if (stmt->lhs->type == HIR_EXPR_TERM) {
			sym = stmt->lhs->val.term.term->val.symbol;
			reads_self = lir_vfor_expr_reads(stmt->rhs, sym);
			if (reads_self)
				need++;
			if (need > 0 && plan->stack_base + need > VFOR_VREG_MAX)
				return false;
			if (plan->stack_base + need > peak)
				peak = plan->stack_base + need;
		} else if (rhs->type != HIR_EXPR_TERM) {
			/* The store value itself occupies stack_base. */
			if (plan->stack_base + 1 + need > VFOR_VREG_MAX)
				return false;
			if (plan->stack_base + 1 + need > peak)
				peak = plan->stack_base + 1 + need;

			if (stmt->lhs->type == HIR_EXPR_PMASKSTORE32) {
				mn = lir_vfor_scratch_need(plan, stmt->lhs->val.mask_store.mask);
				/* Value lives in stack_base, mask in stack_base+1. */
				if (plan->stack_base + 2 + mn > VFOR_VREG_MAX)
					return false;
				if (plan->stack_base + 2 + mn > peak)
					peak = plan->stack_base + 2 + mn;
			}
		}
	}

	/* Resets emitted flags so the codegen pass starts clean. */
	for (i = 0; i < plan->cache_count; i++)
		plan->cache[i].emitted = false;

	if (peak > 0)
		plan->required_vregs = peak;
	else
		plan->required_vregs = 1;

	/* Succeeded: the plan fits within the vector register budget. */
	return true;
}

/* Collects constants, locals, and native tier requirements from an expr. */
static bool
lir_vfor_collect(
	struct vfor_plan *plan,
	struct hir_expr *e)
{
	int i;
	int type;
	uint32_t v;
	const char *sym;
	bool ok;

	/* Dispatches collection by expression node kind. */
	switch (e->type) {
	case HIR_EXPR_TERM:
		if (e->val.term.term->type == HIR_TERM_INT ||
		    e->val.term.term->type == HIR_TERM_FLOAT) {
			if (e->val.term.term->type == HIR_TERM_FLOAT) {
				type = NOCT_VALUE_FLOAT;
				memcpy(&v, &e->val.term.term->val.f, sizeof(v));
			} else {
				type = NOCT_VALUE_INT;
				v = (uint32_t)e->val.term.term->val.i;
			}

			for (i = 0; i < plan->const_count; i++) {
				if (plan->consts[i] == v &&
				    plan->const_type[i] == type)
					return true;
			}

			if (plan->const_count >= VFOR_MAX_CONSTS)
				return false;

			plan->consts[plan->const_count] = v;
			plan->const_type[plan->const_count] = (uint8_t)type;
			plan->const_count++;
			return true;
		}

		if (e->val.term.term->type == HIR_TERM_SYMBOL) {
			sym = e->val.term.term->val.symbol;
			for (i = 0; i < plan->temp_count; i++) {
				if (strcmp(plan->temp[i], sym) == 0)
					return true;
			}

			for (i = 0; i < plan->inv_count; i++) {
				if (strcmp(plan->inv[i], sym) == 0)
					return true;
			}

			if (plan->inv_count >= VFOR_MAX_LOCALS)
				return false;

			plan->inv[plan->inv_count] = sym;
			plan->inv_type[plan->inv_count] =
				(uint8_t)lir_vfor_local_type(plan, sym);
			plan->inv_count++;
			return true;
		}

		return false;
	case HIR_EXPR_PAR:
		return lir_vfor_collect(plan, e->val.unary.expr);
	case HIR_EXPR_CALL:
		if (e->val.call.arg_count != 1)
			return false;

		ok = lir_vfor_collect(plan, e->val.call.arg[0]);
		if (!ok)
			return false;

		return true;
	case HIR_EXPR_SELECT:
		ok = lir_vfor_collect(plan, e->val.select.cond);
		if (!ok)
			return false;

		ok = lir_vfor_collect(plan, e->val.select.if_true);
		if (!ok)
			return false;

		ok = lir_vfor_collect(plan, e->val.select.if_false);
		if (!ok)
			return false;

		return true;
	case HIR_EXPR_PLOAD32:
	case HIR_EXPR_PLOADF32:
		/* Base local + bare-counter index require no vreg operands. */
		return true;
	case HIR_EXPR_PGATHER32:
		/* Gather forces scalar fallback unless the backend supports it. */
		plan->force_scalar = true;
		plan->native_requirements |= VINDEX_REQUIRE_GATHER;
		return lir_vfor_collect(plan, e->val.gather.index);
	case HIR_EXPR_VINDUCTF32:
		/* State and step are scalar tmpvars encoded in the opcode. */
		plan->force_scalar = true;
		plan->native_requirements |= VINDEX_REQUIRE_INDUCT;
		return true;
	case HIR_EXPR_SHL:
	case HIR_EXPR_SHR:
		/* The shift count is an immediate, not a vector operand. */
		return lir_vfor_collect(plan, e->val.binary.expr[0]);
	default:
		ok = lir_vfor_collect(plan, e->val.binary.expr[0]);
		if (!ok)
			return false;

		ok = lir_vfor_collect(plan, e->val.binary.expr[1]);
		if (!ok)
			return false;

		return true;
	}
}

/* Emits one vector opcode with mixed u16/imm8 operands. */
static bool
lir_vfor_put3(
	int op,
	int a_is_imm8,
	int a,
	int b_is_imm8,
	int b,
	int c_is_imm8,
	int c,
	int c_present)
{
	bool ok;

	/* Writes the opcode byte. */
	ok = lir_put_opcode((uint8_t)op);
	if (!ok)
		return false;

	/* Writes operand A as imm8 or tmpvar. */
	if (a_is_imm8) {
		ok = lir_put_imm8((uint8_t)a);
		if (!ok)
			return false;
	} else {
		ok = lir_put_tmpvar((uint16_t)a);
		if (!ok)
			return false;
	}

	/* Writes operand B as imm8 or tmpvar. */
	if (b_is_imm8) {
		ok = lir_put_imm8((uint8_t)b);
		if (!ok)
			return false;
	} else {
		ok = lir_put_tmpvar((uint16_t)b);
		if (!ok)
			return false;
	}

	/* Stops early for two-operand vector instructions. */
	if (!c_present)
		return true;

	/* Writes operand C as imm8 or tmpvar. */
	if (c_is_imm8) {
		ok = lir_put_imm8((uint8_t)c);
		if (!ok)
			return false;
	} else {
		ok = lir_put_tmpvar((uint16_t)c);
		if (!ok)
			return false;
	}

	/* Succeeded: wrote the full instruction encoding. */
	return true;
}

/* Checks whether the expression reads the given symbol anywhere. */
static bool
lir_vfor_expr_reads(
	struct hir_expr *e,
	const char *sym)
{
	uint32_t i;
	bool reads;

	/* Walks the expression tree looking for symbol references. */
	switch (e->type) {
	case HIR_EXPR_TERM:
		if (e->val.term.term->type != HIR_TERM_SYMBOL)
			return false;
		if (strcmp(e->val.term.term->val.symbol, sym) == 0)
			return true;

		return false;
	case HIR_EXPR_PAR:
		return lir_vfor_expr_reads(e->val.unary.expr, sym);
	case HIR_EXPR_CALL:
		for (i = 0; i < e->val.call.arg_count; i++) {
			reads = lir_vfor_expr_reads(e->val.call.arg[i], sym);
			if (reads)
				return true;
		}

		return false;
	case HIR_EXPR_SELECT:
		reads = lir_vfor_expr_reads(e->val.select.cond, sym);
		if (reads)
			return true;

		reads = lir_vfor_expr_reads(e->val.select.if_true, sym);
		if (reads)
			return true;

		reads = lir_vfor_expr_reads(e->val.select.if_false, sym);
		if (reads)
			return true;

		return false;
	case HIR_EXPR_PGATHER32:
		return lir_vfor_expr_reads(e->val.gather.index, sym);
	case HIR_EXPR_VINDUCTF32:
		return lir_vfor_expr_reads(e->val.binary.expr[1], sym);
	case HIR_EXPR_PLOAD32:
	case HIR_EXPR_PLOADF32:
		return false;
	default:
		reads = lir_vfor_expr_reads(e->val.binary.expr[0], sym);
		if (reads)
			return true;

		reads = lir_vfor_expr_reads(e->val.binary.expr[1], sym);
		if (reads)
			return true;

		return false;
	}
}

/* Maps an HIR comparison operator to its vector compare predicate code. */
static int
lir_vfor_compare_predicate(
	int hir_type)
{
	/* Translates each relational operator to its VCMP predicate. */
	switch (hir_type) {
	case HIR_EXPR_EQ:
		return VCMP_EQ;
	case HIR_EXPR_NEQ:
		return VCMP_NE;
	case HIR_EXPR_LT:
		return VCMP_LT;
	case HIR_EXPR_LTE:
		return VCMP_LE;
	case HIR_EXPR_GT:
		return VCMP_GT;
	case HIR_EXPR_GTE:
		return VCMP_GE;
	default:
		return -1;
	}
}

/*
 * Recognizes the signed clamp shapes produced by transactional if-conversion.
 * Keep this target-independent: the source has signed Noct ints even though
 * the reference C kernel happens to use unsigned pixel intermediates.
 */
static bool
lir_vfor_select_minmax(
	struct vfor_plan *plan,
	struct hir_expr *e,
	int *op,
	struct hir_expr **x,
	struct hir_expr **bound)
{
	struct hir_expr *cond;
	struct hir_expr *l;
	struct hir_expr *r;
	struct hir_expr *t;
	struct hir_expr *f;
	int lt;
	int rt;
	int tt;
	int ft;
	bool tr;
	bool fl;
	bool tl;
	bool fr;

	/* Requires a SELECT driven by a strict integer inequality. */
	if (e->type != HIR_EXPR_SELECT)
		return false;

	cond = lir_vfor_strip_par(e->val.select.cond);
	if (cond->type != HIR_EXPR_LT && cond->type != HIR_EXPR_GT)
		return false;

	/* Extracts and type-checks all four clamp operands as integers. */
	l = lir_vfor_strip_par(cond->val.binary.expr[0]);
	r = lir_vfor_strip_par(cond->val.binary.expr[1]);
	t = lir_vfor_strip_par(e->val.select.if_true);
	f = lir_vfor_strip_par(e->val.select.if_false);
	lt = lir_vfor_expr_type(plan, l);
	if (lt != NOCT_VALUE_INT)
		return false;

	rt = lir_vfor_expr_type(plan, r);
	if (rt != NOCT_VALUE_INT)
		return false;

	tt = lir_vfor_expr_type(plan, t);
	if (tt != NOCT_VALUE_INT)
		return false;

	ft = lir_vfor_expr_type(plan, f);
	if (ft != NOCT_VALUE_INT)
		return false;

	/* Compares arm expressions against the two condition sides. */
	tr = lir_vfor_expr_equal(t, r);
	fl = lir_vfor_expr_equal(f, l);
	tl = lir_vfor_expr_equal(t, l);
	fr = lir_vfor_expr_equal(f, r);

	/* Matches x > C ? C : x or C < x ? C : x as signed minimum. */
	if ((cond->type == HIR_EXPR_GT && tr && fl) ||
	    (cond->type == HIR_EXPR_LT && tl && fr)) {
		*op = OP_VMINS32X4;
		*x = f;
		*bound = t;
		return true;
	}

	/* Matches x < C ? C : x or C > x ? C : x as signed maximum. */
	if ((cond->type == HIR_EXPR_LT && tr && fl) ||
	    (cond->type == HIR_EXPR_GT && tl && fr)) {
		*op = OP_VMAXS32X4;
		*x = f;
		*bound = t;
		return true;
	}

	/* Reports that the select is not a recognized clamp pattern. */
	return false;
}

/* Emits a fused multiply-add sequence for A*B+C. */
static bool
lir_vfor_emit_fma(
	struct vfor_plan *plan,
	int dst,
	int sp,
	struct hir_expr *e)
{
	struct hir_expr *a;
	struct hir_expr *b;
	struct hir_expr *c;
	struct hir_expr *tmp;
	int va;
	int vb;
	int an;
	int bn;
	int ab;
	int ba;
	bool ok;

	/* Splits the addition into FMA factors and addend. */
	ok = lir_vfor_fma_parts(plan, e, &a, &b, &c);
	if (!ok)
		return false;

	/* Evaluates the addend directly into the destination register. */
	ok = lir_vfor_expr(plan, dst, sp, c);
	if (!ok)
		return false;

	/* Orders non-resident factors to minimize peak scratch depth. */
	va = lir_vfor_value_vreg(plan, a);
	vb = lir_vfor_value_vreg(plan, b);
	if (va < 0 && vb < 0) {
		an = lir_vfor_scratch_need(plan, a);
		bn = lir_vfor_scratch_need(plan, b);
		if (1 + an > 2 + bn)
			ab = 1 + an;
		else
			ab = 2 + bn;

		if (1 + bn > 2 + an)
			ba = 1 + bn;
		else
			ba = 2 + an;

		if (ba < ab) {
			tmp = a;
			a = b;
			b = tmp;
		}
	}

	/* Materializes factor A if it is not already in a home/cache vreg. */
	va = lir_vfor_value_vreg(plan, a);
	if (va < 0) {
		va = lir_vfor_physical_reg(plan, sp);
		if (va < 0) {
			lir_fatal(N_TR("SIMD FMA: vreg stack overflow."));
			return false;
		}

		ok = lir_vfor_expr(plan, va, sp + 1, a);
		if (!ok)
			return false;

		sp++;
	}

	/* Materializes factor B if it is not already in a home/cache vreg. */
	vb = lir_vfor_value_vreg(plan, b);
	if (vb < 0) {
		vb = lir_vfor_physical_reg(plan, sp);
		if (vb < 0) {
			lir_fatal(N_TR("SIMD FMA: vreg stack overflow."));
			return false;
		}

		ok = lir_vfor_expr(plan, vb, sp + 1, b);
		if (!ok)
			return false;
	}

	/* Emits OP_VFMAF32X4 dst, va, vb, dst. */
	ok = lir_put_opcode(OP_VFMAF32X4);
	if (!ok)
		return false;

	ok = lir_put_imm8((uint8_t)dst);
	if (!ok)
		return false;

	ok = lir_put_imm8((uint8_t)va);
	if (!ok)
		return false;

	ok = lir_put_imm8((uint8_t)vb);
	if (!ok)
		return false;

	ok = lir_put_imm8((uint8_t)dst);
	if (!ok)
		return false;

	/* Succeeded: emitted the fused multiply-add instruction. */
	return true;
}

/*
 * Evaluates a vector expression into dst (always a stack slot or a
 * destination the expression provably does not read; the statement
 * lowering guarantees this).  sp = first free stack vreg.  The
 * strategy and its slot-need formula MUST mirror hir_opt_simd.c's
 * simd_check_expr(): non-term left operands (and, for commutative
 * ops, lone non-term right operands) are built in the destination
 * itself; only a second concurrent subtree takes a stack slot.
 */
static bool
lir_vfor_expr(
	struct vfor_plan *plan,
	int dst,
	int sp,
	struct hir_expr *e)
{
	int op;
	int cached;
	int src;
	int base_tmpvar;
	int base;
	int plen;
	int state;
	int step;
	int va;
	int vb;
	int pred;
	int cmpop;
	int vm;
	int vt;
	int vf;
	int minmax_op;
	int vx;
	int count;
	int intrinsic;
	int expr_type;
	int l_type;
	int rhs_sp;
	bool ok;
	bool is_minmax;
	bool is_fma;
	bool commutative;
	bool lvalue;
	bool rvalue;
	struct hir_expr *arg;
	struct hir_expr *l;
	struct hir_expr *r;
	struct hir_expr *minmax_x;
	struct hir_expr *minmax_bound;
	struct hir_expr *t;
	struct hir_expr *f;
	struct hir_expr *x;
	struct hir_expr *fma_a;
	struct hir_expr *fma_b;
	struct hir_expr *fma_c;
	struct hir_expr *shifted;
	struct hir_expr *mask;
	struct hir_expr *opaque;
	struct hir_expr *other;

	/* Strips grouping parentheses and validates the destination slot. */
	e = lir_vfor_strip_par(e);
	dst = lir_vfor_physical_reg(plan, dst);
	if (dst < 0) {
		lir_fatal(N_TR("SIMD: vreg stack overflow."));
		return false;
	}

	/* Reuses an already-materialized header cache when present. */
	cached = lir_vfor_cached_reg(plan, e);
	if (cached >= 0) {
		if (cached == dst)
			return true;

		return lir_vfor_put3(OP_VMOV128, 1, dst, 1, cached, 0, 0, 0);
	}

	/* Lowers the expression by HIR node kind. */
	switch (e->type) {
	case HIR_EXPR_TERM:
		src = lir_vfor_term_vreg(plan, e);
		if (src < 0) {
			lir_fatal(N_TR("SIMD: unplanned term."));
			return false;
		}
		if (src == dst)
			return true;

		return lir_vfor_put3(OP_VMOV128, 1, dst, 1, src, 0, 0, 0);
	case HIR_EXPR_PLOAD32:
	case HIR_EXPR_PLOADF32:
		base_tmpvar = lir_get_local_index(plan->loop, e->val.binary.expr[0]->val.term.term->val.symbol);
		if (e->type == HIR_EXPR_PLOADF32)
			op = OP_VLOADF32X4;
		else
			op = OP_VLOADI32X4;

		return lir_vfor_put3(op, 1, dst, 0, base_tmpvar, 0, plan->counter_tmpvar, 1);
	case HIR_EXPR_PGATHER32:
		base = lir_get_local_index(plan->loop,
					   e->val.gather.base->val.term.term->val.symbol);
		plen = lir_get_local_index(plan->loop,
					   e->val.gather.length->val.term.term->val.symbol);
		ok = lir_vfor_expr(plan, dst, sp, e->val.gather.index);
		if (!ok)
			return false;

		ok = lir_put_opcode(OP_VGATHERI32X4_CHECKED);
		if (!ok)
			return false;

		ok = lir_put_imm8((uint8_t)dst);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)base);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)plen);
		if (!ok)
			return false;

		ok = lir_put_imm8((uint8_t)dst);
		if (!ok)
			return false;

		return true;
	case HIR_EXPR_VINDUCTF32:
		state = lir_get_local_index(plan->loop,
					    e->val.binary.expr[0]->val.term.term->val.symbol);
		step = lir_get_local_index(plan->loop,
					   e->val.binary.expr[1]->val.term.term->val.symbol);
		ok = lir_put_opcode(OP_VINDUCTF32X4);
		if (!ok)
			return false;

		ok = lir_put_imm8((uint8_t)dst);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)state);
		if (!ok)
			return false;

		ok = lir_put_tmpvar((uint16_t)step);
		if (!ok)
			return false;

		return true;
	case HIR_EXPR_CALL:
		arg = lir_vfor_strip_par(e->val.call.arg[0]);
		src = lir_vfor_value_vreg(plan, arg);
		if (src < 0) {
			ok = lir_vfor_expr(plan, dst, sp, arg);
			if (!ok)
				return false;

			src = dst;
		}

		intrinsic = hir_get_intrinsic_call(e);
		if (intrinsic == HIR_INTRINSIC_FLOAT_FROM)
			op = OP_VCVTI32F32X4;
		else
			op = OP_VCVTF32I32X4;

		return lir_vfor_put3(op, 1, dst, 1, src, 0, 0, 0);
	case HIR_EXPR_LT:
	case HIR_EXPR_LTE:
	case HIR_EXPR_GT:
	case HIR_EXPR_GTE:
	case HIR_EXPR_EQ:
	case HIR_EXPR_NEQ:
		l = lir_vfor_strip_par(e->val.binary.expr[0]);
		r = lir_vfor_strip_par(e->val.binary.expr[1]);
		va = lir_vfor_value_vreg(plan, l);
		if (va < 0) {
			ok = lir_vfor_expr(plan, dst, sp, l);
			if (!ok)
				return false;

			va = dst;
		}

		vb = lir_vfor_value_vreg(plan, r);
		if (vb < 0) {
			vb = lir_vfor_physical_reg(plan, sp);
			if (vb < 0) {
				lir_fatal(N_TR("SIMD: vreg stack overflow."));
				return false;
			}

			ok = lir_vfor_expr(plan, vb, sp + 1, r);
			if (!ok)
				return false;
		}

		pred = lir_vfor_compare_predicate(e->type);
		l_type = lir_vfor_expr_type(plan, l);
		if (l_type == NOCT_VALUE_FLOAT)
			cmpop = OP_VCMPF32X4;
		else
			cmpop = OP_VCMPI32X4;

		ok = lir_put_opcode((uint8_t)cmpop);
		if (!ok)
			return false;

		ok = lir_put_imm8((uint8_t)dst);
		if (!ok)
			return false;

		ok = lir_put_imm8((uint8_t)va);
		if (!ok)
			return false;

		ok = lir_put_imm8((uint8_t)vb);
		if (!ok)
			return false;

		ok = lir_put_imm8((uint8_t)pred);
		if (!ok)
			return false;

		return true;
	case HIR_EXPR_SELECT:
		t = lir_vfor_strip_par(e->val.select.if_true);
		f = lir_vfor_strip_par(e->val.select.if_false);

		/* Lowers integer clamp selects to signed vector min/max. */
		is_minmax = lir_vfor_select_minmax(plan, e, &minmax_op, &minmax_x, &minmax_bound);
		if (is_minmax) {
			vx = lir_vfor_value_vreg(plan, minmax_x);
			vb = lir_vfor_value_vreg(plan, minmax_bound);
			if (vx < 0) {
				ok = lir_vfor_expr(plan, dst, sp, minmax_x);
				if (!ok)
					return false;

				vx = dst;
			}

			if (vb < 0) {
				if (vx == dst) {
					vb = lir_vfor_physical_reg(plan, sp);
					if (vb < 0)
						return false;

					ok = lir_vfor_expr(plan, vb, sp + 1, minmax_bound);
					if (!ok)
						return false;
				} else {
					/*
					 * Min/max is commutative: build the complex bound
					 * in dst so legacy two-address lowering is safe.
					 */
					ok = lir_vfor_expr(plan, dst, sp, minmax_bound);
					if (!ok)
						return false;

					vb = vx;
					vx = dst;
				}
			}

			return lir_vfor_put3(minmax_op, 1, dst, 1, vx, 1, vb, 1);
		}

		/* Evaluates general select mask, true arm, and false arm. */
		ok = lir_vfor_expr(plan, dst, sp, e->val.select.cond);
		if (!ok)
			return false;

		vm = dst;
		vt = lir_vfor_value_vreg(plan, t);
		if (vt < 0) {
			vt = lir_vfor_physical_reg(plan, sp);
			if (vt < 0)
				return false;

			ok = lir_vfor_expr(plan, vt, sp + 1, t);
			if (!ok)
				return false;
		}

		vf = lir_vfor_value_vreg(plan, f);
		if (vf < 0) {
			vf = lir_vfor_physical_reg(plan, sp + 1);
			if (vf < 0)
				return false;

			ok = lir_vfor_expr(plan, vf, sp + 2, f);
			if (!ok)
				return false;
		}

		ok = lir_put_opcode(OP_VSELECT128);
		if (!ok)
			return false;

		ok = lir_put_imm8((uint8_t)dst);
		if (!ok)
			return false;

		ok = lir_put_imm8((uint8_t)vm);
		if (!ok)
			return false;

		ok = lir_put_imm8((uint8_t)vt);
		if (!ok)
			return false;

		ok = lir_put_imm8((uint8_t)vf);
		if (!ok)
			return false;

		return true;
	case HIR_EXPR_SHL:
	case HIR_EXPR_SHR:
		x = lir_vfor_strip_par(e->val.binary.expr[0]);
		count = e->val.binary.expr[1]->val.term.term->val.i;
		src = lir_vfor_value_vreg(plan, x);
		if (src < 0) {
			ok = lir_vfor_expr(plan, dst, sp, x);
			if (!ok)
				return false;

			src = dst;
		}

		if (count == 0) {
			if (src == dst)
				return true;

			return lir_vfor_put3(OP_VMOV128, 1, dst, 1, src, 0, 0, 0);
		}

		if (e->type == HIR_EXPR_SHL)
			op = OP_VSHLI32X4;
		else
			op = OP_VSHRI32X4;

		return lir_vfor_put3(op, 1, dst, 1, src, 1, count, 1);
	case HIR_EXPR_PLUS:
	case HIR_EXPR_MINUS:
	case HIR_EXPR_MUL:
	case HIR_EXPR_DIV:
	case HIR_EXPR_AND:
	case HIR_EXPR_OR:
	case HIR_EXPR_XOR:
		l = lir_vfor_strip_par(e->val.binary.expr[0]);
		r = lir_vfor_strip_par(e->val.binary.expr[1]);
		commutative = false;
		if (e->type != HIR_EXPR_MINUS && e->type != HIR_EXPR_DIV)
			commutative = true;

		/* Lowers O3 float add-of-product patterns to fused multiply-add. */
		if (e->type == HIR_EXPR_PLUS && lir_optimize_level >= 3) {
			expr_type = lir_vfor_expr_type(plan, e);
			if (expr_type == NOCT_VALUE_FLOAT) {
				is_fma = lir_vfor_fma_parts(plan, e, &fma_a, &fma_b, &fma_c);
				if (is_fma)
					return lir_vfor_emit_fma(plan, dst, sp, e);
			}
		}

		/*
		 * A logical right shift by 24 already produces an 8-bit value;
		 * the source-level & 0xff is redundant.
		 */
		if (e->type == HIR_EXPR_AND) {
			shifted = NULL;
			mask = NULL;
			if (l->type == HIR_EXPR_SHR) {
				shifted = l;
				mask = r;
			} else if (r->type == HIR_EXPR_SHR) {
				shifted = r;
				mask = l;
			}

			if (shifted != NULL &&
			    mask->type == HIR_EXPR_TERM &&
			    mask->val.term.term->type == HIR_TERM_INT &&
			    mask->val.term.term->val.i == 255 &&
			    shifted->val.binary.expr[1]->type == HIR_EXPR_TERM &&
			    shifted->val.binary.expr[1]->val.term.term->type == HIR_TERM_INT &&
			    shifted->val.binary.expr[1]->val.term.term->val.i == 24)
				return lir_vfor_expr(plan, dst, sp, shifted);
		}

		/*
		 * Preserve opaque-alpha intent as one portable vector immediate
		 * operation.  ARM64 lowers this to one ORR-immediate.
		 */
#if defined(NOCT_ARCH_ARM64) ||  \
    defined(NOCT_ARCH_X86_64) || \
    defined(NOCT_ARCH_X86)
		if (e->type == HIR_EXPR_OR) {
			opaque = NULL;
			other = NULL;
			if (l->type == HIR_EXPR_SHL) {
				opaque = l;
				other = r;
			} else if (r->type == HIR_EXPR_SHL) {
				opaque = r;
				other = l;
			}

			if (opaque != NULL &&
			    opaque->val.binary.expr[0]->type == HIR_EXPR_TERM &&
			    opaque->val.binary.expr[0]->val.term.term->type == HIR_TERM_INT &&
			    opaque->val.binary.expr[0]->val.term.term->val.i == 255 &&
			    opaque->val.binary.expr[1]->type == HIR_EXPR_TERM &&
			    opaque->val.binary.expr[1]->val.term.term->type == HIR_TERM_INT &&
			    opaque->val.binary.expr[1]->val.term.term->val.i == 24) {
				ok = lir_vfor_expr(plan, dst, sp, other);
				if (!ok)
					return false;

				ok = lir_put_opcode(OP_VORI32X4I);
				if (!ok)
					return false;

				ok = lir_put_imm8((uint8_t)dst);
				if (!ok)
					return false;

				ok = lir_put_imm8((uint8_t)dst);
				if (!ok)
					return false;

				ok = lir_put_imm8(0xff);
				if (!ok)
					return false;

				ok = lir_put_imm8(24);
				if (!ok)
					return false;

				return true;
			}
		}
#endif

		/* Selects the vector arithmetic or bitwise opcode. */
		switch (e->type) {
		case HIR_EXPR_PLUS:
			expr_type = lir_vfor_expr_type(plan, e);
			if (expr_type == NOCT_VALUE_FLOAT)
				op = OP_VADDF32X4;
			else
				op = OP_VADDI32X4;
			break;
		case HIR_EXPR_MINUS:
			expr_type = lir_vfor_expr_type(plan, e);
			if (expr_type == NOCT_VALUE_FLOAT)
				op = OP_VSUBF32X4;
			else
				op = OP_VSUBI32X4;
			break;
		case HIR_EXPR_MUL:
			expr_type = lir_vfor_expr_type(plan, e);
			if (expr_type == NOCT_VALUE_FLOAT)
				op = OP_VMULF32X4;
			else
				op = OP_VMULI32X4;
			break;
		case HIR_EXPR_DIV:
			op = OP_VDIVF32X4;
			break;
		case HIR_EXPR_AND:
			op = OP_VAND128;
			break;
		case HIR_EXPR_OR:
			op = OP_VOR128;
			break;
		default:
			op = OP_VXOR128;
			break;
		}

		/* Emits the binary operation according to operand residency. */
		va = lir_vfor_value_vreg(plan, l);
		vb = lir_vfor_value_vreg(plan, r);
		lvalue = va >= 0;
		rvalue = vb >= 0;
		if (lvalue && rvalue) {
			/* dst is stack or an unread home: never == vb. */
			return lir_vfor_put3(op, 1, dst, 1, va, 1, vb, 1);
		}

		if (!lvalue && rvalue) {
			/* Builds the left side in dst and combines in place. */
			ok = lir_vfor_expr(plan, dst, sp, l);
			if (!ok)
				return false;

			return lir_vfor_put3(op, 1, dst, 1, dst, 1, vb, 1);
		}

		if (lvalue && !rvalue) {
			if (commutative) {
				/* Builds the right side in dst. */
				ok = lir_vfor_expr(plan, dst, sp, r);
				if (!ok)
					return false;

				return lir_vfor_put3(op, 1, dst, 1, dst, 1, va, 1);
			}

			/* SUB/DIV need operand order: rhs into a stack slot. */
			rhs_sp = lir_vfor_physical_reg(plan, sp);
			if (rhs_sp < 0) {
				lir_fatal(N_TR("SIMD: vreg stack overflow."));
				return false;
			}

			ok = lir_vfor_expr(plan, sp, sp + 1, r);
			if (!ok)
				return false;

			return lir_vfor_put3(op, 1, dst, 1, va, 1, rhs_sp, 1);
		}

		/* Both non-term: left in dst, right in a stack slot. */
		ok = lir_vfor_expr(plan, dst, sp, l);
		if (!ok)
			return false;

		rhs_sp = lir_vfor_physical_reg(plan, sp);
		if (rhs_sp < 0) {
			lir_fatal(N_TR("SIMD: vreg stack overflow."));
			return false;
		}

		ok = lir_vfor_expr(plan, sp, sp + 1, r);
		if (!ok)
			return false;

		return lir_vfor_put3(op, 1, dst, 1, dst, 1, rhs_sp, 1);

	default:
		lir_fatal(N_TR("SIMD: unexpected vector expression."));
		return false;
	}
}

/* Lowers a vectorized strip-loop HIR block into vector LIR bytecode. */
static bool
lir_visit_vfor_block(
	struct hir_block *block)
{
	struct vfor_plan plan;
	uint32_t loop_addr;
	int start_tmpvar;
	int stop_tmpvar;
	int remaining_tmpvar;
	int guard_tmpvar;
	int scratch_tmpvar;
	struct hir_stmt *stmt;
	int i;
	int j;
	int pick;
	int best;
	int best_count;
	int best_score;
	int score;
	int store_count;
	int effective_count;
	int occurrences;
	int home_count;
	int idx;
	int home;
	int vs;
	int vm;
	int base_tmpvar;
	int op;
	int c_op;
	int splat_op;
	int lane_op;
	uint8_t hint_flags;
	bool requires_maskstore;
	bool cache_selected[VFOR_CACHE_CANDIDATE_MAX];
	struct vfor_cache_entry cache_swap;
	bool ok;
	bool fits;
	bool have;
	bool reads_temp;
	bool reads_self;
	const char *sym;
	struct hir_expr *v;
	struct hir_expr *base_expr;
#ifdef DEBUG_VFOR
	int selected_loads;
	struct hir_expr *ce;
#endif

	assert(block->type == HIR_BLOCK_FOR);
	assert(block->val.for_.is_vector);
	assert(block->val.for_.inner != NULL);
	assert(block->val.for_.inner->type == HIR_BLOCK_BASIC);

	/* Initializes the strip-loop register and cache plan. */
	block->addr = (uint32_t)bytecode_top;
	memset(&plan, 0, sizeof(plan));
	plan.loop = block;
	plan.is_float = !block->val.for_.typed_int_region;
	plan.counter = block->val.for_.counter_symbol;
	plan.counter_tmpvar = lir_get_local_index(block, plan.counter);
	store_count = 0;
	requires_maskstore = false;
	memset(cache_selected, 0, sizeof(cache_selected));

	/* Collects constants, locals, and cache candidates from the body. */
	for (stmt = block->val.for_.inner->val.basic.stmt_list;
	     stmt != NULL;
	     stmt = stmt->next) {
		if (stmt->lhs->type == HIR_EXPR_TERM) {
			sym = stmt->lhs->val.term.term->val.symbol;
			have = false;
			for (i = 0; i < plan.temp_count; i++) {
				if (strcmp(plan.temp[i], sym) == 0) {
					have = true;
					break;
				}
			}

			if (!have) {
				if (plan.temp_count >= VFOR_MAX_LOCALS) {
					lir_fatal(N_TR("SIMD: too many temps."));
					return false;
				}

				plan.temp[plan.temp_count] = sym;
				plan.temp_type[plan.temp_count] =
					(uint8_t)lir_vfor_expr_type(&plan, stmt->rhs);
				plan.temp_induction[plan.temp_count] =
					stmt->rhs->type == HIR_EXPR_VINDUCTF32;
				plan.temp_count++;
			}

			ok = lir_vfor_collect(&plan, stmt->rhs);
			if (!ok)
				return false;

			lir_vfor_cache_collect(&plan, stmt->rhs);
		} else {
			/* PSTORE32/PSTOREF32: collects value and optional mask. */
			ok = lir_vfor_collect(&plan, stmt->rhs);
			if (!ok)
				return false;

			lir_vfor_cache_collect(&plan, stmt->rhs);
			if (stmt->lhs->type == HIR_EXPR_PMASKSTORE32) {
				requires_maskstore = true;
				ok = lir_vfor_collect(&plan, stmt->lhs->val.mask_store.mask);
				if (!ok)
					return false;

				lir_vfor_cache_collect(&plan, stmt->lhs->val.mask_store.mask);
			}

			store_count++;
		}
	}

	/*
	 * One-store vector bodies have no intervening memory clobber.  Select
	 * repeated pure DAG nodes by saved emission work instead of source order.
	 * Stable candidate index is the final tie-breaker, keeping bytecode
	 * deterministic.
	 */
	if (store_count == 1) {
		for (pick = 0; pick < VFOR_CACHE_MAX; pick++) {
			best = -1;
			best_count = 0;
			best_score = 0;
			for (i = 0; i < plan.cache_candidate_count; i++) {
				if (cache_selected[i] ||
				    plan.cache_candidate[i].count < 2)
					continue;

				reads_temp = lir_vfor_cache_reads_body_temp(&plan, plan.cache_candidate[i].expr);
				if (reads_temp)
					continue;

				effective_count = plan.cache_candidate[i].count;
				for (j = 0; j < plan.cache_count; j++) {
					occurrences = lir_vfor_expr_occurrences(plan.cache[j].expr, plan.cache_candidate[i].expr);
					if (occurrences > 0)
						effective_count -=
							(plan.cache[j].count - 1) *
							occurrences;
				}

				if (effective_count < 2)
					continue;

				score = (effective_count - 1) * plan.cache_candidate[i].size;
				if (score > best_score ||
				    (score == best_score &&
				     best >= 0 &&
				     plan.cache_candidate[i].size >
					plan.cache_candidate[best].size)) {
					best = i;
					best_count = effective_count;
					best_score = score;
				}
			}

			if (best < 0)
				break;

			cache_selected[best] = true;
			plan.cache[plan.cache_count] =
				plan.cache_candidate[best];
			plan.cache_count++;

			/*
			 * Subsequent child scores must subtract only the
			 * evaluations that remained when this parent was picked.
			 */
			plan.cache[plan.cache_count - 1].count = best_count;
		}
	}

	/* Evicts lowest-benefit caches if the plan exceeds 16 vregs. */
	home_count = plan.const_count + plan.inv_count + plan.temp_count;
	while (plan.cache_count > 0) {
		fits = lir_vfor_plan_fits(&plan, block, home_count);
		if (fits)
			break;

		plan.cache_count--;
	}

	fits = lir_vfor_plan_fits(&plan, block, home_count);
	if (!fits) {
		lir_fatal(N_TR("SIMD: vreg budget exceeded."));
		return false;
	}

	/*
	 * Materialization must be child-before-parent even though selection was
	 * benefit ordered.  Expression size is a deterministic topological proxy
	 * for the pure tree grammar.
	 */
	for (i = 1; i < plan.cache_count; i++) {
		for (j = i;
		     j > 0 && plan.cache[j - 1].size > plan.cache[j].size;
		     j--) {
			cache_swap = plan.cache[j - 1];
			plan.cache[j - 1] = plan.cache[j];
			plan.cache[j] = cache_swap;
		}
	}

	/* Re-verifies the vreg budget after topological cache ordering. */
	fits = lir_vfor_plan_fits(&plan, block, home_count);
	if (!fits) {
		lir_fatal(N_TR("SIMD: ranked cache dependency plan exceeded vreg budget."));
		return false;
	}

#ifdef DEBUG_VFOR
	/*
	 * Masked stores no longer inflate the architecture-neutral logical
	 * register requirement.  Backends decide whether the whole region has a
	 * native masked-store tier before emitting its first vector operation.
	 */
	selected_loads = 0;
	for (i = 0; i < plan.cache_count; i++) {
		ce = lir_vfor_strip_par(plan.cache[i].expr);
		if (ce->type == HIR_EXPR_PLOAD32 ||
		    ce->type == HIR_EXPR_PLOADF32)
			selected_loads++;
	}

	printf("noct-lir-vfor: max=%d required=%d homes=%d candidates=%d caches=%d loads=%d stack=%d\n",
	       VFOR_VREG_MAX,
	       plan.required_vregs,
	       i,
	       plan.cache_candidate_count,
	       plan.cache_count,
	       selected_loads,
	       plan.stack_base);
#endif

	/* Evaluates loop start and stop bounds once before entry. */
	ok = lir_increment_tmpvar(&start_tmpvar);
	if (!ok)
		return false;

	ok = lir_visit_expr(start_tmpvar, block->val.for_.start, block);
	if (!ok)
		return false;

	ok = lir_increment_tmpvar(&stop_tmpvar);
	if (!ok)
		return false;

	ok = lir_visit_expr(stop_tmpvar, block->val.for_.stop, block);
	if (!ok)
		return false;

	/*
	 * Skips the strip loop when the range is empty (dead in practice
	 * because the strip guard already proved lo < mid).
	 */
	ok = lir_increment_tmpvar(&guard_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_GTE);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)guard_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)start_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)stop_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_JMPIFTRUE);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)guard_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_branch_addr(block->succ);
	if (!ok)
		return false;

	lir_decrement_tmpvar(guard_tmpvar);

	/* Initializes counter = start. */
	ok = lir_put_opcode(OP_ASSIGN);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)plan.counter_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)start_tmpvar);
	if (!ok)
		return false;

	/*
	 * Initializes remaining = stop - start.  The strip-loop guard proves
	 * a positive multiple of four, so the countdown latch is sufficient.
	 */
	ok = lir_increment_tmpvar(&remaining_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_ISUB);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)remaining_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)stop_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)start_tmpvar);
	if (!ok)
		return false;

	/*
	 * Declares the logical-register requirement before the first vector
	 * opcode.  flags=0 makes this an allocation declaration only; the
	 * recurrent-loop index hint is emitted after the splat preheader.
	 */
	hint_flags = plan.native_requirements;
	if (plan.force_scalar)
		hint_flags |= VINDEX_FORCE_SCALAR;
	if (requires_maskstore)
		hint_flags |= VINDEX_REQUIRE_MASKSTORE;

	ok = lir_put_opcode(OP_VINDEX_HINT);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)plan.counter_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)stop_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)remaining_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm8((uint8_t)plan.required_vregs);
	if (!ok)
		return false;

	ok = lir_put_imm8(4);
	if (!ok)
		return false;

	ok = lir_put_imm8(hint_flags);
	if (!ok)
		return false;

	/*
	 * Preheader: splats constants and invariant locals.  The allocation
	 * declaration above must precede every vector opcode so a backend with a
	 * smaller native map can select its direct-scalar tier coherently.
	 */
	if (plan.const_count > 0) {
		ok = lir_increment_tmpvar(&scratch_tmpvar);
		if (!ok)
			return false;

		for (i = 0; i < plan.const_count; i++) {
			if (plan.const_type[i] == NOCT_VALUE_FLOAT) {
				c_op = OP_FCONST;
				splat_op = OP_VSPLATF32;
			} else {
				c_op = OP_ICONST;
				splat_op = OP_VSPLATI32;
			}

			ok = lir_put_opcode((uint8_t)c_op);
			if (!ok)
				return false;

			ok = lir_put_tmpvar((uint16_t)scratch_tmpvar);
			if (!ok)
				return false;

			ok = lir_put_imm32((uint32_t)plan.consts[i]);
			if (!ok)
				return false;

			ok = lir_vfor_put3(splat_op, 1, i, 0, scratch_tmpvar, 0, 0, 0);
			if (!ok)
				return false;
		}

		lir_decrement_tmpvar(scratch_tmpvar);
	}

	/* Splats invariant locals into their assigned vector homes. */
	for (i = 0; i < plan.inv_count; i++) {
		idx = lir_get_local_index(block, plan.inv[i]);
		if (plan.inv_type[i] == NOCT_VALUE_FLOAT)
			splat_op = OP_VSPLATF32;
		else
			splat_op = OP_VSPLATI32;

		ok = lir_vfor_put3(splat_op, 1, plan.const_count + i, 0, idx, 0, 0, 0);
		if (!ok)
			return false;
	}

	/*
	 * Native backends scan from this second declaration through SUBJNZ to
	 * reserve the counter and packed-base registers.
	 */
	hint_flags |= VINDEX_CURSOR_ONLY | VINDEX_WRITEBACK_STOP;
	ok = lir_put_opcode(OP_VINDEX_HINT);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)plan.counter_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)stop_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)remaining_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm8((uint8_t)plan.required_vregs);
	if (!ok)
		return false;

	ok = lir_put_imm8(4);
	if (!ok)
		return false;

	ok = lir_put_imm8(hint_flags);
	if (!ok)
		return false;

	/* Marks the first recurrent body opcode address. */
	loop_addr = (uint32_t)bytecode_top;

	/*
	 * Materializes the selected per-iteration value DAG in dependency
	 * order.  Earlier entries become operands of later entries.
	 */
	for (i = 0; i < plan.cache_count; i++) {
		ok = lir_vfor_expr(&plan, plan.cache[i].reg, plan.stack_base, plan.cache[i].expr);
		if (!ok)
			return false;

		plan.cache[i].emitted = true;
	}

	/* Lowers each statement in the vectorized loop body. */
	for (stmt = block->val.for_.inner->val.basic.stmt_list;
	     stmt != NULL;
	     stmt = stmt->next) {
		if (stmt->lhs->type == HIR_EXPR_TERM) {
			home = -1;
			sym = stmt->lhs->val.term.term->val.symbol;
			for (i = 0; i < plan.temp_count; i++) {
				if (strcmp(plan.temp[i], sym) == 0) {
					home = plan.const_count + plan.inv_count + i;
					break;
				}
			}

			assert(home >= 0);

			reads_self = lir_vfor_expr_reads(stmt->rhs, sym);
			if (reads_self) {
				/*
				 * Builds in a stack slot so the home remains
				 * readable while evaluating the right-hand side.
				 */
				ok = lir_vfor_expr(&plan, plan.stack_base, plan.stack_base + 1, stmt->rhs);
				if (!ok)
					return false;

				ok = lir_vfor_put3(OP_VMOV128, 1, home, 1, plan.stack_base, 0, 0, 0);
				if (!ok)
					return false;
			} else {
				ok = lir_vfor_expr(&plan, home, plan.stack_base, stmt->rhs);
				if (!ok)
					return false;
			}
		} else {
			/* Lowers PSTORE32 / PSTOREF32 / PMASKSTORE32. */
			v = lir_vfor_strip_par(stmt->rhs);
			if (stmt->lhs->type == HIR_EXPR_PMASKSTORE32)
				base_expr = stmt->lhs->val.mask_store.base;
			else
				base_expr = stmt->lhs->val.binary.expr[0];

			base_tmpvar = lir_get_local_index(block, base_expr->val.term.term->val.symbol);
			if (v->type == HIR_EXPR_TERM) {
				vs = lir_vfor_term_vreg(&plan, v);
				if (vs < 0) {
					lir_fatal(N_TR("SIMD: unplanned term."));
					return false;
				}
			} else {
				ok = lir_vfor_expr(&plan, plan.stack_base, plan.stack_base + 1, stmt->rhs);
				if (!ok)
					return false;

				vs = plan.stack_base;
			}

			if (stmt->lhs->type == HIR_EXPR_PMASKSTORE32) {
				vm = lir_vfor_value_vreg(&plan, stmt->lhs->val.mask_store.mask);
				if (vm < 0) {
					vm = plan.stack_base + 1;
					ok = lir_vfor_expr(&plan, vm, vm + 1, stmt->lhs->val.mask_store.mask);
					if (!ok)
						return false;
				}

				ok = lir_put_opcode(OP_VMASKSTOREI32X4);
				if (!ok)
					return false;

				ok = lir_put_tmpvar((uint16_t)base_tmpvar);
				if (!ok)
					return false;

				ok = lir_put_tmpvar((uint16_t)plan.counter_tmpvar);
				if (!ok)
					return false;

				ok = lir_put_imm8((uint8_t)vs);
				if (!ok)
					return false;

				ok = lir_put_imm8((uint8_t)vm);
				if (!ok)
					return false;
			} else {
				if (stmt->lhs->type == HIR_EXPR_PSTOREF32)
					op = OP_VSTOREF32X4;
				else
					op = OP_VSTOREI32X4;

				ok = lir_vfor_put3(op, 0, base_tmpvar, 0, plan.counter_tmpvar, 1, vs, 1);
				if (!ok)
					return false;
			}
		}
	}

	/* Advances counter by 4 and loops while remaining > 0. */
	block->val.for_.inc_addr = (uint32_t)bytecode_top;
	block->cont_addr = (uint32_t)bytecode_top;
	ok = lir_put_opcode(OP_INC);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)plan.counter_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm8(4);
	if (!ok)
		return false;

	ok = lir_put_opcode(OP_SUBJNZ);
	if (!ok)
		return false;

	ok = lir_put_tmpvar((uint16_t)remaining_tmpvar);
	if (!ok)
		return false;

	ok = lir_put_imm8(4);
	if (!ok)
		return false;

	ok = lir_put_absolute_addr(loop_addr);
	if (!ok)
		return false;

	/*
	 * Extracts each non-induction temp's lane 3 (= iteration mid - 1,
	 * the last executed strip iteration; the remainder loop overwrites
	 * these when it runs at all).  OP_VINDUCT already wrote state after
	 * lane 3.
	 */
	for (i = 0; i < plan.temp_count; i++) {
		if (plan.temp_induction[i])
			continue;

		idx = lir_get_local_index(block, plan.temp[i]);
		if (plan.temp_type[i] == NOCT_VALUE_FLOAT)
			lane_op = OP_VGETLANEF32;
		else
			lane_op = OP_VGETLANEI32;

		ok = lir_vfor_put3(lane_op, 0, idx, 1, plan.const_count + plan.inv_count + i, 1, 3, 1);
		if (!ok)
			return false;
	}

	/* Releases the loop-control temporary variables. */
	lir_decrement_tmpvar(remaining_tmpvar);
	lir_decrement_tmpvar(stop_tmpvar);
	lir_decrement_tmpvar(start_tmpvar);

	/* Succeeded: lowered the vectorized strip loop. */
	return true;
}

/* Checks whether a packed loop body contains non-basic control flow. */
static bool
lir_ploop_has_control(
	struct hir_block *loop)
{
	struct hir_block *b;

	/* Walks the loop body blocks until stop or non-basic block. */
	b = loop->val.for_.inner;
	while (b != NULL) {
		if (b->type != HIR_BLOCK_BASIC)
			return true;
		if (b->stop)
			break;

		b = b->succ;
	}

	/* Reports a straight-line basic-block body. */
	return false;
}

#endif /* NOCT_USE_OPTIMIZER */
