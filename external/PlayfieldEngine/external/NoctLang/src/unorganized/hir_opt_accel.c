/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * Accelerator eligibility analysis and deterministic GPU source emission.
 */

#include "ast.h"
#include "hir.h"
#include "hir_opt.h"
#include "hir_opt_parallel.h"
#include "gpu_ir.h"

#include <assert.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ACCEL_GLSL_MAX 65536

/* Reasons an __accel function or loop cannot be lowered to a GPU kernel. */
enum accel_rejection {
	ACCEL_REJECT_NONE,
	ACCEL_REJECT_PARAMETER,
	ACCEL_REJECT_LOOP_SHAPE,
	ACCEL_REJECT_BODY,
	ACCEL_REJECT_ACCESS,
	ACCEL_REJECT_GLOBAL_RESOURCE,
	ACCEL_REJECT_EXPRESSION,
	ACCEL_REJECT_SIZE
};

/*
 * Emission context for lowering one __accel loop into GLSL or HLSL source.
 *
 * Tracks parameter effects, index ranges, local logical buffers, and the
 * accumulated shader text buffer for a single kernel pass.
 */
struct accel_emit {
	struct hir_block *func;
	struct hir_block *loop;
	struct accel_kernel *kernel;
	char text[ACCEL_GLSL_MAX];
	size_t size;
	int reason;
	int min_index;
	bool analysis_only;
	bool hlsl;
	bool shifted_read[NOCT_ARG_MAX];
	bool written[NOCT_ARG_MAX];
	uint32_t local_buffer_count;
	const char *local_buffer_symbol[NOCT_ARG_MAX];
	int local_buffer_type[NOCT_ARG_MAX];
	const struct hir_expr *local_buffer_length[NOCT_ARG_MAX];
};

static const char *accel_reason_name(int reason);
static bool accel_store_hlsl(struct accel_kernel *kernel, const char *source, size_t source_size);
static bool accel_put(struct accel_emit *ctx, const char *format, ...);
static int accel_param_index(struct accel_emit *ctx, const char *symbol);
static bool accel_is_int_zero(struct hir_expr *expr);
static bool accel_is_counter(struct accel_emit *ctx, struct hir_expr *expr);
static bool accel_index_offset(struct accel_emit *ctx, struct hir_expr *expr, int *offset);
static void accel_record_range(struct accel_emit *ctx, int param, int offset);
static bool accel_emit_term(struct accel_emit *ctx, struct hir_term *term, int expected_type);
static const char *accel_binary_op(int type);
static bool accel_emit_expr(struct accel_emit *ctx, struct hir_expr *expr, int expected_type);
static bool accel_emit_stmt(struct accel_emit *ctx, struct hir_stmt *stmt, int indent);
static bool accel_is_condition(struct hir_expr *expr);
static bool accel_expr_uses_counter(struct accel_emit *ctx, struct hir_expr *expr);
static bool accel_int_literal(struct hir_expr *expr, int *value);
static int accel_condition_min_index(struct accel_emit *ctx, struct hir_expr *expr);
static bool accel_emit_if_chain(struct accel_emit *ctx, struct hir_block *block, int packed_type, int indent, int *statement_count);
static bool accel_emit_blocks(struct accel_emit *ctx, struct hir_block *block, int packed_type, int indent, int *statement_count);
static bool accel_emit_body(struct accel_emit *ctx, int indent);
static const char *accel_glsl_type(int packed_type);
static bool accel_build_shader(struct accel_emit *ctx, struct accel_kernel *kernel, bool hlsl);
static int accel_element_width(int packed_type);
static bool accel_is_local_buffer_prologue(struct hir_block *func, struct hir_stmt *stmt);
static bool accel_is_reduction_decl_tail(struct hir_block *func, struct hir_stmt *stmt);
static bool accel_build_program(struct hir_block *func, struct accel_kernel **outer_kernel, struct hir_block **loop, uint32_t kernel_count);
static struct accel_kernel *accel_build_doall_kernel(struct hir_block *func, struct hir_block *loop, const char *name);
static int accel_try_build_dosum_at(struct hir_block *func, bool accel_info, uint32_t target_index, bool reuse_program);
static int accel_try_build_dosum(struct hir_block *func, bool accel_info);

/*
 * Analyzes and lowers an __accel function to GPU shader kernels.
 *
 * Attempts DOSUM reduction lowering first, then falls back to DOALL
 * kernel and program descriptor generation.
 */
bool
hir_opt_accel_func(
	struct hir_block *func_block,
	bool accel_info)
{
	struct accel_kernel *kernel[ACCEL_PROGRAM_MAX_KERNELS];
	struct hir_block *loop[ACCEL_PROGRAM_MAX_KERNELS];
	struct hir_block *block;
	struct accel_emit ctx;
	const char *kind;
	const char *kind_label;
	const char *reason_name;
	char kernel_name[256];
	char ir_error[128];
	char reject_message[256];
	uint32_t loop_count;
	uint32_t k;
	uint32_t i;
	int dosum_status;
	int reject_line;
	int reject_reason;
	int kind_param;
	bool shape_ok;
	bool prologue_ok;
	bool ok;

	assert(func_block != NULL);
	assert(func_block->type == HIR_BLOCK_FUNC);

	/* Skip functions that are not marked __accel. */
	if (!func_block->val.func.is_accel)
		return true;

	/* Try lowering additive reduction loops before falling back to DOALL. */
	dosum_status = accel_try_build_dosum(func_block, accel_info);
	if (dosum_status > 0)
		return true;

	/* Report an internal error when DOSUM lowering fails fatally. */
	if (dosum_status < 0) {
		hir_set_error(func_block->line,
			      "Out of memory or invalid descriptor while lowering DOSUM.");
		return false;
	}

	/* Collect top-level DOALL loops and validate any prologue statements. */
	memset(kernel, 0, sizeof(kernel));
	loop_count = 0;
	shape_ok = true;
	block = func_block->val.func.inner;
	while (block != NULL) {
		if (block->type == HIR_BLOCK_FOR) {
			if (loop_count >= ACCEL_PROGRAM_MAX_KERNELS) {
				shape_ok = false;
				break;
			}

			loop[loop_count++] = block;
		} else if (block->type == HIR_BLOCK_BASIC &&
			   block->val.basic.stmt_list != NULL) {
			/* Reject non-prologue statements outside the accelerator loops. */
			prologue_ok = accel_is_local_buffer_prologue(func_block,
								     block->val.basic.stmt_list);
			if (!prologue_ok) {
				shape_ok = false;
				break;
			}
		}

		/* Stop at blocks marked as control-flow terminators. */
		if (block->stop)
			break;

		block = block->succ;
	}

	/* Require at least one loop and clamp the count on shape failure. */
	if (loop_count == 0)
		shape_ok = false;
	if (!shape_ok)
		loop_count = 1;

	/* Build GLSL and HLSL kernels for each collected DOALL loop. */
	for (k = 0; k < loop_count; k++) {
		/* Allocate the kernel descriptor for this loop. */
		kernel[k] = noct_calloc(1, sizeof(*kernel[k]));
		if (kernel[k] == NULL)
			goto failed;

		/* Initialize kernel metadata and derived symbol names. */
		kernel[k]->output_param = -1;
		kernel[k]->dispatch_param = -1;
		kernel[k]->param_count = func_block->val.func.param_count;
		if (loop_count > 1) {
			snprintf(kernel_name,
				 sizeof(kernel_name),
				 "%s$doall%u",
				 func_block->val.func.name,
				 (unsigned int)k);
		} else {
			snprintf(kernel_name,
				 sizeof(kernel_name),
				 "%s",
				 func_block->val.func.name);
		}

		/* Copy the kernel name and source file name. */
		kernel[k]->name = noct_strdup(kernel_name);
		kernel[k]->source_name = noct_strdup(func_block->val.func.file_name);
		if (kernel[k]->name == NULL || kernel[k]->source_name == NULL)
			goto failed;

		/* Emit GLSL source or record the loop-shape rejection. */
		memset(&ctx, 0, sizeof(ctx));
		ctx.func = func_block;
		ctx.kernel = kernel[k];
		if (!shape_ok) {
			ctx.reason = ACCEL_REJECT_LOOP_SHAPE;
		} else {
			ctx.loop = loop[k];
			(void)accel_build_shader(&ctx, kernel[k], false);
		}

		/* Record rejection details and stop when GLSL emission fails. */
		if (ctx.reason != ACCEL_REJECT_NONE) {
			kernel[k]->eligible = false;
			kernel[k]->rejection_reason = ctx.reason;
			shape_ok = false;
			loop_count = k + 1;
			break;
		}

		/* Finalize the GLSL kernel IR. */
		kernel[k]->eligible = true;
		kernel[k]->source_line = ctx.loop->line;
		ok = gpu_ir_finalize_kernel(kernel[k],
					    ctx.text,
					    ctx.size,
					    ir_error,
					    sizeof(ir_error));
		if (!ok)
			goto failed;

		/* Reset per-pass state and emit the matching HLSL source. */
		memset(&ctx, 0, sizeof(ctx));
		ctx.func = func_block;
		ctx.loop = loop[k];
		ctx.kernel = kernel[k];
		kernel[k]->param_count = func_block->val.func.param_count;
		kernel[k]->output_param = -1;
		kernel[k]->dispatch_param = -1;
		memset(kernel[k]->param_effect,
		       0,
		       sizeof(kernel[k]->param_effect));
		memset(kernel[k]->param_range,
		       0,
		       sizeof(kernel[k]->param_range));
		ok = accel_build_shader(&ctx, kernel[k], true);
		if (!ok)
			goto failed;

		/* Store the generated HLSL source on the kernel. */
		ok = accel_store_hlsl(kernel[k], ctx.text, ctx.size);
		if (!ok)
			goto failed;
	}

	/* Report why the __accel function could not be lowered. */
	if (!shape_ok) {
		reject_line = kernel[loop_count - 1] != NULL ?
			kernel[loop_count - 1]->source_line : func_block->line;
		reject_reason = kernel[loop_count - 1] != NULL ?
			kernel[loop_count - 1]->rejection_reason :
			ACCEL_REJECT_LOOP_SHAPE;
		reason_name = accel_reason_name(reject_reason);
		snprintf(reject_message,
			 sizeof(reject_message),
			 "GPU-only __accel func '%s' cannot be lowered: %s.",
			 func_block->val.func.name,
			 reason_name);
		hir_set_error(reject_line, reject_message);
		if (accel_info) {
			fprintf("ACCEL: %s:%d: rejected (%s)\n",
				func_block->val.func.file_name,
				reject_line,
				reason_name);
		}

		goto failed;
	}

	/* Attach the primary kernel and build the multi-step program descriptor. */
	func_block->val.func.accel_kernel = kernel[0];
	ok = accel_build_program(func_block, kernel, loop, loop_count);
	if (!ok) {
		hir_set_error(func_block->line,
			      "Failed to build GPU-only accelerator program descriptor.");
		goto failed_owned;
	}

	/* Print diagnostic kernel summaries when --accel-info is enabled. */
	if (accel_info) {
		for (k = 0; k < loop_count; k++) {
			if (kernel[k]->eligible) {
				kind_param = kernel[k]->output_param;
				if (kind_param < 0) {
					for (i = 0; i < kernel[k]->param_count; i++) {
						if (kernel[k]->param_transport[i] != ACCEL_TRANSPORT_SCALAR) {
							kind_param = (int)i;
							break;
						}
					}
				}

				/* Format the element type label for the info output. */
				kind = kind_param >= 0 ?
					accel_glsl_type(kernel[k]->param_packed_type[kind_param]) :
					"unknown";
				kind_label = strcmp(kind, "float") == 0 ? "float" : kind;
				printf("ACCEL: %s:%d: accelerator kernel generated (%s32, 1D)\n",
				       kernel[k]->source_name,
				       kernel[k]->source_line,
				       kind_label);
				printf("ACCEL: %s:%d: DOALL %s; strategy %s\n",
				       kernel[k]->source_name,
				       kernel[k]->source_line,
				       "yes",
				       "parallel block=64");
			}
		}
	}

#ifdef DEBUG_DUMP
	/* Dump the generated GLSL sources when debug dumping is compiled in. */
	for (k = 0; k < loop_count; k++) {
		if (kernel[k]->eligible)
			printf("%s", kernel[k]->glsl);
	}
#endif

	/* Free temporary outer kernels now cloned into the program descriptor. */
	for (k = 1; k < loop_count; k++)
		accel_kernel_free(kernel[k]);

	/* Succeeded: the accelerator program and kernels are attached. */
	return true;

failed_owned:
	func_block->val.func.accel_kernel = NULL;
failed:
	for (k = 0; k < ACCEL_PROGRAM_MAX_KERNELS; k++)
		accel_kernel_free(kernel[k]);
	return false;
}

/* Maps a rejection code to a human-readable diagnostic string. */
static const char *
accel_reason_name(
	int reason)
{
	/* Select the diagnostic message for the rejection code. */
	switch (reason) {
	case ACCEL_REJECT_PARAMETER:
		return "unsupported parameter contract";
	case ACCEL_REJECT_LOOP_SHAPE:
		return "unsupported loop shape";
	case ACCEL_REJECT_BODY:
		return "unsupported kernel body";
	case ACCEL_REJECT_ACCESS:
		return "invalid accelerator buffer access";
	case ACCEL_REJECT_GLOBAL_RESOURCE:
		return "direct __accel resource dependency; pass it through a _ptr parameter";
	case ACCEL_REJECT_EXPRESSION:
		return "unsupported expression";
	case ACCEL_REJECT_SIZE:
		return "generated shader is too large";
	default:
		return "unknown pattern";
	}
}

/* Copies generated HLSL source text onto a kernel descriptor. */
static bool
accel_store_hlsl(
	struct accel_kernel *kernel,
	const char *source,
	size_t source_size)
{
	char *copy;

	/* Allocate a NUL-terminated copy of the HLSL source buffer. */
	copy = noct_malloc(source_size + 1);
	if (copy == NULL)
		return false;

	/* Replace any existing HLSL buffer on the kernel. */
	memcpy(copy, source, source_size);
	copy[source_size] = '\0';
	noct_free(kernel->hlsl);
	kernel->hlsl = copy;
	kernel->hlsl_size = source_size;

	/* Succeeded: the HLSL source is stored on the kernel. */
	return true;
}

/* Appends formatted shader text to the emission buffer unless in analysis mode. */
static bool
accel_put(
	struct accel_emit *ctx,
	const char *format,
	...)
{
	va_list ap;
	int written;

	/* Abort emission if a rejection has already been recorded. */
	if (ctx->reason != ACCEL_REJECT_NONE)
		return false;

	/* Skip formatting during the analysis-only pass. */
	if (ctx->analysis_only)
		return true;

	/* Format the shader fragment into the remaining buffer space. */
	va_start(ap, format);
	written = vsnprintf(ctx->text + ctx->size,
			    sizeof(ctx->text) - ctx->size,
			    format,
			    ap);
	va_end(ap);

	/* Reject shaders that exceed the fixed emission buffer. */
	if (written < 0 || (size_t)written >= sizeof(ctx->text) - ctx->size) {
		ctx->reason = ACCEL_REJECT_SIZE;
		return false;
	}

	/* Advance the buffer cursor. */
	ctx->size += (size_t)written;

	/* Succeeded: the formatted text was appended. */
	return true;
}

/* Resolves a symbol name to its parameter or logical-buffer index. */
static int
accel_param_index(
	struct accel_emit *ctx,
	const char *symbol)
{
	uint32_t i;
	int match;

	/* Search explicit function parameters first. */
	for (i = 0; i < ctx->func->val.func.param_count; i++) {
		match = strcmp(ctx->func->val.func.param_name[i], symbol);
		if (match == 0)
			return (int)i;
	}

	/* Search local logical buffers appended after explicit parameters. */
	for (i = 0; i < ctx->local_buffer_count; i++) {
		match = strcmp(ctx->local_buffer_symbol[i], symbol);
		if (match == 0)
			return (int)(ctx->func->val.func.param_count + i);
	}

	/* Succeeded: the symbol does not name a parameter or local buffer. */
	return -1;
}

/* Reports whether an expression is the integer literal zero. */
static bool
accel_is_int_zero(
	struct hir_expr *expr)
{
	/* Match only an integer term whose value is zero. */
	if (expr == NULL)
		return false;
	if (expr->type != HIR_EXPR_TERM)
		return false;
	if (expr->val.term.term == NULL)
		return false;
	if (expr->val.term.term->type != HIR_TERM_INT)
		return false;
	if (expr->val.term.term->val.i != 0)
		return false;

	/* Succeeded: the expression is integer zero. */
	return true;
}

/* Reports whether an expression references the active loop counter. */
static bool
accel_is_counter(
	struct accel_emit *ctx,
	struct hir_expr *expr)
{
	int match;

	/* Match only a symbol term equal to the loop counter name. */
	if (expr == NULL)
		return false;
	if (expr->type != HIR_EXPR_TERM)
		return false;
	if (expr->val.term.term == NULL)
		return false;
	if (expr->val.term.term->type != HIR_TERM_SYMBOL)
		return false;

	/* Compare the symbol against the loop's counter identifier. */
	match = strcmp(expr->val.term.term->val.symbol,
		       ctx->loop->val.for_.counter_symbol);
	if (match != 0)
		return false;

	/* Succeeded: the expression is the loop counter. */
	return true;
}

/* Extracts a constant counter-relative index offset from an index expression. */
static bool
accel_index_offset(
	struct accel_emit *ctx,
	struct hir_expr *expr,
	int *offset)
{
	struct hir_expr *left;
	struct hir_expr *right;
	int distance;
	bool is_counter;

	/* Accept a bare loop counter as offset zero. */
	is_counter = accel_is_counter(ctx, expr);
	if (is_counter) {
		*offset = 0;
		return true;
	}

	/*
	 * Element zero is the device-side publication slot for a prior
	 * DOSUM.  The caller restricts this form to persistent _ptr data;
	 * DOSUM program validation requires that result buffer to exist.
	 */
	if (expr != NULL &&
	    expr->type == HIR_EXPR_TERM &&
	    expr->val.term.term != NULL &&
	    expr->val.term.term->type == HIR_TERM_INT &&
	    expr->val.term.term->val.i == 0) {
		*offset = expr->val.term.term->val.i;
		return true;
	}

	/* Require a counter plus or minus a non-negative integer literal. */
	if (expr == NULL ||
	    (expr->type != HIR_EXPR_MINUS && expr->type != HIR_EXPR_PLUS))
		return false;

	/* Validate the left operand as the loop counter. */
	left = expr->val.binary.expr[0];
	right = expr->val.binary.expr[1];
	is_counter = accel_is_counter(ctx, left);
	if (!is_counter)
		return false;

	/* Validate the right operand as a non-negative integer literal. */
	if (right == NULL ||
	    right->type != HIR_EXPR_TERM ||
	    right->val.term.term == NULL ||
	    right->val.term.term->type != HIR_TERM_INT)
		return false;
	distance = right->val.term.term->val.i;
	if (distance < 0)
		return false;

	/* Compute the signed offset while guarding against negative underflow. */
	if (expr->type == HIR_EXPR_MINUS) {
		if (distance > ctx->min_index)
			return false;

		*offset = -distance;
	} else {
		*offset = distance;
	}

	/* Succeeded: extracted the counter-relative offset. */
	return true;
}

/* Expands the recorded access offset bounds for a buffer parameter. */
static void
accel_record_range(
	struct accel_emit *ctx,
	int param,
	int offset)
{
	struct accel_param_range *range;
	int64_t min_offset;

	/* Clamp negative relative offsets at zero for host range summaries. */
	range = &ctx->kernel->param_range[param];
	min_offset = offset < 0 ? 0 : offset;

	/* Initialize or widen the parameter's observed access interval. */
	if (!range->has_access) {
		range->has_access = true;
		range->min_offset = min_offset;
		range->max_offset = offset;
	} else {
		if (min_offset < range->min_offset)
			range->min_offset = min_offset;
		if (offset > range->max_offset)
			range->max_offset = offset;
	}
}

/* Emits a scalar literal, loop counter, or push-constant term in shader syntax. */
static bool
accel_emit_term(
	struct accel_emit *ctx,
	struct hir_term *term,
	int expected_type)
{
	int param;
	int actual_type;
	int match;
	const char *constructor;
	bool ok;

	/* Emit the term according to its HIR kind and expected packed type. */
	switch (term->type) {
	case HIR_TERM_INT:
		if (expected_type == NOCT_PACKED_UINT32) {
			ok = accel_put(ctx, "uint(%d)", term->val.i);
		} else if (expected_type == NOCT_PACKED_FLOAT32) {
			ok = accel_put(ctx, "float(%d)", term->val.i);
		} else {
			ok = accel_put(ctx, "int(%d)", term->val.i);
		}

		if (!ok)
			return false;

		/* Succeeded: emitted an integer literal. */
		return true;
	case HIR_TERM_FLOAT:
		ok = accel_put(ctx, "float(%.9g)", (double)term->val.f);
		if (!ok)
			return false;

		/* Succeeded: emitted a floating-point literal. */
		return true;
	case HIR_TERM_SYMBOL:
		/* Emit the loop counter with a type cast when not unsigned. */
		match = strcmp(term->val.symbol, ctx->loop->val.for_.counter_symbol);
		if (match == 0) {
			if (expected_type == NOCT_PACKED_UINT32) {
				ok = accel_put(ctx, "i");
				if (!ok)
					return false;

				/* Succeeded: emitted the unsigned loop counter. */
				return true;
			}

			constructor = accel_glsl_type(expected_type);
			if (constructor == NULL)
				break;

			ok = accel_put(ctx, "%s(i)", constructor);
			if (!ok)
				return false;

			/* Succeeded: emitted the cast loop counter. */
			return true;
		}

		/* Emit scalar push-constant parameters with optional conversion. */
		param = accel_param_index(ctx, term->val.symbol);
		if (param >= 0 &&
		    ctx->kernel->param_transport[param] == ACCEL_TRANSPORT_SCALAR &&
		    (ctx->kernel->param_type[param] == NOCT_VALUE_INT ||
		     ctx->kernel->param_type[param] == NOCT_VALUE_FLOAT)) {
			actual_type = ctx->kernel->param_type[param] == NOCT_VALUE_FLOAT ?
				NOCT_PACKED_FLOAT32 : NOCT_PACKED_INT32;
			if (actual_type == expected_type) {
				ok = accel_put(ctx,
					       ctx->hlsl ? "pc_p%d" : "pc.p%d",
					       param);
				if (!ok)
					return false;

				/* Succeeded: emitted a matching scalar parameter. */
				return true;
			}

			constructor = accel_glsl_type(expected_type);
			if (constructor == NULL)
				break;

			ok = accel_put(ctx,
				       ctx->hlsl ? "%s(pc_p%d)" : "%s(pc.p%d)",
				       constructor,
				       param);
			if (!ok)
				return false;

			/* Succeeded: emitted a converted scalar parameter. */
			return true;
		}
		break;
	default:
		break;
	}

	/* Reject unsupported or untyped terms. */
	ctx->reason = ACCEL_REJECT_EXPRESSION;
	return false;
}

/* Maps an HIR binary operator to its GLSL/HLSL operator token. */
static const char *
accel_binary_op(
	int type)
{
	/* Select the infix operator token for the HIR expression type. */
	switch (type) {
	case HIR_EXPR_LT:
		return "<";
	case HIR_EXPR_LTE:
		return "<=";
	case HIR_EXPR_GT:
		return ">";
	case HIR_EXPR_GTE:
		return ">=";
	case HIR_EXPR_EQ:
		return "==";
	case HIR_EXPR_NEQ:
		return "!=";
	case HIR_EXPR_PLUS:
		return "+";
	case HIR_EXPR_MINUS:
		return "-";
	case HIR_EXPR_MUL:
		return "*";
	case HIR_EXPR_DIV:
		return "/";
	case HIR_EXPR_MOD:
		return "%";
	case HIR_EXPR_AND:
		return "&";
	case HIR_EXPR_OR:
		return "|";
	case HIR_EXPR_XOR:
		return "^";
	case HIR_EXPR_SHL:
		return "<<";
	case HIR_EXPR_SHR:
		return ">>";
	case HIR_EXPR_LAND:
		return "&&";
	case HIR_EXPR_LOR:
		return "||";
	default:
		return NULL;
	}
}

/* Emits a validated HIR expression in GLSL or HLSL syntax. */
static bool
accel_emit_expr(
	struct accel_emit *ctx,
	struct hir_expr *expr,
	int expected_type)
{
	const char *op;
	struct hir_expr *base;
	int param;
	int offset;
	int intrinsic;
	int source_type;
	bool constant_index;
	bool convert;
	bool is_global_resource;
	bool offset_ok;
	bool ok;
	const char *constructor;

	/* Reject missing expression nodes. */
	if (expr == NULL) {
		ctx->reason = ACCEL_REJECT_EXPRESSION;
		return false;
	}

	/* Emit leaf terms directly. */
	if (expr->type == HIR_EXPR_TERM) {
		ok = accel_emit_term(ctx, expr->val.term.term, expected_type);
		if (!ok)
			return false;

		/* Succeeded: emitted a term expression. */
		return true;
	}

	/* Preserve explicit parenthesization. */
	if (expr->type == HIR_EXPR_PAR) {
		ok = accel_put(ctx, "(");
		if (!ok)
			return false;

		ok = accel_emit_expr(ctx, expr->val.unary.expr, expected_type);
		if (!ok)
			return false;

		ok = accel_put(ctx, ")");
		if (!ok)
			return false;

		/* Succeeded: emitted a parenthesized expression. */
		return true;
	}

	/* Emit unary negation and logical negation. */
	if (expr->type == HIR_EXPR_NEG || expr->type == HIR_EXPR_NOT) {
		ok = accel_put(ctx, expr->type == HIR_EXPR_NEG ? "(-" : "(!");
		if (!ok)
			return false;

		ok = accel_emit_expr(ctx, expr->val.unary.expr, expected_type);
		if (!ok)
			return false;

		ok = accel_put(ctx, ")");
		if (!ok)
			return false;

		/* Succeeded: emitted a unary expression. */
		return true;
	}

	/* Emit and record buffer subscript reads. */
	if (expr->type == HIR_EXPR_SUBSCR) {
		base = expr->val.binary.expr[0];
		constant_index = expr->val.binary.expr[1] != NULL &&
			expr->val.binary.expr[1]->type == HIR_EXPR_TERM &&
			expr->val.binary.expr[1]->val.term.term != NULL &&
			expr->val.binary.expr[1]->val.term.term->type == HIR_TERM_INT;
		if (base == NULL ||
		    base->type != HIR_EXPR_TERM ||
		    base->val.term.term->type != HIR_TERM_SYMBOL) {
			ctx->reason = ACCEL_REJECT_ACCESS;
			return false;
		}

		/* Resolve the buffer symbol and reject direct global resources. */
		param = accel_param_index(ctx, base->val.term.term->val.symbol);
		if (param < 0) {
			is_global_resource = ast_is_accel_resource_symbol(base->val.term.term->val.symbol);
			if (is_global_resource) {
				ctx->reason = ACCEL_REJECT_GLOBAL_RESOURCE;
				return false;
			}
		}

		/* Require a readable input or device-pointer buffer parameter. */
		if (param < 0 ||
		    (ctx->kernel->param_transport[param] != ACCEL_TRANSPORT_COPY_IN &&
		     ctx->kernel->param_transport[param] != ACCEL_TRANSPORT_DEVICE_PTR)) {
			ctx->reason = ACCEL_REJECT_ACCESS;
			return false;
		}

		/* Validate the subscript index and restrict constant indices to device pointers. */
		offset_ok = accel_index_offset(ctx, expr->val.binary.expr[1], &offset);
		if (!offset_ok) {
			ctx->reason = ACCEL_REJECT_ACCESS;
			return false;
		}
		if (constant_index &&
		    ctx->kernel->param_transport[param] != ACCEL_TRANSPORT_DEVICE_PTR) {
			ctx->reason = ACCEL_REJECT_ACCESS;
			return false;
		}

		/* Record read effects and access bounds on the parameter descriptor. */
		if (ctx->kernel->param_transport[param] == ACCEL_TRANSPORT_DEVICE_PTR &&
		    offset != 0)
			ctx->shifted_read[param] = true;
		ctx->kernel->param_effect[param] |= ACCEL_EFFECT_READ;
		if (!constant_index)
			accel_record_range(ctx, param, offset);

		/* Emit optional type conversion around the buffer read. */
		convert = ctx->kernel->param_packed_type[param] != expected_type;
		constructor = convert ? accel_glsl_type(expected_type) : NULL;
		if (convert && constructor == NULL) {
			ctx->reason = ACCEL_REJECT_EXPRESSION;
			return false;
		}
		if (convert) {
			ok = accel_put(ctx, "%s(", constructor);
			if (!ok)
				return false;
		}

		/* Emit the buffer subscript and closing conversion parenthesis. */
		ok = accel_put(ctx, ctx->hlsl ? "p%d[" : "p%d.words[", param);
		if (!ok)
			return false;

		ok = accel_emit_expr(ctx, expr->val.binary.expr[1], NOCT_PACKED_UINT32);
		if (!ok)
			return false;

		ok = accel_put(ctx, convert ? "])" : "]");
		if (!ok)
			return false;

		/* Succeeded: emitted a buffer subscript read. */
		return true;
	}

	/* Emit supported scalar conversion intrinsics. */
	if (expr->type == HIR_EXPR_CALL) {
		intrinsic = hir_get_intrinsic_call(expr);
		if (intrinsic == HIR_INTRINSIC_FLOAT_FROM) {
			if (expected_type != NOCT_PACKED_FLOAT32) {
				ctx->reason = ACCEL_REJECT_EXPRESSION;
				return false;
			}

			constructor = "float";
			source_type = NOCT_PACKED_INT32;
		} else if (intrinsic == HIR_INTRINSIC_INT_FROM) {
			if (expected_type != NOCT_PACKED_INT32) {
				ctx->reason = ACCEL_REJECT_EXPRESSION;
				return false;
			}

			constructor = "int";
			source_type = NOCT_PACKED_FLOAT32;
		} else {
			ctx->reason = ACCEL_REJECT_EXPRESSION;
			return false;
		}

		/* Emit the conversion constructor call around its argument. */
		ok = accel_put(ctx, "%s(", constructor);
		if (!ok)
			return false;

		ok = accel_emit_expr(ctx, expr->val.call.arg[0], source_type);
		if (!ok)
			return false;

		ok = accel_put(ctx, ")");
		if (!ok)
			return false;

		/* Succeeded: emitted an intrinsic conversion call. */
		return true;
	}

	/* Emit binary arithmetic, bitwise, comparison, and logical operations. */
	op = accel_binary_op(expr->type);
	if (op != NULL) {
		if (expected_type == NOCT_PACKED_FLOAT32 &&
		    (expr->type == HIR_EXPR_MOD ||
		     expr->type == HIR_EXPR_AND ||
		     expr->type == HIR_EXPR_OR ||
		     expr->type == HIR_EXPR_XOR ||
		     expr->type == HIR_EXPR_SHL ||
		     expr->type == HIR_EXPR_SHR)) {
			ctx->reason = ACCEL_REJECT_EXPRESSION;
			return false;
		}

		/* Emit the parenthesized binary operation. */
		ok = accel_put(ctx, "(");
		if (!ok)
			return false;

		ok = accel_emit_expr(ctx, expr->val.binary.expr[0], expected_type);
		if (!ok)
			return false;

		ok = accel_put(ctx, " %s ", op);
		if (!ok)
			return false;

		ok = accel_emit_expr(ctx, expr->val.binary.expr[1], expected_type);
		if (!ok)
			return false;

		ok = accel_put(ctx, ")");
		if (!ok)
			return false;

		/* Succeeded: emitted a binary expression. */
		return true;
	}

	/* Reject any remaining unsupported expression kinds. */
	ctx->reason = ACCEL_REJECT_EXPRESSION;
	return false;
}

/* Emits one counter-indexed buffer store statement. */
static bool
accel_emit_stmt(
	struct accel_emit *ctx,
	struct hir_stmt *stmt,
	int indent)
{
	struct hir_expr *base;
	int param;
	int packed_type;
	bool is_counter;
	bool is_global_resource;
	bool ok;

	/* Require an assignment whose left-hand side is a subscript expression. */
	if (stmt->lhs == NULL ||
	    stmt->rhs == NULL ||
	    stmt->lhs->type != HIR_EXPR_SUBSCR) {
		ctx->reason = ACCEL_REJECT_BODY;
		return false;
	}

	/* Require the store target to be indexed directly by the loop counter. */
	base = stmt->lhs->val.binary.expr[0];
	if (base == NULL ||
	    base->type != HIR_EXPR_TERM ||
	    base->val.term.term->type != HIR_TERM_SYMBOL) {
		ctx->reason = ACCEL_REJECT_ACCESS;
		return false;
	}
	is_counter = accel_is_counter(ctx, stmt->lhs->val.binary.expr[1]);
	if (!is_counter) {
		ctx->reason = ACCEL_REJECT_ACCESS;
		return false;
	}

	/* Resolve the target buffer parameter and reject direct global resources. */
	param = accel_param_index(ctx, base->val.term.term->val.symbol);
	if (param < 0) {
		is_global_resource = ast_is_accel_resource_symbol(base->val.term.term->val.symbol);
		if (is_global_resource) {
			ctx->reason = ACCEL_REJECT_GLOBAL_RESOURCE;
			return false;
		}
	}

	/* Require a writable output or device-pointer buffer parameter. */
	if (param < 0 ||
	    (ctx->kernel->param_transport[param] != ACCEL_TRANSPORT_COPY_OUT &&
	     ctx->kernel->param_transport[param] != ACCEL_TRANSPORT_DEVICE_PTR)) {
		ctx->reason = ACCEL_REJECT_ACCESS;
		return false;
	}

	/* Record the write effect and emit the indexed assignment statement. */
	packed_type = ctx->kernel->param_packed_type[param];
	ctx->written[param] = true;
	ctx->kernel->param_effect[param] |= ACCEL_EFFECT_WRITE;
	accel_record_range(ctx, param, 0);
	ok = accel_put(ctx,
		       ctx->hlsl ? "%*sp%d[i] = " : "%*sp%d.words[i] = ",
		       indent,
		       "",
		       param);
	if (!ok)
		return false;

	ok = accel_emit_expr(ctx, stmt->rhs, packed_type);
	if (!ok)
		return false;

	ok = accel_put(ctx, ";\n");
	if (!ok)
		return false;

	/* Succeeded: emitted the store statement. */
	return true;
}

/* Reports whether an expression is a valid Boolean branch condition. */
static bool
accel_is_condition(
	struct hir_expr *expr)
{
	bool ok;

	/* Reject a null condition expression. */
	if (expr == NULL)
		return false;

	/* Validate relational and Boolean-combinator condition nodes. */
	switch (expr->type) {
	case HIR_EXPR_LT:
	case HIR_EXPR_LTE:
	case HIR_EXPR_GT:
	case HIR_EXPR_GTE:
	case HIR_EXPR_EQ:
	case HIR_EXPR_NEQ:
		return true;
	case HIR_EXPR_LAND:
	case HIR_EXPR_LOR:
		ok = accel_is_condition(expr->val.binary.expr[0]);
		if (!ok)
			return false;

		ok = accel_is_condition(expr->val.binary.expr[1]);
		if (!ok)
			return false;

		/* Succeeded: both operands are valid conditions. */
		return true;
	case HIR_EXPR_NOT:
		ok = accel_is_condition(expr->val.unary.expr);
		if (!ok)
			return false;

		/* Succeeded: the negated operand is a valid condition. */
		return true;
	default:
		return false;
	}
}

/* Reports whether an expression tree references the active loop counter. */
static bool
accel_expr_uses_counter(
	struct accel_emit *ctx,
	struct hir_expr *expr)
{
	bool is_counter;
	bool used;

	/* Treat a null expression as not referencing the counter. */
	if (expr == NULL)
		return false;

	/* Match direct occurrences of the loop counter symbol. */
	is_counter = accel_is_counter(ctx, expr);
	if (is_counter)
		return true;

	/* Recursively inspect unary and binary subexpressions. */
	switch (expr->type) {
	case HIR_EXPR_PAR:
	case HIR_EXPR_NEG:
	case HIR_EXPR_NOT:
		used = accel_expr_uses_counter(ctx, expr->val.unary.expr);
		if (!used)
			return false;

		/* Succeeded: the unary operand uses the loop counter. */
		return true;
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
	case HIR_EXPR_LAND:
	case HIR_EXPR_LOR:
	case HIR_EXPR_SUBSCR:
		used = accel_expr_uses_counter(ctx, expr->val.binary.expr[0]);
		if (used)
			return true;

		used = accel_expr_uses_counter(ctx, expr->val.binary.expr[1]);
		if (used)
			return true;

		/* Succeeded: neither binary operand uses the loop counter. */
		return false;
	default:
		return false;
	}
}

/* Extracts an integer constant value from a term expression. */
static bool
accel_int_literal(
	struct hir_expr *expr,
	int *value)
{
	/* Match only an integer literal term. */
	if (expr == NULL ||
	    expr->type != HIR_EXPR_TERM ||
	    expr->val.term.term == NULL ||
	    expr->val.term.term->type != HIR_TERM_INT)
		return false;

	/* Store the literal integer value for the caller. */
	*value = expr->val.term.term->val.i;

	/* Succeeded: extracted the integer literal. */
	return true;
}

/* Computes the minimum guaranteed loop counter index under a branch guard. */
static int
accel_condition_min_index(
	struct accel_emit *ctx,
	struct hir_expr *expr)
{
	struct hir_expr *left;
	struct hir_expr *right;
	int bound;
	int a;
	int b;
	bool left_is_counter;
	bool right_is_counter;
	bool left_is_int;
	bool right_is_int;

	/* Preserve the current minimum index when no condition is present. */
	if (expr == NULL)
		return ctx->min_index;

	/* Take the tighter lower bound across conjoined conditions. */
	if (expr->type == HIR_EXPR_LAND) {
		a = accel_condition_min_index(ctx, expr->val.binary.expr[0]);
		b = accel_condition_min_index(ctx, expr->val.binary.expr[1]);
		return a > b ? a : b;
	}

	/* Ignore non-relational conditions that do not constrain the counter. */
	if (expr->type != HIR_EXPR_LT &&
	    expr->type != HIR_EXPR_LTE &&
	    expr->type != HIR_EXPR_GT &&
	    expr->type != HIR_EXPR_GTE &&
	    expr->type != HIR_EXPR_EQ &&
	    expr->type != HIR_EXPR_NEQ)
		return ctx->min_index;

	/* Derive a lower bound when comparing the loop counter to a constant. */
	left = expr->val.binary.expr[0];
	right = expr->val.binary.expr[1];
	bound = ctx->min_index;
	left_is_counter = accel_is_counter(ctx, left);
	right_is_int = false;
	if (left_is_counter)
		right_is_int = accel_int_literal(right, &a);
	if (left_is_counter && right_is_int) {
		if (expr->type == HIR_EXPR_GT && a >= 0 && a < INT_MAX)
			bound = a + 1;
		else if (expr->type == HIR_EXPR_GTE && a >= 0)
			bound = a;
		else if (expr->type == HIR_EXPR_NEQ && a == 0)
			bound = 1;
	} else {
		left_is_int = accel_int_literal(left, &a);
		right_is_counter = false;
		if (left_is_int)
			right_is_counter = accel_is_counter(ctx, right);
		if (left_is_int && right_is_counter) {
			if (expr->type == HIR_EXPR_LT && a >= 0 && a < INT_MAX)
				bound = a + 1;
			else if (expr->type == HIR_EXPR_LTE && a >= 0)
				bound = a;
		}
	}

	/* Succeeded: return the tighter of the derived and inherited bounds. */
	return bound > ctx->min_index ? bound : ctx->min_index;
}

/* Emits a complete if/else-if/else chain and validates each branch body. */
static bool
accel_emit_if_chain(
	struct accel_emit *ctx,
	struct hir_block *block,
	int packed_type,
	int indent,
	int *statement_count)
{
	struct hir_block *chain;
	int old_min_index;
	int before_count;
	int condition_type;
	bool first;
	bool saw_else;
	bool valid_cond;
	bool uses_counter;
	bool ok;

	/* Walk each arm of the if/else chain in source order. */
	first = true;
	saw_else = false;
	chain = block;
	while (chain != NULL) {
		old_min_index = ctx->min_index;
		if (chain->val.if_.cond != NULL) {
			/* Reject conditions appearing after an else arm or with invalid ops. */
			if (saw_else) {
				ctx->reason = ACCEL_REJECT_BODY;
				return false;
			}
			valid_cond = accel_is_condition(chain->val.if_.cond);
			if (!valid_cond) {
				ctx->reason = ACCEL_REJECT_BODY;
				return false;
			}

			/* Emit the branch header and condition expression. */
			ok = accel_put(ctx,
				       first ? "%*sif (" : "%*s} else if (",
				       indent,
				       "");
			if (!ok)
				return false;

			uses_counter = accel_expr_uses_counter(ctx, chain->val.if_.cond);
			condition_type = uses_counter ? NOCT_PACKED_UINT32 : packed_type;
			ok = accel_emit_expr(ctx, chain->val.if_.cond, condition_type);
			if (!ok)
				return false;

			ok = accel_put(ctx, ") {\n");
			if (!ok)
				return false;

			/* Tighten the counter lower bound for the guarded branch body. */
			ctx->min_index = accel_condition_min_index(ctx, chain->val.if_.cond);
		} else {
			/* Require a single terminal else arm at the end of the chain. */
			if (first || chain->val.if_.chain_next != NULL) {
				ctx->reason = ACCEL_REJECT_BODY;
				return false;
			}

			ok = accel_put(ctx, "%*s} else {\n", indent, "");
			if (!ok)
				return false;

			saw_else = true;
		}

		/* Emit the branch body and require at least one store statement. */
		before_count = *statement_count;
		ok = accel_emit_blocks(ctx,
				       chain->val.if_.inner,
				       packed_type,
				       indent + 4,
				       statement_count);
		if (!ok)
			return false;

		ctx->min_index = old_min_index;
		if (*statement_count == before_count) {
			ctx->reason = ACCEL_REJECT_BODY;
			return false;
		}

		first = false;
		chain = chain->val.if_.chain_next;
	}

	/* Require a terminal else so all paths remain balanced. */
	if (!saw_else) {
		ctx->reason = ACCEL_REJECT_BODY;
		return false;
	}

	/* Close the final branch block. */
	ok = accel_put(ctx, "%*s}\n", indent, "");
	if (!ok)
		return false;

	/* Succeeded: emitted the complete if/else chain. */
	return true;
}

/* Emits a sequence of basic and conditional HIR blocks inside a kernel body. */
static bool
accel_emit_blocks(
	struct accel_emit *ctx,
	struct hir_block *block,
	int packed_type,
	int indent,
	int *statement_count)
{
	struct hir_stmt *stmt;
	bool ok;

	/* Emit each reachable block in the control-flow sequence. */
	while (block != NULL) {
		if (block->type == HIR_BLOCK_BASIC) {
			/* Emit every assignment statement in the basic block. */
			stmt = block->val.basic.stmt_list;
			while (stmt != NULL) {
				ok = accel_emit_stmt(ctx, stmt, indent);
				if (!ok)
					return false;

				(*statement_count)++;
				stmt = stmt->next;
			}
		} else if (block->type == HIR_BLOCK_IF) {
			/* Emit the conditional branch chain. */
			ok = accel_emit_if_chain(ctx,
						 block,
						 packed_type,
						 indent,
						 statement_count);
			if (!ok)
				return false;
		} else {
			ctx->reason = ACCEL_REJECT_BODY;
			return false;
		}

		/* Stop at blocks marked as control-flow terminators. */
		if (block->stop)
			break;

		block = block->succ;
	}

	/* Succeeded: emitted all blocks in this sequence. */
	return true;
}

/* Emits the body of a DOALL loop using the output buffer's packed type. */
static bool
accel_emit_body(
	struct accel_emit *ctx,
	int indent)
{
	uint32_t i;
	int packed_type;
	int statement_count;
	bool ok;

	/* Find the packed element type of the first writable buffer parameter. */
	packed_type = -1;
	for (i = 0; i < ctx->kernel->param_count; i++) {
		if (ctx->kernel->param_transport[i] == ACCEL_TRANSPORT_COPY_OUT ||
		    ctx->kernel->param_transport[i] == ACCEL_TRANSPORT_DEVICE_PTR) {
			packed_type = ctx->kernel->param_packed_type[i];
			break;
		}
	}

	/* Emit the loop body blocks and reject empty bodies. */
	statement_count = 0;
	ctx->min_index = 0;
	ok = accel_emit_blocks(ctx,
			       ctx->loop->val.for_.inner,
			       packed_type,
			       indent,
			       &statement_count);
	if (!ok)
		return false;

	if (statement_count == 0) {
		ctx->reason = ACCEL_REJECT_BODY;
		return false;
	}

	/* Succeeded: emitted the non-empty loop body. */
	return true;
}

/* Maps a packed Noct element type to its GLSL/HLSL scalar type name. */
static const char *
accel_glsl_type(
	int packed_type)
{
	/* Select the shader scalar type name for the packed element kind. */
	switch (packed_type) {
	case NOCT_PACKED_INT32:
		return "int";
	case NOCT_PACKED_UINT32:
		return "uint";
	case NOCT_PACKED_FLOAT32:
		return "float";
	default:
		return NULL;
	}
}

/* Validates a DOALL loop and emits its GLSL or HLSL compute shader source. */
static bool
accel_build_shader(
	struct accel_emit *ctx,
	struct accel_kernel *kernel,
	bool hlsl)
{
	struct hir_block *block;
	struct hir_expr *stop;
	uint32_t i;
	int stop_param;
	const char *type;
	const char *qualifier;
	const char *packed_name;
	struct hir_memory_catalog catalog;
	struct hir_loop_summary *summary;
	struct hir_doall_result doall;
	struct hir_local *local;
	bool is_zero;
	bool ok;

	/* Initialize the shader version and target language mode. */
	ctx->hlsl = hlsl;
	kernel->descriptor_version = 3;
	kernel->func_kind = NOCT_FUNC_ACCEL;

	/* Validate explicit function parameters and record their transport roles. */
	for (i = 0; i < ctx->func->val.func.param_count; i++) {
		kernel->param_type[i] = ctx->func->val.func.param_type[i];
		kernel->param_packed_type[i] = ctx->func->val.func.param_packed_type[i];
		kernel->param_transport[i] = ctx->func->val.func.param_accel_transport[i];
		kernel->param_access[i] = kernel->param_transport[i];
		kernel->param_effect[i] =
			kernel->param_transport[i] == ACCEL_TRANSPORT_COPY_IN ?
			ACCEL_EFFECT_READ :
			kernel->param_transport[i] == ACCEL_TRANSPORT_COPY_OUT ?
			ACCEL_EFFECT_WRITE : ACCEL_EFFECT_NONE;
		kernel->param_range[i].status =
			kernel->param_transport[i] == ACCEL_TRANSPORT_SCALAR ?
			ACCEL_RANGE_NOT_APPLICABLE : ACCEL_RANGE_COMPLETE;
		if (kernel->param_transport[i] == ACCEL_TRANSPORT_COPY_OUT)
			kernel->output_param = (int)i;
		if (kernel->param_transport[i] != ACCEL_TRANSPORT_SCALAR) {
			packed_name = accel_glsl_type(kernel->param_packed_type[i]);
			if (!ctx->func->val.func.param_restricted[i] ||
			    packed_name == NULL) {
				ctx->reason = ACCEL_REJECT_PARAMETER;
				return false;
			}
		} else if (kernel->param_type[i] != NOCT_VALUE_INT &&
			   kernel->param_type[i] != NOCT_VALUE_FLOAT) {
			ctx->reason = ACCEL_REJECT_PARAMETER;
			return false;
		}
	}

	/* Register local logical buffers as synthetic device-pointer bindings. */
	ctx->local_buffer_count = 0;
	local = ctx->func->val.func.local;
	while (local != NULL) {
		if (!local->is_parameter &&
		    local->storage_class == HIR_LOCAL_STORAGE_LOGICAL_BUFFER) {
			packed_name = accel_glsl_type(local->declared_packed_type);
			if (kernel->param_count >= NOCT_ARG_MAX ||
			    ctx->local_buffer_count >= NOCT_ARG_MAX ||
			    packed_name == NULL ||
			    local->initializer == NULL ||
			    local->initializer->type != HIR_EXPR_THISCALL ||
			    local->initializer->val.thiscall.arg_count != 1) {
				ctx->reason = ACCEL_REJECT_PARAMETER;
				return false;
			}

			ctx->local_buffer_symbol[ctx->local_buffer_count] = local->symbol;
			ctx->local_buffer_type[ctx->local_buffer_count] = local->declared_packed_type;
			ctx->local_buffer_length[ctx->local_buffer_count] =
				local->initializer->val.thiscall.arg[0];
			kernel->param_type[kernel->param_count] = NOCT_VALUE_PACKED;
			kernel->param_packed_type[kernel->param_count] = local->declared_packed_type;
			kernel->param_transport[kernel->param_count] = ACCEL_TRANSPORT_DEVICE_PTR;
			kernel->param_access[kernel->param_count] = ACCEL_TRANSPORT_DEVICE_PTR;
			kernel->param_effect[kernel->param_count] = ACCEL_EFFECT_NONE;
			kernel->param_range[kernel->param_count].status = ACCEL_RANGE_COMPLETE;
			kernel->param_count++;
			ctx->local_buffer_count++;
		}

		local = local->next;
	}

	/* Locate the single target loop when the caller did not supply one. */
	if (ctx->loop == NULL) {
		block = ctx->func->val.func.inner;
		while (block != NULL) {
			if (block->type == HIR_BLOCK_FOR) {
				if (ctx->loop != NULL) {
					ctx->reason = ACCEL_REJECT_LOOP_SHAPE;
					return false;
				}

				ctx->loop = block;
			} else if (block->type == HIR_BLOCK_BASIC &&
				   block->val.basic.stmt_list != NULL) {
				ctx->reason = ACCEL_REJECT_BODY;
				return false;
			}

			/* Stop at blocks marked as control-flow terminators. */
			if (block->stop)
				break;

			block = block->succ;
		}
	}

	/* Require a zero-based ranged loop. */
	if (ctx->loop == NULL || !ctx->loop->val.for_.is_ranged) {
		ctx->reason = ACCEL_REJECT_LOOP_SHAPE;
		return false;
	}
	is_zero = accel_is_int_zero(ctx->loop->val.for_.start);
	if (!is_zero) {
		ctx->reason = ACCEL_REJECT_LOOP_SHAPE;
		return false;
	}

	/* Validate the loop trip bound as an integer parameter or non-negative literal. */
	stop = ctx->loop->val.for_.stop;
	if (stop == NULL ||
	    stop->type != HIR_EXPR_TERM ||
	    (stop->val.term.term->type != HIR_TERM_SYMBOL &&
	     stop->val.term.term->type != HIR_TERM_INT)) {
		ctx->reason = ACCEL_REJECT_LOOP_SHAPE;
		return false;
	}
	if (stop->val.term.term->type == HIR_TERM_SYMBOL) {
		stop_param = accel_param_index(ctx, stop->val.term.term->val.symbol);
		if (stop_param < 0 ||
		    ctx->func->val.func.param_type[stop_param] != NOCT_VALUE_INT) {
			ctx->reason = ACCEL_REJECT_LOOP_SHAPE;
			return false;
		}

		kernel->dispatch_param = stop_param;
	} else {
		if (stop->val.term.term->val.i < 0) {
			ctx->reason = ACCEL_REJECT_LOOP_SHAPE;
			return false;
		}

		kernel->dispatch_param = -1;
	}

	/* Validate and summarize effects before choosing the launch strategy. */
	ctx->analysis_only = true;
	ok = accel_emit_body(ctx, 4);
	if (!ok)
		return false;

	/* Verify DOALL independence via the HIR parallel loop analyzer. */
	ctx->analysis_only = false;
	ok = hir_memory_catalog_build_accel(ctx->func, &catalog);
	if (!ok)
		return false;

	ok = hir_loop_analyze(ctx->func, ctx->loop, &catalog, &summary);
	if (!ok)
		return false;

	ok = hir_doall_classify(summary, &doall);
	if (!ok) {
		hir_loop_summary_free(summary);
		return false;
	}
	hir_loop_summary_free(summary);
	if (doall.classification != HIR_PAR_CLASS_DOALL) {
		ctx->reason = ACCEL_REJECT_ACCESS;
		return false;
	}
	kernel->parallel_mode = ACCEL_PARALLEL_DOALL;

	/* Emit the shader language header and workgroup size declaration. */
	if (hlsl) {
		ok = accel_put(ctx, "// Noct HLSL SM 5.1\n");
	} else {
		ok = accel_put(ctx,
			       "#version 450\n"
			       "layout(local_size_x = %d, local_size_y = 1, local_size_z = 1) in;\n",
			       kernel->parallel_mode == ACCEL_PARALLEL_DOALL ? 64 : 1);
	}
	if (!ok)
		return false;

	/* Emit storage buffer bindings for all non-scalar parameters. */
	for (i = 0; i < kernel->param_count; i++) {
		if (kernel->param_transport[i] == ACCEL_TRANSPORT_SCALAR)
			continue;

		type = accel_glsl_type(kernel->param_packed_type[i]);
		if (hlsl) {
			ok = accel_put(ctx,
				       "RWStructuredBuffer<%s> p%u : register(u%u);\n",
				       type,
				       i,
				       i);
		} else {
			qualifier = kernel->param_transport[i] == ACCEL_TRANSPORT_COPY_IN ?
				"readonly" :
				kernel->param_transport[i] == ACCEL_TRANSPORT_COPY_OUT ?
				"writeonly" : "";
			ok = accel_put(ctx,
				       "layout(set = 0, binding = %u, std430) %s buffer P%u { %s words[]; } p%u;\n",
				       i,
				       qualifier,
				       i,
				       type,
				       i);
		}

		if (!ok)
			return false;
	}

	/* Emit the push-constant / cbuffer header. */
	ok = accel_put(ctx,
		       hlsl ?
		       "cbuffer NoctPush : register(b0) {\n"
		       "    uint element_count;\n"
		       "    uint dispatch_stride;\n" :
		       "layout(push_constant) uniform PushConstants {\n"
		       "    uint element_count;\n");
	if (!ok)
		return false;

	/* Emit scalar push-constant fields. */
	for (i = 0; i < kernel->param_count; i++) {
		if (kernel->param_transport[i] != ACCEL_TRANSPORT_SCALAR)
			continue;

		type = kernel->param_type[i] == NOCT_VALUE_FLOAT ? "float" : "int";
		ok = accel_put(ctx,
			       hlsl ? "    %s pc_p%u;\n" : "    %s p%u;\n",
			       type,
			       i);
		if (!ok)
			return false;
	}

	/* Emit the entry point signature and grid-stride dispatch loop. */
	ok = accel_put(ctx,
		       hlsl ?
		       "};\n[numthreads(64, 1, 1)]\n"
		       "void main(uint3 dispatch_id : SV_DispatchThreadID) {\n" :
		       "} pc;\nvoid main() {\n");
	if (!ok)
		return false;

	ok = accel_put(ctx,
		       hlsl ?
		       "    uint i = dispatch_id.x;\n"
		       "    uint stride = dispatch_stride;\n"
		       "    for (; i < element_count; i += stride) {\n" :
		       "    uint i = gl_GlobalInvocationID.x;\n"
		       "    uint stride = gl_NumWorkGroups.x * gl_WorkGroupSize.x;\n"
		       "    for (; i < pc.element_count; i += stride) {\n");
	if (!ok)
		return false;

	/* Emit the validated loop body and close the shader function. */
	ok = accel_emit_body(ctx, 8);
	if (!ok)
		return false;

	ok = accel_put(ctx, "    }\n}\n");
	if (!ok)
		return false;

	/* Succeeded: emitted the complete compute shader source. */
	return true;
}

/* Returns the byte width of a packed accelerator element type. */
static int
accel_element_width(
	int packed_type)
{
	/* All supported packed scalar element types are 32-bit words. */
	if (packed_type == NOCT_PACKED_INT32 ||
	    packed_type == NOCT_PACKED_UINT32 ||
	    packed_type == NOCT_PACKED_FLOAT32)
		return 4;

	/* Succeeded: unsupported element type has zero width. */
	return 0;
}

/* Reports whether a statement list declares only local logical buffers. */
static bool
accel_is_local_buffer_prologue(
	struct hir_block *func,
	struct hir_stmt *stmt)
{
	struct hir_local *local;

	/* Verify that every statement in the block initializes a local logical buffer. */
	while (stmt != NULL) {
		local = func->val.func.local;
		while (local != NULL) {
			if (local->declaration_stmt == stmt &&
			    !local->is_parameter &&
			    local->storage_class == HIR_LOCAL_STORAGE_LOGICAL_BUFFER)
				break;

			local = local->next;
		}

		if (local == NULL)
			return false;

		stmt = stmt->next;
	}

	/* Succeeded: all statements belong to local logical-buffer declarations. */
	return true;
}

/* Reports whether trailing statements after a DOSUM publication are zero-initialized scalar declarations. */
static bool
accel_is_reduction_decl_tail(
	struct hir_block *func,
	struct hir_stmt *stmt)
{
	struct hir_local *local;
	const struct hir_expr *initializer;
	const struct hir_term *term;

	/* Verify that each trailing statement is a zero-initialized scalar var declaration. */
	while (stmt != NULL) {
		local = func->val.func.local;
		while (local != NULL) {
			if (local->declaration_stmt == stmt &&
			    local->declaration_kind == HIR_LOCAL_DECL_VAR)
				break;

			local = local->next;
		}

		if (local == NULL ||
		    (local->declared_scalar_kind != HIR_DECL_SCALAR_INT32 &&
		     local->declared_scalar_kind != HIR_DECL_SCALAR_UINT32 &&
		     local->declared_scalar_kind != HIR_DECL_SCALAR_FLOAT32))
			return false;

		initializer = local->initializer;
		if (initializer == NULL ||
		    initializer->type != HIR_EXPR_TERM ||
		    initializer->val.term.term == NULL)
			return false;

		term = initializer->val.term.term;
		if ((term->type != HIR_TERM_INT || term->val.i != 0) &&
		    (term->type != HIR_TERM_FLOAT || term->val.f != 0.0f))
			return false;

		stmt = stmt->next;
	}

	/* Succeeded: all trailing statements are valid reduction declarations. */
	return true;
}

/* Builds and validates the multi-step accelerator program descriptor for DOALL kernels. */
static bool
accel_build_program(
	struct hir_block *func,
	struct accel_kernel **outer_kernel,
	struct hir_block **loop,
	uint32_t kernel_count)
{
	struct accel_program *program;
	struct accel_kernel *internal;
	struct accel_buffer_desc *buffer;
	struct accel_program_step *step;
	int buffer_map[NOCT_ARG_MAX];
	int expr_map[NOCT_ARG_MAX];
	uint32_t buffer_count;
	uint32_t expr_count;
	uint32_t i;
	uint32_t k;
	unsigned int aggregate_effect;
	unsigned int effect;
	struct hir_local *local;
	uint32_t local_index;
	int param_index;
	int length_param;
	int match;
	const struct hir_expr *length_expr;
	const char *length_symbol;
	const struct hir_expr *stop_expr;
	bool defined;
	bool ok;
	char error[128];

	/* Allocate the top-level program descriptor. */
	program = noct_calloc(1, sizeof(*program));
	if (program == NULL)
		return false;

	/* Initialize metadata and allocate descriptor arrays. */
	program->descriptor_version = ACCEL_PROGRAM_VERSION;
	program->name = noct_strdup(func->val.func.name);
	program->source_name = noct_strdup(func->val.func.file_name);
	program->source_line = outer_kernel[0]->source_line;
	program->outer_param_count = func->val.func.param_count;
	program->expr = noct_calloc(ACCEL_PROGRAM_MAX_EXPRS, sizeof(*program->expr));
	program->buffer = noct_calloc(ACCEL_PROGRAM_MAX_BUFFERS, sizeof(*program->buffer));
	program->kernel = noct_calloc(kernel_count, sizeof(*program->kernel));
	program->step = noct_calloc(kernel_count, sizeof(*program->step));
	if (program->name == NULL ||
	    program->source_name == NULL ||
	    program->expr == NULL ||
	    program->buffer == NULL ||
	    program->kernel == NULL ||
	    program->step == NULL)
		goto failed;

	/* Initialize parameter-to-buffer and parameter-to-expression maps. */
	buffer_count = 0;
	expr_count = 0;
	for (i = 0; i < NOCT_ARG_MAX; i++) {
		buffer_map[i] = -1;
		expr_map[i] = -1;
	}

	/* Register explicit function parameters as scalar expressions or buffer descriptors. */
	for (i = 0; i < func->val.func.param_count; i++) {
		aggregate_effect = 0;
		for (k = 0; k < kernel_count; k++)
			aggregate_effect |= outer_kernel[k]->param_effect[i];
		program->outer_param_effect[i] = aggregate_effect;
		program->outer_param_range[i] = outer_kernel[0]->param_range[i];
		for (k = 1; k < kernel_count; k++) {
			if (outer_kernel[k]->param_range[i].has_access) {
				if (!program->outer_param_range[i].has_access ||
				    outer_kernel[k]->param_range[i].min_offset <
				    program->outer_param_range[i].min_offset)
					program->outer_param_range[i].min_offset =
						outer_kernel[k]->param_range[i].min_offset;
				if (!program->outer_param_range[i].has_access ||
				    outer_kernel[k]->param_range[i].max_offset >
				    program->outer_param_range[i].max_offset)
					program->outer_param_range[i].max_offset =
						outer_kernel[k]->param_range[i].max_offset;
				program->outer_param_range[i].has_access = true;
			}
		}

		/* Map scalar arguments directly to scalar expression slots. */
		if (outer_kernel[0]->param_transport[i] == ACCEL_TRANSPORT_SCALAR) {
			expr_map[i] = (int)expr_count;
			program->expr[expr_count].op = ACCEL_EXPR_SCALAR_ARG;
			program->expr[expr_count].ref = (int)i;
			expr_count++;
			continue;
		}

		/* Create a buffer descriptor for non-scalar parameters. */
		buffer_map[i] = (int)buffer_count;
		buffer = &program->buffer[buffer_count];
		buffer->id = (int)buffer_count;
		buffer->name = noct_strdup(func->val.func.param_name[i]);
		if (buffer->name == NULL)
			goto failed;

		buffer->source_line = outer_kernel[0]->source_line;
		buffer->outer_param = (int)i;
		buffer->element_kind = outer_kernel[0]->param_packed_type[i];
		buffer->element_width = accel_element_width(buffer->element_kind);
		buffer->length_expr = (int)expr_count;
		buffer->read_start_expr = -1;
		buffer->read_end_expr = -1;
		buffer->write_start_expr = -1;
		buffer->write_end_expr = -1;
		buffer->first_step = 0;
		buffer->last_step = 0;
		buffer->initially_defined = (aggregate_effect & ACCEL_EFFECT_READ) != 0;
		buffer->upload = aggregate_effect != ACCEL_EFFECT_WRITE &&
			outer_kernel[0]->param_transport[i] != ACCEL_TRANSPORT_DEVICE_PTR;
		buffer->download = (aggregate_effect & ACCEL_EFFECT_WRITE) != 0 &&
			outer_kernel[0]->param_transport[i] != ACCEL_TRANSPORT_DEVICE_PTR;
		if (outer_kernel[0]->param_transport[i] == ACCEL_TRANSPORT_COPY_IN)
			buffer->origin = ACCEL_BUFFER_HOST_IN;
		else if (outer_kernel[0]->param_transport[i] == ACCEL_TRANSPORT_COPY_OUT)
			buffer->origin = ACCEL_BUFFER_HOST_OUT;
		else
			buffer->origin = ACCEL_BUFFER_DEVICE_PTR;
		program->expr[expr_count].op = ACCEL_EXPR_BUFFER_LENGTH;
		program->expr[expr_count].ref = (int)buffer_count;
		expr_count++;
		buffer_count++;
	}

	/* Register local logical buffers and validate their write-before-read lifetimes. */
	local_index = 0;
	local = func->val.func.local;
	while (local != NULL) {
		if (local->is_parameter ||
		    local->storage_class != HIR_LOCAL_STORAGE_LOGICAL_BUFFER) {
			local = local->next;
			continue;
		}

		param_index = (int)(func->val.func.param_count + local_index);
		if (param_index >= NOCT_ARG_MAX ||
		    buffer_count >= ACCEL_PROGRAM_MAX_BUFFERS)
			goto failed;

		aggregate_effect = 0;
		for (k = 0; k < kernel_count; k++)
			aggregate_effect |= outer_kernel[k]->param_effect[param_index];
		buffer_map[param_index] = (int)buffer_count;
		buffer = &program->buffer[buffer_count];
		buffer->id = (int)buffer_count;
		buffer->name = noct_strdup(local->symbol);
		if (buffer->name == NULL)
			goto failed;

		buffer->source_line = local->declaration_line;
		buffer->origin = ACCEL_BUFFER_LOCAL;
		buffer->outer_param = -1;
		buffer->element_kind = local->declared_packed_type;
		buffer->element_width = accel_element_width(buffer->element_kind);
		length_expr = outer_kernel[0]->param_count > (uint32_t)param_index ?
			local->initializer->val.thiscall.arg[0] : NULL;
		length_symbol = length_expr != NULL &&
			length_expr->type == HIR_EXPR_TERM &&
			length_expr->val.term.term->type == HIR_TERM_SYMBOL ?
			length_expr->val.term.term->val.symbol : NULL;
		length_param = -1;
		if (length_symbol != NULL) {
			for (i = 0; i < func->val.func.param_count; i++) {
				match = strcmp(func->val.func.param_name[i], length_symbol);
				if (match == 0) {
					length_param = (int)i;
					break;
				}
			}
		}

		if (length_param >= 0 && expr_map[length_param] >= 0) {
			buffer->length_expr = expr_map[length_param];
		} else if (length_expr != NULL &&
			   length_expr->type == HIR_EXPR_TERM &&
			   length_expr->val.term.term->type == HIR_TERM_INT) {
			if (expr_count >= ACCEL_PROGRAM_MAX_EXPRS)
				goto failed;

			buffer->length_expr = (int)expr_count;
			program->expr[expr_count].op = ACCEL_EXPR_CONST;
			program->expr[expr_count].value = length_expr->val.term.term->val.i;
			expr_count++;
		} else {
			goto failed;
		}

		buffer->read_start_expr = -1;
		buffer->read_end_expr = -1;
		buffer->write_start_expr = -1;
		buffer->write_end_expr = -1;
		buffer->first_step = -1;
		buffer->last_step = -1;
		defined = false;
		for (k = 0; k < kernel_count; k++) {
			effect = outer_kernel[k]->param_effect[param_index];
			if (effect == ACCEL_EFFECT_NONE)
				continue;

			if (buffer->first_step < 0)
				buffer->first_step = (int)k;
			buffer->last_step = (int)k;
			if ((effect & ACCEL_EFFECT_READ) != 0 && !defined)
				goto failed;
			if ((effect & ACCEL_EFFECT_WRITE) != 0) {
				if (length_param < 0 ||
				    outer_kernel[k]->dispatch_param != length_param)
					goto failed;

				defined = true;
			}
		}

		buffer->initially_defined = false;
		buffer->upload = false;
		buffer->download = false;
		buffer_count++;
		local_index++;
		local = local->next;
	}

	/* Clone each outer kernel into an internal GPU step and bind its arguments. */
	program->expr_count = expr_count;
	program->buffer_count = buffer_count;
	for (k = 0; k < kernel_count; k++) {
		internal = accel_kernel_clone(outer_kernel[k]);
		if (internal == NULL)
			goto failed;

		internal->func_kind = NOCT_FUNC_GPU;
		for (i = 0; i < internal->param_count; i++) {
			if (internal->param_transport[i] != ACCEL_TRANSPORT_SCALAR) {
				internal->param_transport[i] = ACCEL_TRANSPORT_DEVICE_PTR;
				internal->param_access[i] = ACCEL_TRANSPORT_DEVICE_PTR;
			}
		}

		program->kernel[k] = internal;
		program->kernel_count++;
		step = &program->step[k];
		step->kind = ACCEL_STEP_DOALL_DISPATCH;
		step->source_line = outer_kernel[k]->source_line;
		step->kernel = (int)k;
		stop_expr = loop[k]->val.for_.stop;
		if (outer_kernel[k]->dispatch_param >= 0) {
			step->trip_expr = expr_map[outer_kernel[k]->dispatch_param];
		} else if (stop_expr != NULL &&
			   stop_expr->type == HIR_EXPR_TERM &&
			   stop_expr->val.term.term->type == HIR_TERM_INT &&
			   expr_count < ACCEL_PROGRAM_MAX_EXPRS) {
			step->trip_expr = (int)expr_count;
			program->expr[expr_count].op = ACCEL_EXPR_CONST;
			program->expr[expr_count].value = stop_expr->val.term.term->val.i;
			expr_count++;
			program->expr_count = expr_count;
		} else {
			goto failed;
		}

		step->block_size = 64;
		step->binding_count = outer_kernel[k]->param_count;
		for (i = 0; i < outer_kernel[k]->param_count; i++) {
			step->binding[i].kernel_param = (int)i;
			if (outer_kernel[k]->param_transport[i] == ACCEL_TRANSPORT_SCALAR) {
				step->binding[i].kind = ACCEL_BIND_SCALAR_EXPR;
				step->binding[i].value = expr_map[i];
			} else {
				step->binding[i].kind = ACCEL_BIND_BUFFER;
				step->binding[i].value = buffer_map[i];
			}
		}
	}

	/* Validate the completed program descriptor and attach it to the function. */
	program->step_count = kernel_count;
	ok = accel_program_validate(program, error, sizeof(error));
	if (!ok)
		goto failed;

	func->val.func.accel_program = program;

	/* Succeeded: built and attached the DOALL program descriptor. */
	return true;

failed:
	accel_program_free(program);
	return false;
}

/* Builds and finalizes a single DOALL prefix kernel for a DOSUM program. */
static struct accel_kernel *
accel_build_doall_kernel(
	struct hir_block *func,
	struct hir_block *loop,
	const char *name)
{
	struct accel_kernel *kernel;
	struct accel_emit ctx;
	char error[128];
	bool ok;

	/* Allocate and initialize the prefix kernel descriptor. */
	kernel = noct_calloc(1, sizeof(*kernel));
	if (kernel == NULL)
		return NULL;

	kernel->output_param = -1;
	kernel->dispatch_param = -1;
	kernel->param_count = func->val.func.param_count;
	kernel->name = noct_strdup(name);
	kernel->source_name = noct_strdup(func->val.func.file_name);
	if (kernel->name == NULL || kernel->source_name == NULL) {
		accel_kernel_free(kernel);
		return NULL;
	}

	/* Emit and finalize the GLSL shader for the prefix loop. */
	memset(&ctx, 0, sizeof(ctx));
	ctx.func = func;
	ctx.loop = loop;
	ctx.kernel = kernel;
	(void)accel_build_shader(&ctx, kernel, false);
	if (ctx.reason != ACCEL_REJECT_NONE) {
		accel_kernel_free(kernel);
		return NULL;
	}

	kernel->eligible = true;
	kernel->source_line = loop->line;
	ok = gpu_ir_finalize_kernel(kernel, ctx.text, ctx.size, error, sizeof(error));
	if (!ok) {
		accel_kernel_free(kernel);
		return NULL;
	}

	/* Reset per-pass state and emit the matching HLSL shader. */
	memset(&ctx, 0, sizeof(ctx));
	ctx.func = func;
	ctx.loop = loop;
	ctx.kernel = kernel;
	kernel->param_count = func->val.func.param_count;
	kernel->output_param = -1;
	kernel->dispatch_param = -1;
	memset(kernel->param_effect, 0, sizeof(kernel->param_effect));
	memset(kernel->param_range, 0, sizeof(kernel->param_range));
	ok = accel_build_shader(&ctx, kernel, true);
	if (!ok) {
		accel_kernel_free(kernel);
		return NULL;
	}

	ok = accel_store_hlsl(kernel, ctx.text, ctx.size);
	if (!ok) {
		accel_kernel_free(kernel);
		return NULL;
	}

	/* Succeeded: return the finalized DOALL prefix kernel. */
	return kernel;
}

/* Builds the initial map kernel and the reusable fold kernel for one DOSUM loop. */
static int
accel_try_build_dosum_at(
	struct hir_block *func,
	bool accel_info,
	uint32_t target_index,
	bool reuse_program)
{
	struct hir_block *block;
	struct hir_block *loop;
	struct hir_block *all_loop[ACCEL_PROGRAM_MAX_KERNELS];
	struct hir_block *loop_list[ACCEL_PROGRAM_MAX_KERNELS];
	struct accel_kernel *prefix_kernel[ACCEL_PROGRAM_MAX_KERNELS];
	struct hir_stmt *post;
	struct hir_expr *post_base;
	const char *post_symbol;
	struct hir_memory_catalog catalog;
	struct hir_loop_summary *summary;
	struct hir_loop_summary *candidate_summary;
	struct hir_dosum_result dosum;
	struct hir_dosum_result candidate_dosum;
	struct hir_local *local;
	struct accel_kernel *map_kernel;
	struct accel_kernel *fold_kernel;
	struct accel_kernel *shell;
	struct accel_program *program;
	struct accel_kernel **new_kernel;
	struct accel_program_step *new_step;
	struct accel_program_step *reduction_step;
	struct accel_buffer_desc *bd;
	struct accel_emit ctx;
	const char *type;
	const char *zero;
	const char *pt;
	const char *type_label;
	uint32_t i;
	uint32_t k;
	uint32_t loop_count;
	uint32_t prefix_count;
	uint32_t dosum_step_index;
	uint32_t reduction_count;
	uint32_t local_count;
	uint32_t scratch_param;
	uint32_t output_param;
	uint32_t expr_count;
	uint32_t buffer_count;
	uint32_t base_kernel_count;
	uint32_t base_step_count;
	uint32_t map_kernel_index;
	int expr_map[NOCT_ARG_MAX];
	int buffer_map[NOCT_ARG_MAX];
	int trip_expr;
	int scratch_length_expr;
	int match;
	bool tail_ok;
	bool ok;
	char name[256];
	char error[128];

	/* Initialize local pointers and cleanup state before collecting loops. */
	memset(prefix_kernel, 0, sizeof(prefix_kernel));
	error[0] = '\0';
	map_kernel = NULL;
	fold_kernel = NULL;
	shell = NULL;
	program = NULL;
	loop = NULL;
	summary = NULL;
	loop_count = 0;

	/* Collect all top-level loops in the function body. */
	block = func->val.func.inner;
	while (block != NULL) {
		if (block->type == HIR_BLOCK_FOR) {
			if (loop_count >= ACCEL_PROGRAM_MAX_KERNELS)
				return 0;

			all_loop[loop_count++] = block;
		}

		/* Stop at blocks marked as control-flow terminators. */
		if (block->stop)
			break;

		block = block->succ;
	}
	if (loop_count == 0)
		return 0;

	/* Build the memory catalog and classify each loop as DOALL or DOSUM. */
	ok = hir_memory_catalog_build_accel(func, &catalog);
	if (!ok)
		return 0;

	prefix_count = 0;
	dosum_step_index = 0;
	reduction_count = 0;
	for (k = 0; k < loop_count; k++) {
		candidate_summary = NULL;
		ok = hir_loop_analyze(func, all_loop[k], &catalog, &candidate_summary);
		if (!ok)
			return -1;

		ok = hir_dosum_classify(candidate_summary, &candidate_dosum);
		if (!ok) {
			hir_loop_summary_free(candidate_summary);
			return -1;
		}

		if (candidate_dosum.classification == HIR_PAR_CLASS_DOSUM) {
			if (reduction_count == target_index) {
				loop = all_loop[k];
				summary = candidate_summary;
				dosum = candidate_dosum;
				dosum_step_index = prefix_count + target_index;
			} else {
				hir_loop_summary_free(candidate_summary);
			}

			reduction_count++;
		} else {
			loop_list[prefix_count++] = all_loop[k];
			hir_loop_summary_free(candidate_summary);
		}
	}

	/* Return zero when no further DOSUM loop exists at target_index. */
	if (loop == NULL)
		return 0;

	/* Publish each reduction through the immediately following element zero. */
	post = loop->succ != NULL && loop->succ->type == HIR_BLOCK_BASIC ?
		loop->succ->val.basic.stmt_list : NULL;
	if (post == NULL) {
		hir_loop_summary_free(summary);
		return target_index == 0 ? 0 : -1;
	}

	tail_ok = accel_is_reduction_decl_tail(func, post->next);
	if (!tail_ok ||
	    post->lhs == NULL ||
	    post->lhs->type != HIR_EXPR_SUBSCR ||
	    post->rhs == NULL ||
	    post->rhs->type != HIR_EXPR_TERM ||
	    post->rhs->val.term.term->type != HIR_TERM_SYMBOL) {
		hir_loop_summary_free(summary);
		return target_index == 0 ? 0 : -1;
	}

	match = strcmp(post->rhs->val.term.term->val.symbol, dosum.accumulator_symbol);
	if (match != 0 ||
	    post->lhs->val.binary.expr[1]->type != HIR_EXPR_TERM ||
	    post->lhs->val.binary.expr[1]->val.term.term->type != HIR_TERM_INT ||
	    post->lhs->val.binary.expr[1]->val.term.term->val.i != 0) {
		hir_loop_summary_free(summary);
		return target_index == 0 ? 0 : -1;
	}

	/* Locate the output buffer parameter receiving the reduced scalar. */
	post_base = post->lhs->val.binary.expr[0];
	post_symbol = post_base != NULL &&
		post_base->type == HIR_EXPR_TERM &&
		post_base->val.term.term->type == HIR_TERM_SYMBOL ?
		post_base->val.term.term->val.symbol : NULL;
	output_param = NOCT_ARG_MAX;
	for (i = 0; i < func->val.func.param_count; i++) {
		if (post_symbol != NULL) {
			match = strcmp(func->val.func.param_name[i], post_symbol);
			if (match == 0)
				output_param = i;
		}
	}

	/* Verify output parameter transport and matching reduction scalar type. */
	if (output_param >= func->val.func.param_count ||
	    (func->val.func.param_accel_transport[output_param] != ACCEL_TRANSPORT_COPY_OUT &&
	     func->val.func.param_accel_transport[output_param] != ACCEL_TRANSPORT_DEVICE_PTR)) {
		hir_loop_summary_free(summary);
		return target_index == 0 ? 0 : -1;
	}
	if ((dosum.value_type == HIR_DECL_SCALAR_INT32 &&
	     func->val.func.param_packed_type[output_param] != NOCT_PACKED_INT32) ||
	    (dosum.value_type == HIR_DECL_SCALAR_UINT32 &&
	     func->val.func.param_packed_type[output_param] != NOCT_PACKED_UINT32) ||
	    (dosum.value_type == HIR_DECL_SCALAR_FLOAT32 &&
	     func->val.func.param_packed_type[output_param] != NOCT_PACKED_FLOAT32)) {
		hir_loop_summary_free(summary);
		return target_index == 0 ? 0 : -1;
	}

	/* Resolve shader type and additive identity literal for the reduction. */
	type = accel_glsl_type(func->val.func.param_packed_type[output_param]);
	if (type == NULL) {
		hir_loop_summary_free(summary);
		return target_index == 0 ? 0 : -1;
	}
	zero = strcmp(type, "float") == 0 ? "0.0" :
		strcmp(type, "uint") == 0 ? "uint(0)" : "int(0)";

	/* Lower non-DOSUM prefix loops into DOALL kernels on the first pass. */
	for (k = 0; !reuse_program && k < prefix_count; k++) {
		snprintf(name, sizeof(name), "%s$doall%u", func->val.func.name, (unsigned int)k);
		prefix_kernel[k] = accel_build_doall_kernel(func, loop_list[k], name);
		if (prefix_kernel[k] == NULL) {
#ifdef DEBUG_DUMP
			printf("ACCEL: DOSUM DOALL kernel %u failed at line %d\n",
			       (unsigned int)k,
			       loop_list[k]->line);
#endif
			goto failed;
		}
	}

	/* Allocate the map kernel, fold kernel, and program descriptors. */
	map_kernel = noct_calloc(1, sizeof(*map_kernel));
	fold_kernel = noct_calloc(1, sizeof(*fold_kernel));
	program = noct_calloc(1, sizeof(*program));
	if (map_kernel == NULL || fold_kernel == NULL || program == NULL)
		goto failed;

	/* Initialize the map kernel metadata and explicit parameter bindings. */
	snprintf(name,
		 sizeof(name),
		 "%s$dosum%u_map",
		 func->val.func.name,
		 (unsigned int)target_index);
	map_kernel->name = noct_strdup(name);
	map_kernel->source_name = noct_strdup(func->val.func.file_name);
	map_kernel->descriptor_version = 3;
	map_kernel->func_kind = NOCT_FUNC_GPU;
	map_kernel->eligible = true;
	map_kernel->parallel_mode = ACCEL_PARALLEL_DOALL;
	map_kernel->source_line = loop->line;
	map_kernel->dispatch_param = -1;
	map_kernel->output_param = -1;
	map_kernel->param_count = func->val.func.param_count;
	if (map_kernel->name == NULL || map_kernel->source_name == NULL)
		goto failed;

	for (i = 0; i < func->val.func.param_count; i++) {
		map_kernel->param_type[i] = func->val.func.param_type[i];
		map_kernel->param_packed_type[i] = func->val.func.param_packed_type[i];
		map_kernel->param_transport[i] = func->val.func.param_accel_transport[i];
		map_kernel->param_access[i] = map_kernel->param_transport[i];
		map_kernel->param_range[i].status =
			map_kernel->param_transport[i] == ACCEL_TRANSPORT_SCALAR ?
			ACCEL_RANGE_NOT_APPLICABLE : ACCEL_RANGE_COMPLETE;
	}

	/* Resolve the symbolic dispatch trip-count parameter for the DOSUM loop. */
	if (loop->val.for_.stop == NULL ||
	    loop->val.for_.stop->type != HIR_EXPR_TERM ||
	    loop->val.for_.stop->val.term.term->type != HIR_TERM_SYMBOL)
		goto failed;

	for (i = 0; i < func->val.func.param_count; i++) {
		match = strcmp(func->val.func.param_name[i],
			       loop->val.for_.stop->val.term.term->val.symbol);
		if (match == 0)
			map_kernel->dispatch_param = (int)i;
	}
	if (map_kernel->dispatch_param < 0)
		goto failed;

	/* Append local logical buffers and the partial-sum scratch output parameter. */
	memset(&ctx, 0, sizeof(ctx));
	ctx.func = func;
	ctx.loop = loop;
	ctx.kernel = map_kernel;
	local_count = 0;
	local = func->val.func.local;
	while (local != NULL) {
		if (!local->is_parameter &&
		    local->storage_class == HIR_LOCAL_STORAGE_LOGICAL_BUFFER) {
			if (map_kernel->param_count >= NOCT_ARG_MAX ||
			    local_count >= NOCT_ARG_MAX)
				goto failed;

			ctx.local_buffer_symbol[local_count] = local->symbol;
			ctx.local_buffer_type[local_count] = local->declared_packed_type;
			ctx.local_buffer_length[local_count] =
				local->initializer->val.thiscall.arg[0];
			map_kernel->param_type[map_kernel->param_count] = NOCT_VALUE_PACKED;
			map_kernel->param_packed_type[map_kernel->param_count] =
				local->declared_packed_type;
			map_kernel->param_transport[map_kernel->param_count] =
				ACCEL_TRANSPORT_DEVICE_PTR;
			map_kernel->param_access[map_kernel->param_count] =
				ACCEL_TRANSPORT_DEVICE_PTR;
			map_kernel->param_range[map_kernel->param_count].status =
				ACCEL_RANGE_COMPLETE;
			map_kernel->param_count++;
			local_count++;
		}

		local = local->next;
	}

	ctx.local_buffer_count = local_count;
	scratch_param = map_kernel->param_count;
	if (scratch_param >= NOCT_ARG_MAX)
		goto failed;

	map_kernel->param_type[scratch_param] = NOCT_VALUE_PACKED;
	map_kernel->param_packed_type[scratch_param] =
		func->val.func.param_packed_type[output_param];
	map_kernel->param_transport[scratch_param] = ACCEL_TRANSPORT_DEVICE_PTR;
	map_kernel->param_access[scratch_param] = ACCEL_TRANSPORT_DEVICE_PTR;
	map_kernel->param_effect[scratch_param] = ACCEL_EFFECT_WRITE;
	map_kernel->param_count++;

	/* Emit the GLSL map-and-reduce shader for the DOSUM loop. */
	ok = accel_put(&ctx, "#version 450\nlayout(local_size_x = 64) in;\n");
	if (!ok)
		goto failed;

	for (i = 0; i < scratch_param; i++) {
		if (map_kernel->param_transport[i] == ACCEL_TRANSPORT_SCALAR)
			continue;

		pt = accel_glsl_type(map_kernel->param_packed_type[i]);
		if (pt == NULL)
			goto failed;

		ok = accel_put(&ctx,
			       "layout(set=0,binding=%u,std430) buffer P%u { %s words[]; } p%u;\n",
			       i,
			       i,
			       pt,
			       i);
		if (!ok)
			goto failed;
	}

	ok = accel_put(&ctx,
		       "layout(set=0,binding=%u,std430) writeonly buffer PR { %s words[]; } pr;\n"
		       "layout(push_constant) uniform PushConstants { uint element_count;\n",
		       scratch_param,
		       type);
	if (!ok)
		goto failed;

	for (i = 0; i < func->val.func.param_count; i++) {
		if (map_kernel->param_transport[i] == ACCEL_TRANSPORT_SCALAR) {
			ok = accel_put(&ctx,
				       "    %s p%u;\n",
				       map_kernel->param_type[i] == NOCT_VALUE_FLOAT ? "float" : "int",
				       i);
			if (!ok)
				goto failed;
		}
	}

	ok = accel_put(&ctx,
		       "} pc;\nshared %s partial[64];\nvoid main(){\n"
		       " uint lid=gl_LocalInvocationID.x; uint gid=gl_GlobalInvocationID.x;\n"
		       " %s value=%s; if(gid<pc.element_count){ uint i=gid; value=",
		       type,
		       type,
		       zero);
	if (!ok)
		goto failed;

	ok = accel_emit_expr(&ctx,
			     (struct hir_expr *)dosum.mapped_expr,
			     func->val.func.param_packed_type[output_param]);
	if (!ok)
		goto failed;

	ok = accel_put(&ctx,
		       ";} partial[lid]=value; barrier();\n"
		       " if(lid<32u) partial[lid]+=partial[lid+32u]; barrier();\n"
		       " if(lid<16u) partial[lid]+=partial[lid+16u]; barrier();\n"
		       " if(lid<8u) partial[lid]+=partial[lid+8u]; barrier();\n"
		       " if(lid<4u) partial[lid]+=partial[lid+4u]; barrier();\n"
		       " if(lid<2u) partial[lid]+=partial[lid+2u]; barrier();\n"
		       " if(lid<1u) partial[lid]+=partial[lid+1u]; barrier();\n"
		       " if(lid==0u) pr.words[gl_WorkGroupID.x]=partial[0];\n}\n");
	if (!ok)
		goto failed;

	ok = gpu_ir_finalize_kernel(map_kernel, ctx.text, ctx.size, error, sizeof(error));
	if (!ok)
		goto failed;

	/* Emit the matching HLSL map-and-reduce shader for the DOSUM loop. */
	memset(ctx.text, 0, sizeof(ctx.text));
	ctx.size = 0;
	ctx.hlsl = true;
	ok = accel_put(&ctx, "// Noct HLSL SM 5.1\n");
	if (!ok)
		goto failed;

	for (i = 0; i < scratch_param; i++) {
		if (map_kernel->param_transport[i] == ACCEL_TRANSPORT_SCALAR)
			continue;

		pt = accel_glsl_type(map_kernel->param_packed_type[i]);
		if (pt == NULL)
			goto failed;

		ok = accel_put(&ctx,
			       "RWStructuredBuffer<%s> p%u : register(u%u);\n",
			       pt,
			       i,
			       i);
		if (!ok)
			goto failed;
	}

	ok = accel_put(&ctx,
		       "RWStructuredBuffer<%s> pr : register(u%u);\n"
		       "cbuffer NoctPush : register(b0) { uint element_count; uint dispatch_stride;\n",
		       type,
		       scratch_param);
	if (!ok)
		goto failed;

	for (i = 0; i < func->val.func.param_count; i++) {
		if (map_kernel->param_transport[i] == ACCEL_TRANSPORT_SCALAR) {
			ok = accel_put(&ctx,
				       "    %s pc_p%u;\n",
				       map_kernel->param_type[i] == NOCT_VALUE_FLOAT ? "float" : "int",
				       i);
			if (!ok)
				goto failed;
		}
	}

	ok = accel_put(&ctx,
		       "};\ngroupshared %s partial[64];\n[numthreads(64,1,1)]\n"
		       "void main(uint3 dispatch_id:SV_DispatchThreadID,uint3 group_id:SV_GroupID,uint3 local_id:SV_GroupThreadID){\n"
		       " uint lid=local_id.x; uint gid=dispatch_id.x;\n"
		       " %s value=%s; for(uint i=gid;i<element_count;i+=dispatch_stride){ value+=",
		       type,
		       type,
		       zero);
	if (!ok)
		goto failed;

	ok = accel_emit_expr(&ctx,
			     (struct hir_expr *)dosum.mapped_expr,
			     func->val.func.param_packed_type[output_param]);
	if (!ok)
		goto failed;

	ok = accel_put(&ctx,
		       ";} partial[lid]=value; GroupMemoryBarrierWithGroupSync();\n"
		       " if(lid<32u) partial[lid]+=partial[lid+32u]; GroupMemoryBarrierWithGroupSync();\n"
		       " if(lid<16u) partial[lid]+=partial[lid+16u]; GroupMemoryBarrierWithGroupSync();\n"
		       " if(lid<8u) partial[lid]+=partial[lid+8u]; GroupMemoryBarrierWithGroupSync();\n"
		       " if(lid<4u) partial[lid]+=partial[lid+4u]; GroupMemoryBarrierWithGroupSync();\n"
		       " if(lid<2u) partial[lid]+=partial[lid+2u]; GroupMemoryBarrierWithGroupSync();\n"
		       " if(lid<1u) partial[lid]+=partial[lid+1u]; GroupMemoryBarrierWithGroupSync();\n"
		       " if(lid==0u) pr[group_id.x]=partial[0];\n}\n");
	if (!ok)
		goto failed;

	ok = accel_store_hlsl(map_kernel, ctx.text, ctx.size);
	if (!ok)
		goto failed;

	/* Normalize buffer transport kinds on the internal map kernel to device pointers. */
	memset(ctx.text, 0, sizeof(ctx.text));
	ctx.size = 0;
	for (i = 0; i < map_kernel->param_count; i++) {
		if (map_kernel->param_transport[i] != ACCEL_TRANSPORT_SCALAR)
			map_kernel->param_transport[i] = ACCEL_TRANSPORT_DEVICE_PTR;
	}

	/* Initialize the reusable tree-reduction fold kernel descriptor. */
	snprintf(name,
		 sizeof(name),
		 "%s$dosum%u_fold",
		 func->val.func.name,
		 (unsigned int)target_index);
	fold_kernel->name = noct_strdup(name);
	fold_kernel->source_name = noct_strdup(func->val.func.file_name);
	fold_kernel->descriptor_version = 3;
	fold_kernel->func_kind = NOCT_FUNC_GPU;
	fold_kernel->eligible = true;
	fold_kernel->parallel_mode = ACCEL_PARALLEL_DOALL;
	fold_kernel->source_line = loop->line;
	fold_kernel->dispatch_param = 2;
	fold_kernel->output_param = 1;
	fold_kernel->param_count = 3;
	for (i = 0; i < 2; i++) {
		fold_kernel->param_type[i] = NOCT_VALUE_PACKED;
		fold_kernel->param_packed_type[i] =
			func->val.func.param_packed_type[output_param];
		fold_kernel->param_transport[i] = ACCEL_TRANSPORT_DEVICE_PTR;
		fold_kernel->param_access[i] = ACCEL_TRANSPORT_DEVICE_PTR;
	}
	fold_kernel->param_effect[0] = ACCEL_EFFECT_READ;
	fold_kernel->param_effect[1] = ACCEL_EFFECT_WRITE;
	fold_kernel->param_type[2] = NOCT_VALUE_INT;
	fold_kernel->param_packed_type[2] = -1;
	fold_kernel->param_transport[2] = ACCEL_TRANSPORT_SCALAR;
	fold_kernel->param_access[2] = ACCEL_TRANSPORT_SCALAR;
	if (fold_kernel->name == NULL || fold_kernel->source_name == NULL)
		goto failed;

	/* Emit and finalize the GLSL and HLSL fold shaders. */
	memset(&ctx, 0, sizeof(ctx));
	ok = accel_put(&ctx,
		       "#version 450\nlayout(local_size_x=64) in;\n"
		       "layout(set=0,binding=0,std430) readonly buffer A{%s words[];} a;\n"
		       "layout(set=0,binding=1,std430) writeonly buffer B{%s words[];} b;\n"
		       "layout(push_constant) uniform PushConstants{uint element_count; int p2;}pc;\n"
		       "shared %s partial[64]; void main(){uint lid=gl_LocalInvocationID.x;"
		       "uint gid=gl_GlobalInvocationID.x;%s v=%s;if(gid<pc.element_count)v=a.words[gid];"
		       "partial[lid]=v;barrier();"
		       "if(lid<32u)partial[lid]+=partial[lid+32u];barrier();"
		       "if(lid<16u)partial[lid]+=partial[lid+16u];barrier();"
		       "if(lid<8u)partial[lid]+=partial[lid+8u];barrier();"
		       "if(lid<4u)partial[lid]+=partial[lid+4u];barrier();"
		       "if(lid<2u)partial[lid]+=partial[lid+2u];barrier();"
		       "if(lid<1u)partial[lid]+=partial[lid+1u];barrier();"
		       "if(lid==0u)b.words[gl_WorkGroupID.x]=partial[0];}\n",
		       type,
		       type,
		       type,
		       type,
		       zero);
	if (!ok)
		goto failed;

	ok = gpu_ir_finalize_kernel(fold_kernel, ctx.text, ctx.size, error, sizeof(error));
	if (!ok)
		goto failed;

	memset(ctx.text, 0, sizeof(ctx.text));
	ctx.size = 0;
	ctx.hlsl = true;
	ok = accel_put(&ctx,
		       "// Noct HLSL SM 5.1\n"
		       "RWStructuredBuffer<%s> a : register(u0);\n"
		       "RWStructuredBuffer<%s> b : register(u1);\n"
		       "cbuffer NoctPush : register(b0){uint element_count;uint dispatch_stride;int pc_p2;};\n"
		       "groupshared %s partial[64];\n[numthreads(64,1,1)]\n"
		       "void main(uint3 dispatch_id:SV_DispatchThreadID,uint3 group_id:SV_GroupID,uint3 local_id:SV_GroupThreadID){"
		       "uint lid=local_id.x;uint gid=dispatch_id.x;%s v=%s;if(gid<element_count)v=a[gid];"
		       "partial[lid]=v;GroupMemoryBarrierWithGroupSync();"
		       "if(lid<32u)partial[lid]+=partial[lid+32u];GroupMemoryBarrierWithGroupSync();"
		       "if(lid<16u)partial[lid]+=partial[lid+16u];GroupMemoryBarrierWithGroupSync();"
		       "if(lid<8u)partial[lid]+=partial[lid+8u];GroupMemoryBarrierWithGroupSync();"
		       "if(lid<4u)partial[lid]+=partial[lid+4u];GroupMemoryBarrierWithGroupSync();"
		       "if(lid<2u)partial[lid]+=partial[lid+2u];GroupMemoryBarrierWithGroupSync();"
		       "if(lid<1u)partial[lid]+=partial[lid+1u];GroupMemoryBarrierWithGroupSync();"
		       "if(lid==0u)b[group_id.x]=partial[0];}\n",
		       type,
		       type,
		       type,
		       type,
		       zero);
	if (!ok)
		goto failed;

	ok = accel_store_hlsl(fold_kernel, ctx.text, ctx.size);
	if (!ok)
		goto failed;

	memset(ctx.text, 0, sizeof(ctx.text));
	ctx.size = 0;

	/* Initialize or extend the accelerator program descriptor for this DOSUM step. */
	for (i = 0; i < NOCT_ARG_MAX; i++) {
		expr_map[i] = -1;
		buffer_map[i] = -1;
	}
	if (reuse_program) {
		accel_program_free(program);
		program = func->val.func.accel_program;
		func->val.func.accel_program = NULL;
		if (program == NULL)
			goto failed;

		base_kernel_count = program->kernel_count;
		base_step_count = program->step_count;
		if (base_kernel_count > ACCEL_PROGRAM_MAX_KERNELS - 2 ||
		    base_step_count >= ACCEL_PROGRAM_MAX_STEPS ||
		    dosum_step_index > base_step_count)
			goto failed;

		new_kernel = noct_realloc(program->kernel,
					  sizeof(*program->kernel) * (base_kernel_count + 2));
		if (new_kernel == NULL)
			goto failed;
		program->kernel = new_kernel;

		new_step = noct_realloc(program->step,
					sizeof(*program->step) * (base_step_count + 1));
		if (new_step == NULL)
			goto failed;
		program->step = new_step;

		if (dosum_step_index < base_step_count) {
			memmove(&program->step[dosum_step_index + 1],
				&program->step[dosum_step_index],
				sizeof(*program->step) * (base_step_count - dosum_step_index));
		}
		memset(&program->step[dosum_step_index], 0, sizeof(*program->step));

		expr_count = program->expr_count;
		buffer_count = program->buffer_count;
		for (i = 0; i < expr_count; i++) {
			if (program->expr[i].op == ACCEL_EXPR_SCALAR_ARG &&
			    program->expr[i].ref >= 0 &&
			    program->expr[i].ref < NOCT_ARG_MAX)
				expr_map[program->expr[i].ref] = (int)i;
		}

		local_count = 0;
		for (i = 0; i < buffer_count; i++) {
			if (program->buffer[i].outer_param >= 0) {
				buffer_map[program->buffer[i].outer_param] = (int)i;
			} else if (program->buffer[i].origin == ACCEL_BUFFER_LOCAL) {
				buffer_map[func->val.func.param_count + local_count] = (int)i;
				local_count++;
			}
		}
	} else if (prefix_count == 0) {
		base_kernel_count = 0;
		base_step_count = 0;
		program->descriptor_version = ACCEL_PROGRAM_VERSION;
		program->name = noct_strdup(func->val.func.name);
		program->source_name = noct_strdup(func->val.func.file_name);
		program->source_line = loop->line;
		program->outer_param_count = func->val.func.param_count;
		program->expr = noct_calloc(ACCEL_PROGRAM_MAX_EXPRS, sizeof(*program->expr));
		program->buffer = noct_calloc(ACCEL_PROGRAM_MAX_BUFFERS, sizeof(*program->buffer));
		program->kernel = noct_calloc(2, sizeof(*program->kernel));
		program->step = noct_calloc(1, sizeof(*program->step));
		if (program->name == NULL ||
		    program->source_name == NULL ||
		    program->expr == NULL ||
		    program->buffer == NULL ||
		    program->kernel == NULL ||
		    program->step == NULL)
			goto failed;

		expr_count = 0;
		buffer_count = 0;
		for (i = 0; i < func->val.func.param_count; i++) {
			if (func->val.func.param_accel_transport[i] == ACCEL_TRANSPORT_SCALAR) {
				expr_map[i] = (int)expr_count;
				program->expr[expr_count].op = ACCEL_EXPR_SCALAR_ARG;
				program->expr[expr_count].ref = (int)i;
				expr_count++;
			} else {
				bd = &program->buffer[buffer_count];
				buffer_map[i] = (int)buffer_count;
				bd->id = (int)buffer_count;
				bd->name = noct_strdup(func->val.func.param_name[i]);
				if (bd->name == NULL)
					goto failed;

				bd->outer_param = (int)i;
				bd->element_kind = func->val.func.param_packed_type[i];
				bd->element_width = 4;
				bd->length_expr = (int)expr_count;
				program->expr[expr_count].op = ACCEL_EXPR_BUFFER_LENGTH;
				program->expr[expr_count].ref = (int)buffer_count;
				expr_count++;
				bd->origin = i == output_param ?
					ACCEL_BUFFER_HOST_OUT : ACCEL_BUFFER_HOST_IN;
				bd->upload = i != output_param;
				bd->download = i == output_param;
				buffer_count++;
			}
		}
	} else {
		base_kernel_count = prefix_count;
		base_step_count = prefix_count;
		accel_program_free(program);
		program = NULL;
		ok = accel_build_program(func, prefix_kernel, loop_list, prefix_count);
		if (!ok)
			goto failed;

		program = func->val.func.accel_program;
		func->val.func.accel_program = NULL;
		new_kernel = noct_realloc(program->kernel,
					  sizeof(*program->kernel) * (prefix_count + 2));
		if (new_kernel == NULL)
			goto failed;
		program->kernel = new_kernel;

		new_step = noct_realloc(program->step,
					sizeof(*program->step) * (prefix_count + 1));
		if (new_step == NULL)
			goto failed;
		program->step = new_step;

		if (dosum_step_index < prefix_count) {
			memmove(&program->step[dosum_step_index + 1],
				&program->step[dosum_step_index],
				sizeof(*program->step) * (prefix_count - dosum_step_index));
		}
		memset(&program->step[dosum_step_index], 0, sizeof(*program->step));

		expr_count = program->expr_count;
		buffer_count = program->buffer_count;
		for (i = 0; i < expr_count; i++) {
			if (program->expr[i].op == ACCEL_EXPR_SCALAR_ARG &&
			    program->expr[i].ref >= 0 &&
			    program->expr[i].ref < NOCT_ARG_MAX)
				expr_map[program->expr[i].ref] = (int)i;
		}

		local_count = 0;
		for (i = 0; i < buffer_count; i++) {
			if (program->buffer[i].outer_param >= 0) {
				buffer_map[program->buffer[i].outer_param] = (int)i;
			} else if (program->buffer[i].origin == ACCEL_BUFFER_LOCAL) {
				buffer_map[func->val.func.param_count + local_count] = (int)i;
				local_count++;
			}
		}
	}

	/* Allocate the scratch-length expression and ping-pong scratch buffers. */
	trip_expr = expr_map[map_kernel->dispatch_param];
	if (trip_expr < 0)
		goto failed;
	if (expr_count >= ACCEL_PROGRAM_MAX_EXPRS ||
	    buffer_count > ACCEL_PROGRAM_MAX_BUFFERS - 2)
		goto failed;

	scratch_length_expr = (int)expr_count;
	program->expr[expr_count].op = ACCEL_EXPR_CEIL_DIV_CONST;
	program->expr[expr_count].left = trip_expr;
	program->expr[expr_count].value = 64;
	expr_count++;
	for (i = 0; i < 2; i++) {
		bd = &program->buffer[buffer_count];
		bd->id = (int)buffer_count;
		snprintf(name,
			 sizeof(name),
			 "$dosum%u_scratch%u",
			 (unsigned int)target_index,
			 (unsigned int)i);
		bd->name = noct_strdup(name);
		if (bd->name == NULL)
			goto failed;

		bd->origin = ACCEL_BUFFER_SCRATCH;
		bd->outer_param = -1;
		bd->element_kind = func->val.func.param_packed_type[output_param];
		bd->element_width = 4;
		bd->length_expr = scratch_length_expr;
		buffer_count++;
		program->buffer_count = buffer_count;
	}

	/* Populate the DOSUM reduction step and update outer parameter effects. */
	program->expr_count = expr_count;
	program->buffer_count = buffer_count;
	map_kernel_index = base_kernel_count;
	program->kernel[map_kernel_index] = map_kernel;
	program->kernel[map_kernel_index + 1] = fold_kernel;
	program->kernel_count = base_kernel_count + 2;
	map_kernel = NULL;
	fold_kernel = NULL;
	reduction_step = &program->step[dosum_step_index];
	reduction_step->kind = ACCEL_STEP_DOSUM_REDUCTION;
	reduction_step->source_line = loop->line;
	reduction_step->kernel = (int)map_kernel_index;
	reduction_step->fold_kernel = (int)(map_kernel_index + 1);
	reduction_step->trip_expr = trip_expr;
	reduction_step->block_size = 64;
	reduction_step->result_buffer = buffer_map[output_param];
	reduction_step->scratch_buffer = (int)(buffer_count - 2);
	reduction_step->scratch_buffer2 = (int)(buffer_count - 1);
	reduction_step->reduction_operator = ACCEL_REDUCTION_ADD;
	reduction_step->reduction_type = func->val.func.param_packed_type[output_param];
	reduction_step->binding_count = program->kernel[map_kernel_index]->param_count;
	for (i = 0; i < scratch_param; i++) {
		reduction_step->binding[i].kernel_param = (int)i;
		if (i < func->val.func.param_count &&
		    func->val.func.param_accel_transport[i] == ACCEL_TRANSPORT_SCALAR) {
			reduction_step->binding[i].kind = ACCEL_BIND_SCALAR_EXPR;
			reduction_step->binding[i].value = expr_map[i];
		} else {
			reduction_step->binding[i].kind = ACCEL_BIND_BUFFER;
			reduction_step->binding[i].value = buffer_map[i];
		}
	}
	reduction_step->binding[i].kernel_param = (int)i;
	reduction_step->binding[i].kind = ACCEL_BIND_BUFFER;
	reduction_step->binding[i].value = reduction_step->scratch_buffer;
	program->step_count = base_step_count + 1;
	program->outer_param_effect[output_param] |= ACCEL_EFFECT_WRITE;
	program->buffer[buffer_map[output_param]].download =
		func->val.func.param_accel_transport[output_param] !=
		ACCEL_TRANSPORT_DEVICE_PTR;
	program->buffer[buffer_map[output_param]].upload = false;
	for (i = 0; i < func->val.func.param_count; i++) {
		if (func->val.func.param_accel_transport[i] != ACCEL_TRANSPORT_SCALAR &&
		    (program->kernel[map_kernel_index]->param_effect[i] & ACCEL_EFFECT_READ) != 0) {
			program->outer_param_effect[i] |= ACCEL_EFFECT_READ;
			program->buffer[buffer_map[i]].upload =
				func->val.func.param_accel_transport[i] !=
				ACCEL_TRANSPORT_DEVICE_PTR;
			program->buffer[buffer_map[i]].initially_defined = true;
		}
	}

	/* Validate the updated program descriptor and attach the outer shell kernel. */
	ok = accel_program_validate(program, error, sizeof(error));
	if (!ok)
		goto failed;

	if (!reuse_program) {
		shell = accel_kernel_clone(program->kernel[0]);
		if (shell == NULL)
			goto failed;

		shell->func_kind = NOCT_FUNC_ACCEL;
		shell->param_count = func->val.func.param_count;
		shell->output_param = (int)output_param;
		shell->dispatch_param = program->kernel[0]->dispatch_param;
		func->val.func.accel_kernel = shell;
	}
	func->val.func.accel_program = program;

	/* Print diagnostic reduction info when --accel-info is enabled. */
	if (accel_info) {
		type_label = strcmp(type, "float") == 0 ? "float" : type;
		printf("ACCEL: %s:%d: accelerator kernel generated (%s32, DOSUM)\n",
		       func->val.func.file_name,
		       loop->line,
		       type_label);
		printf("ACCEL: %s:%d: DOSUM additive reduction; block=64 multi-stage\n",
		       func->val.func.file_name,
		       loop->line);
	}

	/* Release temporary prefix kernels and loop summary. */
	for (k = 0; k < prefix_count; k++)
		accel_kernel_free(prefix_kernel[k]);
	hir_loop_summary_free(summary);

	/* Succeeded: lowered this DOSUM reduction into the program. */
	return 1;

failed:
#ifdef DEBUG_DUMP
	printf("ACCEL: DOSUM lowering failed (prefix=%u, error=%s)\n",
	       (unsigned int)prefix_count,
	       error[0] != '\0' ? error : "unspecified");
#endif

	for (k = 0; k < prefix_count; k++)
		accel_kernel_free(prefix_kernel[k]);
	accel_kernel_free(map_kernel);
	accel_kernel_free(fold_kernel);
	accel_program_free(program);
	hir_loop_summary_free(summary);
	return -1;
}

/* Lowers all DOSUM reduction loops in an __accel function in sequence. */
static int
accel_try_build_dosum(
	struct hir_block *func,
	bool accel_info)
{
	uint32_t target_index;
	int status;

	/* Lower each DOSUM loop in order, extending the program after the first. */
	for (target_index = 0;
	     target_index < ACCEL_PROGRAM_MAX_STEPS;
	     target_index++) {
		status = accel_try_build_dosum_at(func,
						  accel_info,
						  target_index,
						  target_index != 0);
		if (status < 0)
			return -1;
		if (status == 0)
			return target_index == 0 ? 0 : 1;
	}

	/* Exceeded the maximum number of reduction steps in one program. */
	return -1;
}
