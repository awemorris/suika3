/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/* Optimizer-independent validation and GLSL extraction for raw GPU funcs. */

#include <noct/noct.h>
#include "ast.h"
#include "hir.h"
#include "accel_ops.h"
#include "gpu_ir.h"

#include <float.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GPU_LOCAL_MAX 256
#define GPU_SCOPE_MAX 16
#define GPU_LOOP_MAX 8
#define GPU_SOURCE_MAX (1024u * 1024u)

/*
 * One local variable or loop counter tracked during raw GPU emission.
 *
 * Entries remain in the table for the duration of the function so each
 * emitted variable keeps a unique index, while active tracks lexical scope.
 */
struct gpu_local {
	const char *source_name;
	int type;
	int scope_depth;
	bool is_var;
	bool active;
};

/*
 * Emission state for validating and generating one raw GPU shader body or unit.
 *
 * Holds the dynamically grown shader text buffer, error buffer, shared memory
 * declarations, lexical local symbol table, and control-flow flags.
 */
struct gpu_emit {
	struct hir_block *func;
	bool hlsl;
	char *text;
	size_t size;
	size_t capacity;
	char *error;
	size_t error_size;
	uint32_t shared_count;
	const char *shared_name[NOCT_ARG_MAX];
	int shared_type[NOCT_ARG_MAX];
	uint32_t shared_length[NOCT_ARG_MAX];
	struct gpu_local local[GPU_LOCAL_MAX];
	uint32_t local_count;
	int scope_depth;
	int loop_depth;
	bool used_math[ACCEL_MATH_ID_LIMIT];
	bool has_barrier;
	bool has_nonfinal_return;
};

static void gpu_error(struct gpu_emit *e, const char *s);
static void gpu_error_name(struct gpu_emit *e, const char *fmt, const char *name);
static bool gpu_put(struct gpu_emit *e, const char *fmt, ...);
static bool gpu_reserved_name(const char *name);
static int gpu_param(struct gpu_emit *e, const char *name);
static int gpu_shared(struct gpu_emit *e, const char *name);
static int gpu_local(struct gpu_emit *e, const char *name);
static bool gpu_scope_push(struct gpu_emit *e);
static void gpu_scope_pop(struct gpu_emit *e);
static int gpu_add_local(struct gpu_emit *e, const char *name, int type, bool is_var);
static const char *gpu_packed_type(int type);
static const char *gpu_op(int type);
static bool gpu_is_compare(int type);
static bool gpu_is_logic(int type);
static bool gpu_is_bitwise(int type);
static bool gpu_is_int_literal(struct ast_expr *x);
static bool gpu_intrinsic_name(struct gpu_emit *e, struct ast_expr *x, const char **name);
static const struct accel_op_desc *gpu_math_call(struct gpu_emit *e, struct ast_expr *x, bool diagnose_unknown);
static bool gpu_float32_bits_call(struct ast_expr *x);
static bool gpu_float32_bits_literal(struct gpu_emit *e, struct ast_expr *x, uint32_t *bits);
static int gpu_arg_count(struct ast_arg_list *list);
static bool gpu_symbol_type(struct gpu_emit *e, const char *name, int expected, int *type);
static bool gpu_subscript_type(struct gpu_emit *e, struct ast_expr *x, int expected, int *type);
static bool gpu_binary_types(struct gpu_emit *e, struct ast_expr *x, int expected, int *operand_type, int *result_type);
static bool gpu_expr_type(struct gpu_emit *e, struct ast_expr *x, int expected, int *type);
static bool gpu_put_float(struct gpu_emit *e, float value);
static bool gpu_symbol_expr(struct gpu_emit *e, const char *name);
static bool gpu_expr(struct gpu_emit *e, struct ast_expr *x, int expected);
static bool gpu_store_lhs(struct gpu_emit *e, struct ast_expr *x, int *type);
static bool gpu_const_int(struct gpu_emit *e, struct ast_expr *x, int *value);
static bool gpu_branch(struct gpu_emit *e, struct ast_stmt_list *list, int indent);
static bool gpu_stmts(struct gpu_emit *e, struct ast_stmt_list *list, int indent);
static bool gpu_collect_shared(struct gpu_emit *body, struct ast_func *afunc);

/*
 * Validates a raw __gpu function and builds its GLSL and HLSL kernels.
 *
 * Produces both GLSL 450 and HLSL SM 5.1 shader sources, records parameter
 * access effects, and attaches the finalized accel_kernel descriptor.
 */
bool
hir_gpu_build_kernel(
	struct hir_block *func,
	struct ast_func *afunc,
	char *error,
	size_t error_size)
{
	struct gpu_emit body;
	struct gpu_emit hbody;
	struct gpu_emit out;
	struct gpu_emit hout;
	struct accel_kernel *k;
	const struct accel_op_desc *math_op;
	const char *helper;
	const char *type;
	uint32_t i;
	bool ok;
	bool reserved;

	/* Zero-initialize all four emission states before configuring them. */
	memset(&body, 0, sizeof(body));
	memset(&hbody, 0, sizeof(hbody));
	memset(&out, 0, sizeof(out));
	memset(&hout, 0, sizeof(hout));
	body.func = func;
	body.error = error;
	body.error_size = error_size;

	/* Clear any previous error text in the caller's buffer. */
	if (error_size != 0)
		error[0] = '\0';

	/* Validate every parameter transport and type annotation. */
	for (i = 0; i < func->val.func.param_count; i++) {
		reserved = gpu_reserved_name(func->val.func.param_name[i]);
		if (reserved) {
			gpu_error_name(&body, "'%s' is a reserved name inside __gpu func.", func->val.func.param_name[i]);
			return false;
		}

		if (func->val.func.param_accel_transport[i] == ACCEL_TRANSPORT_DEVICE_PTR) {
			type = gpu_packed_type(func->val.func.param_packed_type[i]);
			if (type == NULL) {
				gpu_error(&body, "Raw GPU _ptr requires int32, uint32, or float32 elements.");
				return false;
			}

			func->val.func.param_accel_effect[i] = ACCEL_EFFECT_NONE;
		} else if (func->val.func.param_type[i] != NOCT_VALUE_INT &&
			   func->val.func.param_type[i] != NOCT_VALUE_FLOAT) {
			gpu_error(&body, "Raw GPU scalar parameters require int or float annotations.");
			return false;
		}
	}

	/* Collect and validate __shared array declarations before emitting code. */
	ok = gpu_collect_shared(&body, afunc);
	if (!ok)
		return false;

	/* Emit the GLSL function body and verify barrier/return rules. */
	ok = gpu_stmts(&body, afunc->stmt_list, 4);
	if (!ok) {
		noct_free(body.text);
		return false;
	}

	if (body.has_barrier && body.has_nonfinal_return) {
		gpu_error(&body, "Raw GPU functions containing syncthreads() cannot return early.");
		noct_free(body.text);
		return false;
	}

	/* Copy shared metadata into the HLSL body emitter. */
	hbody.func = func;
	hbody.hlsl = true;
	hbody.error = error;
	hbody.error_size = error_size;
	hbody.shared_count = body.shared_count;
	memcpy(hbody.shared_name, body.shared_name, sizeof(body.shared_name));
	memcpy(hbody.shared_type, body.shared_type, sizeof(body.shared_type));
	memcpy(hbody.shared_length, body.shared_length, sizeof(body.shared_length));

	/* Emit the HLSL function body and verify barrier/return rules. */
	ok = gpu_stmts(&hbody, afunc->stmt_list, 4);
	if (!ok) {
		noct_free(body.text);
		noct_free(hbody.text);
		return false;
	}

	if (hbody.has_barrier && hbody.has_nonfinal_return) {
		gpu_error(&hbody, "Raw GPU functions containing syncthreads() cannot return early.");
		noct_free(body.text);
		noct_free(hbody.text);
		return false;
	}

	/* Initialize the full GLSL shader unit emitter. */
	out.func = func;
	out.error = error;
	out.error_size = error_size;
	out.shared_count = body.shared_count;
	memcpy(out.shared_name, body.shared_name, sizeof(body.shared_name));
	memcpy(out.shared_type, body.shared_type, sizeof(body.shared_type));
	memcpy(out.shared_length, body.shared_length, sizeof(body.shared_length));
	memcpy(out.used_math, body.used_math, sizeof(body.used_math));

	/* Emit the GLSL compute shader header. */
	ok = gpu_put(&out, "#version 450\nlayout(local_size_x = __NOCT_LOCAL_SIZE_X__, local_size_y = 1, local_size_z = 1) in;\n");
	if (!ok)
		goto fail;

	/* Emit any GLSL math helper functions referenced by the body. */
	for (i = 1; i < ACCEL_MATH_ID_LIMIT; i++) {
		if (!out.used_math[i])
			continue;

		math_op = accel_math_lookup_id((int)i);
		helper = accel_op_glsl_helper(math_op);
		if (helper != NULL) {
			ok = gpu_put(&out, "%s", helper);
			if (!ok)
				goto fail;
		}
	}

	/* Emit storage buffer bindings for device pointer parameters. */
	for (i = 0; i < func->val.func.param_count; i++) {
		if (func->val.func.param_accel_transport[i] != ACCEL_TRANSPORT_DEVICE_PTR)
			continue;

		type = gpu_packed_type(func->val.func.param_packed_type[i]);
		ok = gpu_put(&out,
			     "layout(set = 0, binding = %u, std430) buffer P%u { %s words[]; } p%u;\n",
			     i,
			     i,
			     type,
			     i);
		if (!ok)
			goto fail;
	}

	/* Emit GLSL shared memory declarations. */
	for (i = 0; i < out.shared_count; i++) {
		type = gpu_packed_type(out.shared_type[i]);
		ok = gpu_put(&out, "shared %s s%u[%u];\n", type, i, out.shared_length[i]);
		if (!ok)
			goto fail;
	}

	/* Emit the GLSL push constant block header. */
	ok = gpu_put(&out, "layout(push_constant) uniform PushConstants {\n    uint grid_size;\n");
	if (!ok)
		goto fail;

	/* Emit scalar parameters inside the GLSL push constant block. */
	for (i = 0; i < func->val.func.param_count; i++) {
		if (func->val.func.param_accel_transport[i] != ACCEL_TRANSPORT_SCALAR)
			continue;

		type = func->val.func.param_type[i] == NOCT_VALUE_FLOAT ? "float" : "int";
		ok = gpu_put(&out, "    %s p%u;\n", type, i);
		if (!ok)
			goto fail;
	}

	/* Close the GLSL push constant block and wrap the emitted main body. */
	ok = gpu_put(&out, "} pc;\nvoid main() {\n%s}\n", body.text != NULL ? body.text : "");
	if (!ok)
		goto fail;

	/* Initialize the full HLSL shader unit emitter. */
	hout.func = func;
	hout.hlsl = true;
	hout.error = error;
	hout.error_size = error_size;
	hout.shared_count = hbody.shared_count;
	memcpy(hout.shared_name, hbody.shared_name, sizeof(hbody.shared_name));
	memcpy(hout.shared_type, hbody.shared_type, sizeof(hbody.shared_type));
	memcpy(hout.shared_length, hbody.shared_length, sizeof(hbody.shared_length));
	memcpy(hout.used_math, hbody.used_math, sizeof(hbody.used_math));

	/* Emit the HLSL shader banner comment. */
	ok = gpu_put(&hout, "// Noct HLSL SM 5.1\n");
	if (!ok)
		goto fail_hlsl;

	/* Emit any math helper functions referenced by the HLSL body. */
	for (i = 1; i < ACCEL_MATH_ID_LIMIT; i++) {
		if (!hout.used_math[i])
			continue;

		math_op = accel_math_lookup_id((int)i);
		helper = accel_op_glsl_helper(math_op);
		if (helper != NULL) {
			ok = gpu_put(&hout, "%s", helper);
			if (!ok)
				goto fail_hlsl;
		}
	}

	/* Emit UAV register bindings for HLSL device pointer parameters. */
	for (i = 0; i < func->val.func.param_count; i++) {
		if (func->val.func.param_accel_transport[i] != ACCEL_TRANSPORT_DEVICE_PTR)
			continue;

		type = gpu_packed_type(func->val.func.param_packed_type[i]);
		ok = gpu_put(&hout, "RWStructuredBuffer<%s> p%u : register(u%u);\n", type, i, i);
		if (!ok)
			goto fail_hlsl;
	}

	/* Emit HLSL groupshared memory declarations. */
	for (i = 0; i < hout.shared_count; i++) {
		type = gpu_packed_type(hout.shared_type[i]);
		ok = gpu_put(&hout, "groupshared %s s%u[%u];\n", type, i, hout.shared_length[i]);
		if (!ok)
			goto fail_hlsl;
	}

	/* Emit the HLSL constant buffer header. */
	ok = gpu_put(&hout,
		     "cbuffer NoctPush : register(b0) {\n"
		     "    uint pc_grid_size;\n    uint pc_block_size;\n");
	if (!ok)
		goto fail_hlsl;

	/* Emit scalar parameters inside the HLSL constant buffer. */
	for (i = 0; i < func->val.func.param_count; i++) {
		if (func->val.func.param_accel_transport[i] != ACCEL_TRANSPORT_SCALAR)
			continue;

		type = func->val.func.param_type[i] == NOCT_VALUE_FLOAT ? "float" : "int";
		ok = gpu_put(&hout, "    %s pc_p%u;\n", type, i);
		if (!ok)
			goto fail_hlsl;
	}

	/* Close the HLSL cbuffer and wrap the compute entry point. */
	ok = gpu_put(&hout,
		     "};\n[numthreads(NOCT_LOCAL_SIZE_X, 1, 1)]\n"
		     "void main(uint3 noct_group_thread_id : SV_GroupThreadID,\n"
		     "          uint3 noct_group_id : SV_GroupID,\n"
		     "          uint3 noct_dispatch_thread_id : SV_DispatchThreadID) {\n"
		     "%s}\n",
		     hbody.text != NULL ? hbody.text : "");
	if (!ok)
		goto fail_hlsl;

	/* Release the temporary body buffers now that full units are built. */
	noct_free(body.text);
	noct_free(hbody.text);
	body.text = NULL;
	hbody.text = NULL;

	/* Allocate the kernel descriptor. */
	k = noct_calloc(1, sizeof(*k));
	if (k == NULL) {
		gpu_error(&out, "Out of memory creating raw GPU descriptor.");
		goto fail_out;
	}

	/* Populate kernel metadata and parameter descriptors. */
	k->descriptor_version = 3;
	k->func_kind = NOCT_FUNC_GPU;
	k->eligible = true;
	k->name = noct_strdup(func->val.func.name);
	k->source_name = noct_strdup(func->val.func.file_name);
	k->param_count = func->val.func.param_count;
	k->output_param = -1;
	k->dispatch_param = -1;
	for (i = 0; i < k->param_count; i++) {
		k->param_type[i] = func->val.func.param_type[i];
		k->param_packed_type[i] = func->val.func.param_packed_type[i];
		k->param_transport[i] = func->val.func.param_accel_transport[i];
		k->param_effect[i] = func->val.func.param_accel_effect[i];
		k->param_access[i] = k->param_transport[i];
	}

	/* Verify that the kernel name and source name duplicated cleanly. */
	if (k->name == NULL || k->source_name == NULL) {
		accel_kernel_free(k);
		gpu_error(&out, "Out of memory creating raw GPU descriptor.");
		goto fail_out;
	}

	/* Finalize the GLSL IR and attach the HLSL source. */
	ok = gpu_ir_finalize_kernel(k, out.text, out.size, error, error_size);
	if (!ok) {
		accel_kernel_free(k);
		goto fail_out;
	}

	k->hlsl = hout.text;
	k->hlsl_size = hout.size;
	hout.text = NULL;
	noct_free(out.text);
	func->val.func.accel_kernel = k;

	/* Succeeded: the kernel descriptor is attached to the HIR function. */
	return true;

fail:
fail_hlsl:
	noct_free(body.text);
	noct_free(hbody.text);
fail_out:
	noct_free(out.text);
	noct_free(hout.text);

	/* Report failure after releasing all intermediate buffers. */
	return false;
}

/* Copies an error message into the emitter's error buffer if space exists. */
static void
gpu_error(
	struct gpu_emit *e,
	const char *s)
{
	/* Ignore errors when the caller provided an empty error buffer. */
	if (e->error_size == 0)
		return;

	/* Copy and NUL-terminate the message within the buffer limit. */
	strncpy(e->error, s, e->error_size - 1);
	e->error[e->error_size - 1] = '\0';
}

/* Formats a symbol-specific error message into the emitter's error buffer. */
static void
gpu_error_name(
	struct gpu_emit *e,
	const char *fmt,
	const char *name)
{
	char msg[256];

	/* Format the message locally before forwarding it to gpu_error. */
	snprintf(msg, sizeof(msg), fmt, name);
	gpu_error(e, msg);
}

/* Appends formatted shader text to the emitter buffer, growing as needed. */
static bool
gpu_put(
	struct gpu_emit *e,
	const char *fmt,
	...)
{
	va_list ap;
	va_list cp;
	int n;
	size_t cap;
	char *p;
	char limit_error[160];

	/* Measure the formatted length before modifying the output buffer. */
	va_start(ap, fmt);
	va_copy(cp, ap);
	n = vsnprintf(NULL, 0, fmt, cp);
	va_end(cp);

	/* Reject formatting failures or outputs exceeding the shader size cap. */
	if (n < 0 ||
	    (size_t)n > SIZE_MAX - e->size - 1 ||
	    e->size + (size_t)n + 1 > GPU_SOURCE_MAX) {
		va_end(ap);
		snprintf(limit_error,
			 sizeof(limit_error),
			 "Raw GPU kernel exceeds the source-size limit (%lu + %d bytes).",
			 (unsigned long)e->size,
			 n);
		gpu_error(e, limit_error);
		return false;
	}

	/* Grow the output buffer exponentially up to GPU_SOURCE_MAX. */
	if (e->size + (size_t)n + 1 > e->capacity) {
		cap = e->capacity == 0 ? 1024 : e->capacity;

		/* Double capacity until the new text fits or the cap is hit. */
		while (cap < e->size + (size_t)n + 1) {
			if (cap == GPU_SOURCE_MAX) {
				va_end(ap);
				gpu_error(e, "Raw GPU kernel exceeds the source-size limit.");
				return false;
			}

			if (cap > GPU_SOURCE_MAX / 2)
				cap = GPU_SOURCE_MAX;
			else
				cap *= 2;
		}

		p = noct_realloc(e->text, cap);
		if (p == NULL) {
			va_end(ap);
			gpu_error(e, "Out of memory building raw GPU kernel.");
			return false;
		}

		e->text = p;
		e->capacity = cap;
	}

	/* Write the formatted text into the reserved tail of the buffer. */
	vsnprintf(e->text + e->size, e->capacity - e->size, fmt, ap);
	va_end(ap);
	e->size += (size_t)n;

	/* Succeeded: the formatted text is appended to e->text. */
	return true;
}

/* Reports whether a symbol name is reserved for GPU builtins or intrinsics. */
static bool
gpu_reserved_name(
	const char *name)
{
	/* Check each reserved GPU builtin and thread-indexing identifier. */
	if (strcmp(name, "Accel") == 0)
		return true;
	if (strcmp(name, "syncthreads") == 0)
		return true;
	if (strcmp(name, "threadIdx") == 0)
		return true;
	if (strcmp(name, "blockIdx") == 0)
		return true;
	if (strcmp(name, "blockDim") == 0)
		return true;
	if (strcmp(name, "gridDim") == 0)
		return true;
	if (strcmp(name, "globalIdx") == 0)
		return true;

	/* Not a reserved GPU name. */
	return false;
}

/* Looks up a parameter index by name, returning -1 if not found. */
static int
gpu_param(
	struct gpu_emit *e,
	const char *name)
{
	uint32_t i;
	int cmp;

	/* Scan the function's parameter list for a matching name. */
	for (i = 0; i < e->func->val.func.param_count; i++) {
		cmp = strcmp(e->func->val.func.param_name[i], name);
		if (cmp == 0)
			return (int)i;
	}

	/* Not a parameter of this function. */
	return -1;
}

/* Looks up a __shared array index by name, returning -1 if not found. */
static int
gpu_shared(
	struct gpu_emit *e,
	const char *name)
{
	uint32_t i;
	int cmp;

	/* Scan the collected __shared declarations for a matching name. */
	for (i = 0; i < e->shared_count; i++) {
		cmp = strcmp(e->shared_name[i], name);
		if (cmp == 0)
			return (int)i;
	}

	/* Not a __shared declaration in this function. */
	return -1;
}

/* Looks up the innermost active local variable index by name. */
static int
gpu_local(
	struct gpu_emit *e,
	const char *name)
{
	int i;
	int cmp;

	/* Search backward so inner scopes shadow outer locals with the same name. */
	for (i = (int)e->local_count - 1; i >= 0; i--) {
		if (!e->local[i].active)
			continue;

		cmp = strcmp(e->local[i].source_name, name);
		if (cmp == 0)
			return i;
	}

	/* No active local variable matches the name. */
	return -1;
}

/* Enters a new lexical scope if the nesting limit permits. */
static bool
gpu_scope_push(
	struct gpu_emit *e)
{
	/* Reject scopes deeper than GPU_SCOPE_MAX. */
	if (e->scope_depth + 1 >= GPU_SCOPE_MAX) {
		gpu_error(e, "Raw GPU lexical-scope nesting limit exceeded.");
		return false;
	}

	e->scope_depth++;

	/* Succeeded: lexical scope depth is incremented. */
	return true;
}

/* Exits the current lexical scope and deactivates locals declared in it. */
static void
gpu_scope_pop(
	struct gpu_emit *e)
{
	uint32_t i;

	/* Deactivate every local bound at the departing scope depth. */
	for (i = 0; i < e->local_count; i++) {
		if (e->local[i].active &&
		    e->local[i].scope_depth == e->scope_depth)
			e->local[i].active = false;
	}

	e->scope_depth--;
}

/* Registers a new local variable in the current lexical scope. */
static int
gpu_add_local(
	struct gpu_emit *e,
	const char *name,
	int type,
	bool is_var)
{
	uint32_t i;
	bool reserved;
	int cmp;

	/* Disallow reserved GPU intrinsic names for local variables. */
	reserved = gpu_reserved_name(name);
	if (reserved) {
		gpu_error_name(e, "'%s' is a reserved name inside __gpu func.", name);
		return -1;
	}

	/* Reject duplicate declarations in the same lexical scope. */
	for (i = 0; i < e->local_count; i++) {
		if (!e->local[i].active ||
		    e->local[i].scope_depth != e->scope_depth)
			continue;

		cmp = strcmp(e->local[i].source_name, name);
		if (cmp == 0) {
			gpu_error_name(e, "Duplicate raw GPU local '%s'.", name);
			return -1;
		}
	}

	/* Enforce the per-function local variable capacity. */
	if (e->local_count >= GPU_LOCAL_MAX) {
		gpu_error(e, "Too many raw GPU local variables.");
		return -1;
	}

	/* Append the new local descriptor and mark it active. */
	i = e->local_count++;
	e->local[i].source_name = name;
	e->local[i].type = type;
	e->local[i].scope_depth = e->scope_depth;
	e->local[i].is_var = is_var;
	e->local[i].active = true;

	/* Succeeded: return the assigned local slot index. */
	return (int)i;
}

/* Maps a Noct packed element type to its GLSL/HLSL scalar type name. */
static const char *
gpu_packed_type(
	int type)
{
	/* Select the shader scalar type corresponding to the packed kind. */
	switch (type) {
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

/* Maps an AST binary operator kind to its GLSL/HLSL operator token. */
static const char *
gpu_op(
	int type)
{
	/* Translate supported AST binary operators to shader syntax. */
	switch (type) {
	case AST_EXPR_LT:
		return "<";
	case AST_EXPR_LTE:
		return "<=";
	case AST_EXPR_GT:
		return ">";
	case AST_EXPR_GTE:
		return ">=";
	case AST_EXPR_EQ:
		return "==";
	case AST_EXPR_NEQ:
		return "!=";
	case AST_EXPR_PLUS:
		return "+";
	case AST_EXPR_MINUS:
		return "-";
	case AST_EXPR_MUL:
		return "*";
	case AST_EXPR_DIV:
		return "/";
	case AST_EXPR_MOD:
		return "%";
	case AST_EXPR_AND:
		return "&";
	case AST_EXPR_OR:
		return "|";
	case AST_EXPR_LAND:
		return "&&";
	case AST_EXPR_LOR:
		return "||";
	case AST_EXPR_XOR:
		return "^";
	case AST_EXPR_SHL:
		return "<<";
	case AST_EXPR_SHR:
		return ">>";
	default:
		return NULL;
	}
}

/* Reports whether an AST expression kind is a comparison operator. */
static bool
gpu_is_compare(
	int type)
{
	/* Match relational and equality operator kinds. */
	if (type == AST_EXPR_LT)
		return true;
	if (type == AST_EXPR_LTE)
		return true;
	if (type == AST_EXPR_GT)
		return true;
	if (type == AST_EXPR_GTE)
		return true;
	if (type == AST_EXPR_EQ)
		return true;
	if (type == AST_EXPR_NEQ)
		return true;

	/* Not a comparison operator. */
	return false;
}

/* Reports whether an AST expression kind is a short-circuit logical operator. */
static bool
gpu_is_logic(
	int type)
{
	/* Match logical AND and logical OR. */
	if (type == AST_EXPR_LAND)
		return true;
	if (type == AST_EXPR_LOR)
		return true;

	/* Not a logical operator. */
	return false;
}

/* Reports whether an AST expression kind requires integer operands. */
static bool
gpu_is_bitwise(
	int type)
{
	/* Match modulo, bitwise, and shift operators. */
	if (type == AST_EXPR_MOD)
		return true;
	if (type == AST_EXPR_AND)
		return true;
	if (type == AST_EXPR_OR)
		return true;
	if (type == AST_EXPR_XOR)
		return true;
	if (type == AST_EXPR_SHL)
		return true;
	if (type == AST_EXPR_SHR)
		return true;

	/* Not an integer-only bitwise or modulo operator. */
	return false;
}

/* Reports whether an AST expression is a positive or negated integer literal. */
static bool
gpu_is_int_literal(
	struct ast_expr *x)
{
	/* Reject null expressions before inspecting their kind. */
	if (x == NULL)
		return false;

	/* Accept a bare integer literal term. */
	if (x->type == AST_EXPR_TERM &&
	    x->val.term.term != NULL &&
	    x->val.term.term->type == AST_TERM_INT)
		return true;

	/* Accept a unary-negated integer literal term. */
	if (x->type == AST_EXPR_NEG &&
	    x->val.unary.expr != NULL &&
	    x->val.unary.expr->type == AST_EXPR_TERM &&
	    x->val.unary.expr->val.term.term != NULL &&
	    x->val.unary.expr->val.term.term->type == AST_TERM_INT)
		return true;

	/* Not an integer literal. */
	return false;
}

/* Resolves a GPU thread-indexing property expression to its shader identifier. */
static bool
gpu_intrinsic_name(
	struct gpu_emit *e,
	struct ast_expr *x,
	const char **name)
{
	struct ast_expr *o;
	const char *n;
	int cmp;

	/* Require a symbol base with a .x member access. */
	o = x->val.dot.obj;
	if (o == NULL ||
	    o->type != AST_EXPR_TERM ||
	    o->val.term.term == NULL ||
	    o->val.term.term->type != AST_TERM_SYMBOL) {
		gpu_error(e, "Raw GPU intrinsics support only .x.");
		return false;
	}

	cmp = strcmp(x->val.dot.symbol, "x");
	if (cmp != 0) {
		gpu_error(e, "Raw GPU intrinsics support only .x.");
		return false;
	}

	/* Map the intrinsic base name to the GLSL or HLSL identifier. */
	n = o->val.term.term->val.symbol;
	cmp = strcmp(n, "threadIdx");
	if (cmp == 0) {
		*name = e->hlsl ? "noct_group_thread_id.x" : "gl_LocalInvocationID.x";
		return true;
	}

	cmp = strcmp(n, "blockIdx");
	if (cmp == 0) {
		*name = e->hlsl ? "noct_group_id.x" : "gl_WorkGroupID.x";
		return true;
	}

	cmp = strcmp(n, "blockDim");
	if (cmp == 0) {
		*name = e->hlsl ? "pc_block_size" : "gl_WorkGroupSize.x";
		return true;
	}

	cmp = strcmp(n, "gridDim");
	if (cmp == 0) {
		*name = e->hlsl ? "pc_grid_size" : "gl_NumWorkGroups.x";
		return true;
	}

	cmp = strcmp(n, "globalIdx");
	if (cmp == 0) {
		*name = e->hlsl ? "noct_dispatch_thread_id.x" : "gl_GlobalInvocationID.x";
		return true;
	}

	gpu_error(e, "Unsupported property in raw GPU function.");
	return false;
}

/* Looks up an Accel.<op>(...) math call descriptor, diagnosing unknowns if asked. */
static const struct accel_op_desc *
gpu_math_call(
	struct gpu_emit *e,
	struct ast_expr *x,
	bool diagnose_unknown)
{
	struct ast_expr *fn;
	struct ast_expr *obj;
	struct ast_term *term;
	const struct accel_op_desc *op;
	int cmp;

	/* Require a call whose target is a member access on Accel. */
	if (x == NULL || x->type != AST_EXPR_CALL)
		return NULL;

	fn = x->val.call.func;
	if (fn == NULL || fn->type != AST_EXPR_DOT)
		return NULL;

	obj = fn->val.dot.obj;
	if (obj == NULL || obj->type != AST_EXPR_TERM)
		return NULL;

	term = obj->val.term.term;
	if (term == NULL || term->type != AST_TERM_SYMBOL)
		return NULL;

	cmp = strcmp(term->val.symbol, "Accel");
	if (cmp != 0)
		return NULL;

	/* Look up the member in the registered GPU math table. */
	op = accel_math_lookup_member(fn->val.dot.symbol);
	if (op == NULL && diagnose_unknown)
		gpu_error_name(e, "Unknown GPU math operation 'Accel.%s'.", fn->val.dot.symbol);

	/* Return the matching descriptor or NULL if unregistered. */
	return op;
}

/* Reports whether an AST expression is a call to Accel.float32FromBits. */
static bool
gpu_float32_bits_call(
	struct ast_expr *x)
{
	struct ast_expr *fn;
	struct ast_expr *obj;
	struct ast_term *term;
	int cmp;

	/* Require a call expression. */
	if (x == NULL || x->type != AST_EXPR_CALL)
		return false;

	/* Check that the callee member name is float32FromBits. */
	fn = x->val.call.func;
	if (fn == NULL || fn->type != AST_EXPR_DOT)
		return false;

	cmp = strcmp(fn->val.dot.symbol, "float32FromBits");
	if (cmp != 0)
		return false;

	/* Check that the receiver is the Accel symbol. */
	obj = fn->val.dot.obj;
	if (obj == NULL || obj->type != AST_EXPR_TERM)
		return false;

	term = obj->val.term.term;
	if (term == NULL || term->type != AST_TERM_SYMBOL)
		return false;

	cmp = strcmp(term->val.symbol, "Accel");
	if (cmp != 0)
		return false;

	/* Matched Accel.float32FromBits. */
	return true;
}

/* Extracts a 32-bit bit-pattern literal for Accel.float32FromBits(). */
static bool
gpu_float32_bits_literal(
	struct gpu_emit *e,
	struct ast_expr *x,
	uint32_t *bits)
{
	struct ast_term *term;
	int64_t value;
	bool negative;

	/* Unwrap an optional leading unary minus. */
	negative = false;
	if (x != NULL && x->type == AST_EXPR_NEG) {
		negative = true;
		x = x->val.unary.expr;
	}

	/* Require a terminal AST node. */
	if (x == NULL || x->type != AST_EXPR_TERM || x->val.term.term == NULL) {
		gpu_error(e, "Accel.float32FromBits() requires a 32-bit integer literal.");
		return false;
	}

	/* Read the integer or long literal payload. */
	term = x->val.term.term;
	if (term->type == AST_TERM_INT) {
		value = term->val.i;
	} else if (term->type == AST_TERM_LONG) {
		value = term->val.l;
	} else {
		gpu_error(e, "Accel.float32FromBits() requires a 32-bit integer literal.");
		return false;
	}

	/* Validate signed 32-bit range when negated. */
	if (negative) {
		if (value < 0 || value > 2147483648LL) {
			gpu_error(e, "Accel.float32FromBits() literal is out of range.");
			return false;
		}

		value = -value;
		*bits = (uint32_t)value;
		return true;
	}

	/* Validate unsigned 32-bit range when non-negative. */
	if (value < 0 || value > 4294967295LL) {
		gpu_error(e, "Accel.float32FromBits() literal is out of range.");
		return false;
	}

	*bits = (uint32_t)value;

	/* Succeeded: *bits holds the 32-bit float bit pattern. */
	return true;
}

/* Counts the arguments in an AST call argument list. */
static int
gpu_arg_count(
	struct ast_arg_list *list)
{
	struct ast_expr *arg;
	int count;

	/* Walk the linked list of argument expressions. */
	count = 0;
	for (arg = list != NULL ? list->list : NULL;
	     arg != NULL;
	     arg = arg->next)
		count++;

	/* Return the total argument count. */
	return count;
}

/* Resolves and checks the type of a scalar parameter or local symbol. */
static bool
gpu_symbol_type(
	struct gpu_emit *e,
	const char *name,
	int expected,
	int *type)
{
	int p;
	int local;
	int actual;

	/* Check parameters first, then active lexical locals. */
	p = gpu_param(e, name);
	if (p >= 0) {
		if (e->func->val.func.param_accel_transport[p] != ACCEL_TRANSPORT_SCALAR) {
			gpu_error(e, "A raw GPU pointer must be subscripted.");
			return false;
		}

		actual = e->func->val.func.param_type[p] == NOCT_VALUE_FLOAT ?
			 NOCT_PACKED_FLOAT32 : NOCT_PACKED_INT32;
	} else {
		local = gpu_local(e, name);
		if (local < 0) {
			gpu_error_name(e, "Unknown or out-of-scope raw GPU symbol '%s'.", name);
			return false;
		}

		actual = e->local[local].type;
	}

	/* Enforce the caller's expected type when one was specified. */
	if (expected != 0 && actual != expected) {
		gpu_error(e, "Raw GPU expression type does not match its context.");
		return false;
	}

	*type = actual;

	/* Succeeded: *type holds the resolved packed scalar type. */
	return true;
}

/* Resolves and checks the element type and index of a subscript expression. */
static bool
gpu_subscript_type(
	struct gpu_emit *e,
	struct ast_expr *x,
	int expected,
	int *type)
{
	struct ast_expr *base;
	int p;
	int shared;
	int index_type;
	int actual;
	bool ok;

	/* Require a symbol base for device pointer or shared array indexing. */
	base = x->val.binary.expr[0];
	if (base == NULL ||
	    base->type != AST_EXPR_TERM ||
	    base->val.term.term == NULL ||
	    base->val.term.term->type != AST_TERM_SYMBOL) {
		gpu_error(e, "Raw GPU subscript base must be a _ptr parameter or shared array.");
		return false;
	}

	/* Resolve the base as either a __shared array or a device _ptr parameter. */
	p = gpu_param(e, base->val.term.term->val.symbol);
	shared = gpu_shared(e, base->val.term.term->val.symbol);
	if (p < 0 && shared >= 0) {
		actual = e->shared_type[shared];
	} else if (p >= 0 &&
		   e->func->val.func.param_accel_transport[p] == ACCEL_TRANSPORT_DEVICE_PTR) {
		actual = e->func->val.func.param_packed_type[p];
	} else {
		gpu_error(e, "Raw GPU subscript base must be a _ptr parameter or shared array.");
		return false;
	}

	/* Require an int32 index expression. */
	ok = gpu_expr_type(e, x->val.binary.expr[1], NOCT_PACKED_INT32, &index_type);
	if (!ok)
		return false;

	/* Enforce the caller's expected element type when specified. */
	if (expected != 0 && actual != expected) {
		gpu_error(e, "Raw GPU expression type does not match its context.");
		return false;
	}

	*type = actual;

	/* Succeeded: *type holds the element type of the subscripted buffer. */
	return true;
}

/* Type-checks a binary expression and determines operand and result types. */
static bool
gpu_binary_types(
	struct gpu_emit *e,
	struct ast_expr *x,
	int expected,
	int *operand_type,
	int *result_type)
{
	int left_type;
	int right_type;
	int selected;
	bool is_logic;
	bool is_compare;
	bool is_bitwise;
	bool left_int_lit;
	bool right_int_lit;
	bool ok;

	/* Logical operators require int32 operands and produce int32. */
	is_logic = gpu_is_logic(x->type);
	if (is_logic) {
		ok = gpu_expr_type(e, x->val.binary.expr[0], NOCT_PACKED_INT32, &left_type);
		if (!ok)
			return false;

		ok = gpu_expr_type(e, x->val.binary.expr[1], NOCT_PACKED_INT32, &right_type);
		if (!ok)
			return false;

		*operand_type = NOCT_PACKED_INT32;
		*result_type = NOCT_PACKED_INT32;
		return true;
	}

	/* Propagate a known non-comparison expected type into both operands. */
	is_compare = gpu_is_compare(x->type);
	is_bitwise = gpu_is_bitwise(x->type);
	if (!is_compare && expected != 0) {
		if (is_bitwise && expected == NOCT_PACKED_FLOAT32) {
			gpu_error(e, "Raw GPU bitwise operands must be integers.");
			return false;
		}

		ok = gpu_expr_type(e, x->val.binary.expr[0], expected, &left_type);
		if (!ok)
			return false;

		ok = gpu_expr_type(e, x->val.binary.expr[1], expected, &right_type);
		if (!ok)
			return false;

		*operand_type = expected;
		*result_type = expected;
		return true;
	}

	/* Infer both operand types independently when no target type is forced. */
	ok = gpu_expr_type(e, x->val.binary.expr[0], 0, &left_type);
	if (!ok)
		return false;

	ok = gpu_expr_type(e, x->val.binary.expr[1], 0, &right_type);
	if (!ok)
		return false;

	/* Select the wider operand type among float32, uint32, and int32. */
	if (left_type == NOCT_PACKED_FLOAT32 || right_type == NOCT_PACKED_FLOAT32)
		selected = NOCT_PACKED_FLOAT32;
	else if (left_type == NOCT_PACKED_UINT32 || right_type == NOCT_PACKED_UINT32)
		selected = NOCT_PACKED_UINT32;
	else
		selected = NOCT_PACKED_INT32;

	/* Allow mismatched types only when the int32 side is a bare integer literal. */
	if (left_type != right_type) {
		left_int_lit = left_type == NOCT_PACKED_INT32 && gpu_is_int_literal(x->val.binary.expr[0]);
		right_int_lit = right_type == NOCT_PACKED_INT32 && gpu_is_int_literal(x->val.binary.expr[1]);
		if (!left_int_lit && !right_int_lit) {
			gpu_error(e, "Raw GPU binary operands have incompatible types.");
			return false;
		}
	}

	/* Reject float32 operands for bitwise and modulo operators. */
	if (is_bitwise && selected == NOCT_PACKED_FLOAT32) {
		gpu_error(e, "Raw GPU bitwise operands must be integers.");
		return false;
	}

	/* Compute the final operand and result types and check context match. */
	*operand_type = selected;
	*result_type = is_compare ? NOCT_PACKED_INT32 : selected;
	if (expected != 0 && *result_type != expected) {
		gpu_error(e, "Raw GPU expression type does not match its context.");
		return false;
	}

	/* Succeeded: operand and result types are validated. */
	return true;
}

/* Type-checks an AST expression and resolves its packed scalar type. */
static bool
gpu_expr_type(
	struct gpu_emit *e,
	struct ast_expr *x,
	int expected,
	int *type)
{
	struct ast_term *t;
	struct ast_expr *arg;
	const struct accel_op_desc *op;
	const char *glsl;
	const char *op_str;
	const char *fn;
	char msg[256];
	int actual;
	int operand_type;
	int count;
	uint32_t float_bits;
	bool ok;
	bool is_bits_call;

	/* Reject missing expressions. */
	if (x == NULL) {
		gpu_error(e, "Missing raw GPU expression.");
		return false;
	}

	/* Type-check terminal literals and symbol references. */
	if (x->type == AST_EXPR_TERM) {
		t = x->val.term.term;
		if (t == NULL) {
			gpu_error(e, "Missing raw GPU term.");
			return false;
		}

		if (t->type == AST_TERM_INT) {
			actual = expected != 0 ? expected : NOCT_PACKED_INT32;
			*type = actual;
			return true;
		}

		if (t->type == AST_TERM_FLOAT) {
			if (expected != 0 && expected != NOCT_PACKED_FLOAT32) {
				gpu_error(e, "Raw GPU expression type does not match its context.");
				return false;
			}

			*type = NOCT_PACKED_FLOAT32;
			return true;
		}

		if (t->type == AST_TERM_SYMBOL) {
			ok = gpu_symbol_type(e, t->val.symbol, expected, type);
			return ok;
		}

		gpu_error(e, "Unsupported raw GPU literal.");
		return false;
	}

	/* Type-check thread/group indexing intrinsics as int32. */
	if (x->type == AST_EXPR_DOT) {
		ok = gpu_intrinsic_name(e, x, &glsl);
		if (!ok)
			return false;

		if (expected != 0 && expected != NOCT_PACKED_INT32) {
			gpu_error(e, "Raw GPU expression type does not match its context.");
			return false;
		}

		*type = NOCT_PACKED_INT32;
		return true;
	}

	/* Unwrap parenthesized expressions. */
	if (x->type == AST_EXPR_PAR) {
		ok = gpu_expr_type(e, x->val.par.expr, expected, type);
		return ok;
	}

	/* Type-check unary negation, rejecting uint32 operands. */
	if (x->type == AST_EXPR_NEG) {
		ok = gpu_expr_type(e, x->val.unary.expr, expected, &actual);
		if (!ok)
			return false;

		if (actual == NOCT_PACKED_UINT32) {
			gpu_error(e, "Raw GPU unary minus does not accept uint32.");
			return false;
		}

		*type = actual;
		return true;
	}

	/* Type-check logical negation as an int32 operation. */
	if (x->type == AST_EXPR_NOT) {
		ok = gpu_expr_type(e, x->val.unary.expr, NOCT_PACKED_INT32, &actual);
		if (!ok)
			return false;

		if (expected != 0 && expected != NOCT_PACKED_INT32) {
			gpu_error(e, "Raw GPU expression type does not match its context.");
			return false;
		}

		*type = NOCT_PACKED_INT32;
		return true;
	}

	/* Type-check buffer and shared-array subscripts. */
	if (x->type == AST_EXPR_SUBSCR) {
		ok = gpu_subscript_type(e, x, expected, type);
		return ok;
	}

	/* Type-check Accel.float32FromBits and registered Accel math calls. */
	if (x->type == AST_EXPR_CALL) {
		is_bits_call = gpu_float32_bits_call(x);
		if (is_bits_call) {
			count = gpu_arg_count(x->val.call.arg_list);
			if (count != 1) {
				gpu_error(e, "Accel.float32FromBits() expects 1 int32 argument.");
				return false;
			}

			arg = x->val.call.arg_list != NULL ? x->val.call.arg_list->list : NULL;
			ok = gpu_float32_bits_literal(e, arg, &float_bits);
			if (!ok)
				return false;

			if (expected != 0 && expected != NOCT_PACKED_FLOAT32) {
				gpu_error(e, "Raw GPU expression type does not match its context.");
				return false;
			}

			*type = NOCT_PACKED_FLOAT32;
			return true;
		}

		op = gpu_math_call(e, x, true);
		if (op == NULL) {
			if (e->error_size == 0 || e->error[0] == '\0')
				gpu_error(e, "Ordinary calls are unsupported inside __gpu func.");
			return false;
		}

		count = gpu_arg_count(x->val.call.arg_list);
		if (count != op->arity) {
			snprintf(msg,
				 sizeof(msg),
				 "%s() expects %d float32 argument(s).",
				 op->source_spelling,
				 op->arity);
			gpu_error(e, msg);
			return false;
		}

		fn = accel_op_glsl_function(op);
		if ((op->capabilities & ACCEL_OP_CAP_RAW_GLSL) == 0 || fn == NULL) {
			gpu_error_name(e,
				       "GPU math operation '%s' is registered but not supported in this stage.",
				       op->source_spelling);
			return false;
		}

		/* Verify every math argument has type float32. */
		for (arg = x->val.call.arg_list != NULL ? x->val.call.arg_list->list : NULL;
		     arg != NULL;
		     arg = arg->next) {
			ok = gpu_expr_type(e, arg, NOCT_PACKED_FLOAT32, &actual);
			if (!ok)
				return false;
		}

		if (expected != 0 && expected != NOCT_PACKED_FLOAT32) {
			gpu_error(e, "Raw GPU expression type does not match its context.");
			return false;
		}

		*type = NOCT_PACKED_FLOAT32;
		return true;
	}

	/* Type-check binary expressions. */
	op_str = gpu_op(x->type);
	if (op_str != NULL) {
		ok = gpu_binary_types(e, x, expected, &operand_type, &actual);
		if (!ok)
			return false;

		*type = actual;
		return true;
	}

	/* Reject any remaining unsupported expression kind. */
	gpu_error(e, "Unsupported expression in raw GPU function.");
	return false;
}

/* Emits a finite floating-point literal with a decimal point or exponent. */
static bool
gpu_put_float(
	struct gpu_emit *e,
	float value)
{
	char text[64];
	char *p;
	bool ok;

	/* Reject NaN and infinite float literals. */
	if (value != value || value > FLT_MAX || value < -FLT_MAX) {
		gpu_error(e, "Non-finite raw GPU source literal is unsupported.");
		return false;
	}

	/* Format with 9 significant digits and normalize any locale comma. */
	snprintf(text, sizeof(text), "%.9g", (double)value);
	for (p = text; *p != '\0'; p++) {
		if (*p == ',')
			*p = '.';
	}

	/* Append .0 when the formatted text looks like an integer. */
	if (strchr(text, '.') == NULL &&
	    strchr(text, 'e') == NULL &&
	    strchr(text, 'E') == NULL) {
		ok = gpu_put(e, "%s.0", text);
		return ok;
	}

	ok = gpu_put(e, "%s", text);

	/* Report whether the formatted float literal was emitted. */
	return ok;
}

/* Emits a shader reference to a scalar parameter or local variable. */
static bool
gpu_symbol_expr(
	struct gpu_emit *e,
	const char *name)
{
	int p;
	int local;
	bool ok;

	/* Emit push-constant or cbuffer access for scalar parameters. */
	p = gpu_param(e, name);
	if (p >= 0) {
		if (e->hlsl)
			ok = gpu_put(e, "pc_p%d", p);
		else
			ok = gpu_put(e, "pc.p%d", p);
		return ok;
	}

	/* Emit the numbered local variable name. */
	local = gpu_local(e, name);
	if (local < 0) {
		gpu_error_name(e, "Unknown or out-of-scope raw GPU symbol '%s'.", name);
		return false;
	}

	ok = gpu_put(e, "v%d", local);

	/* Report whether the symbol expression was emitted. */
	return ok;
}

/* Emits shader source for a validated AST expression. */
static bool
gpu_expr(
	struct gpu_emit *e,
	struct ast_expr *x,
	int expected)
{
	struct ast_term *t;
	struct ast_expr *base;
	struct ast_expr *arg;
	const struct accel_op_desc *math_op;
	const char *op;
	const char *glsl;
	const char *fn;
	int p;
	int shared;
	int actual;
	int operand_type;
	int result_type;
	uint32_t float_bits;
	bool ok;
	bool is_bits_call;

	/* Emit terminal literals and symbol references. */
	actual = expected;
	if (x->type == AST_EXPR_TERM) {
		t = x->val.term.term;
		if (t->type == AST_TERM_INT) {
			if (actual == NOCT_PACKED_UINT32) {
				ok = gpu_put(e, "uint(%d)", t->val.i);
				return ok;
			}
			if (actual == NOCT_PACKED_FLOAT32) {
				ok = gpu_put(e, "float(%d)", t->val.i);
				return ok;
			}

			ok = gpu_put(e, "%d", t->val.i);
			return ok;
		}

		if (t->type == AST_TERM_FLOAT) {
			ok = gpu_put_float(e, t->val.f);
			return ok;
		}

		ok = gpu_symbol_expr(e, t->val.symbol);
		return ok;
	}

	/* Emit thread/group indexing intrinsics cast to int. */
	if (x->type == AST_EXPR_DOT) {
		ok = gpu_intrinsic_name(e, x, &glsl);
		if (!ok)
			return false;

		ok = gpu_put(e, "int(%s)", glsl);
		return ok;
	}

	/* Emit parenthesized subexpressions. */
	if (x->type == AST_EXPR_PAR) {
		ok = gpu_put(e, "(");
		if (!ok)
			return false;

		ok = gpu_expr(e, x->val.par.expr, expected);
		if (!ok)
			return false;

		ok = gpu_put(e, ")");
		return ok;
	}

	/* Emit unary negation or logical NOT. */
	if (x->type == AST_EXPR_NEG || x->type == AST_EXPR_NOT) {
		ok = gpu_put(e, x->type == AST_EXPR_NEG ? "(-" : "(!");
		if (!ok)
			return false;

		ok = gpu_expr(e, x->val.unary.expr, expected);
		if (!ok)
			return false;

		ok = gpu_put(e, ")");
		return ok;
	}

	/* Emit shared-array or device-buffer subscripts and record reads. */
	if (x->type == AST_EXPR_SUBSCR) {
		base = x->val.binary.expr[0];
		p = gpu_param(e, base->val.term.term->val.symbol);
		shared = gpu_shared(e, base->val.term.term->val.symbol);
		if (p < 0 && shared >= 0) {
			ok = gpu_put(e, "s%d[", shared);
			if (!ok)
				return false;

			ok = gpu_expr(e, x->val.binary.expr[1], NOCT_PACKED_INT32);
			if (!ok)
				return false;

			ok = gpu_put(e, "]");
			return ok;
		}

		e->func->val.func.param_accel_effect[p] |= ACCEL_EFFECT_READ;
		if (e->hlsl)
			ok = gpu_put(e, "p%d[", p);
		else
			ok = gpu_put(e, "p%d.words[", p);
		if (!ok)
			return false;

		ok = gpu_expr(e, x->val.binary.expr[1], NOCT_PACKED_INT32);
		if (!ok)
			return false;

		ok = gpu_put(e, "]");
		return ok;
	}

	/* Emit float32 bit casts or registered Accel math calls. */
	if (x->type == AST_EXPR_CALL) {
		is_bits_call = gpu_float32_bits_call(x);
		if (is_bits_call) {
			arg = x->val.call.arg_list != NULL ? x->val.call.arg_list->list : NULL;
			ok = gpu_float32_bits_literal(e, arg, &float_bits);
			if (!ok)
				return false;

			if (e->hlsl)
				ok = gpu_put(e, "asfloat(0x%08xu)", (unsigned int)float_bits);
			else
				ok = gpu_put(e, "uintBitsToFloat(0x%08xu)", (unsigned int)float_bits);
			return ok;
		}

		math_op = gpu_math_call(e, x, false);
		fn = accel_op_glsl_function(math_op);
		ok = gpu_put(e, "%s(", fn);
		if (!ok)
			return false;

		/* Emit each float32 argument separated by commas. */
		for (arg = x->val.call.arg_list != NULL ? x->val.call.arg_list->list : NULL;
		     arg != NULL;
		     arg = arg->next) {
			if (arg != x->val.call.arg_list->list) {
				ok = gpu_put(e, ", ");
				if (!ok)
					return false;
			}

			ok = gpu_expr(e, arg, NOCT_PACKED_FLOAT32);
			if (!ok)
				return false;
		}

		/* Record usage so the caller emits any required helper function. */
		if (math_op->function_id > ACCEL_MATH_NONE &&
		    math_op->function_id < ACCEL_MATH_ID_LIMIT)
			e->used_math[math_op->function_id] = true;

		ok = gpu_put(e, ")");
		return ok;
	}

	/* Emit parenthesized binary expressions with resolved operand types. */
	op = gpu_op(x->type);
	if (op != NULL) {
		if (gpu_is_compare(x->type) ||
		    gpu_is_logic(x->type) ||
		    expected == 0) {
			ok = gpu_binary_types(e, x, expected, &operand_type, &result_type);
			if (!ok)
				return false;
		} else {
			operand_type = expected;
			result_type = expected;
		}

		ok = gpu_put(e, "(");
		if (!ok)
			return false;

		ok = gpu_expr(e, x->val.binary.expr[0], operand_type);
		if (!ok)
			return false;

		ok = gpu_put(e, " %s ", op);
		if (!ok)
			return false;

		ok = gpu_expr(e, x->val.binary.expr[1], operand_type);
		if (!ok)
			return false;

		ok = gpu_put(e, ")");
		return ok;
	}

	/* Reject any remaining unsupported expression kind. */
	gpu_error(e, "Unsupported expression in raw GPU function.");
	return false;
}

/* Validates and emits an assignment target, returning its element type. */
static bool
gpu_store_lhs(
	struct gpu_emit *e,
	struct ast_expr *x,
	int *type)
{
	struct ast_expr *base;
	const char *name;
	int p;
	int shared;
	int local;
	int index_type;
	bool ok;

	/* Reject missing assignment targets. */
	if (x == NULL) {
		gpu_error(e, "Raw GPU assignment target is missing.");
		return false;
	}

	/* Handle assignment to a mutable local variable. */
	if (x->type == AST_EXPR_TERM &&
	    x->val.term.term != NULL &&
	    x->val.term.term->type == AST_TERM_SYMBOL) {
		name = x->val.term.term->val.symbol;
		local = gpu_local(e, name);
		if (local < 0) {
			gpu_error_name(e, "Assignment to undeclared or out-of-scope raw GPU local '%s'.", name);
			return false;
		}

		if (!e->local[local].is_var) {
			gpu_error_name(e, "Raw GPU local '%s' is immutable.", name);
			return false;
		}

		*type = e->local[local].type;
		ok = gpu_put(e, "v%d", local);
		return ok;
	}

	/* Require a subscript expression for all non-local stores. */
	if (x->type != AST_EXPR_SUBSCR) {
		gpu_error(e, "Raw GPU assignment target is unsupported.");
		return false;
	}

	/* Require a symbol base for the subscripted store target. */
	base = x->val.binary.expr[0];
	if (base == NULL ||
	    base->type != AST_EXPR_TERM ||
	    base->val.term.term == NULL ||
	    base->val.term.term->type != AST_TERM_SYMBOL) {
		gpu_error(e, "Raw GPU store base must be a _ptr parameter or shared array.");
		return false;
	}

	/* Handle stores to __shared arrays. */
	name = base->val.term.term->val.symbol;
	p = gpu_param(e, name);
	shared = gpu_shared(e, name);
	if (p < 0 && shared >= 0) {
		*type = e->shared_type[shared];
		ok = gpu_expr_type(e, x->val.binary.expr[1], NOCT_PACKED_INT32, &index_type);
		if (!ok)
			return false;

		ok = gpu_put(e, "s%d[", shared);
		if (!ok)
			return false;

		ok = gpu_expr(e, x->val.binary.expr[1], NOCT_PACKED_INT32);
		if (!ok)
			return false;

		ok = gpu_put(e, "]");
		return ok;
	}

	/* Require a device _ptr parameter for global buffer stores. */
	if (p < 0 ||
	    e->func->val.func.param_accel_transport[p] != ACCEL_TRANSPORT_DEVICE_PTR) {
		gpu_error(e, "Raw GPU store base must be a _ptr parameter or shared array.");
		return false;
	}

	/* Validate the index and record a write effect on the buffer parameter. */
	*type = e->func->val.func.param_packed_type[p];
	ok = gpu_expr_type(e, x->val.binary.expr[1], NOCT_PACKED_INT32, &index_type);
	if (!ok)
		return false;

	e->func->val.func.param_accel_effect[p] |= ACCEL_EFFECT_WRITE;
	if (e->hlsl)
		ok = gpu_put(e, "p%d[", p);
	else
		ok = gpu_put(e, "p%d.words[", p);
	if (!ok)
		return false;

	ok = gpu_expr(e, x->val.binary.expr[1], NOCT_PACKED_INT32);
	if (!ok)
		return false;

	ok = gpu_put(e, "]");

	/* Report whether the store target was emitted. */
	return ok;
}

/* Extracts a compile-time integer constant for ranged-for loop bounds. */
static bool
gpu_const_int(
	struct gpu_emit *e,
	struct ast_expr *x,
	int *value)
{
	struct ast_term *term;

	/* Accept a bare integer literal and reject long literals. */
	if (x != NULL &&
	    x->type == AST_EXPR_TERM &&
	    x->val.term.term != NULL) {
		term = x->val.term.term;
		if (term->type == AST_TERM_INT) {
			*value = term->val.i;
			return true;
		}
		if (term->type == AST_TERM_LONG) {
			gpu_error(e, "Raw GPU loop bound exceeds the int range.");
			return false;
		}
	}

	/* Accept a negated integer literal. */
	if (x != NULL &&
	    x->type == AST_EXPR_NEG &&
	    x->val.unary.expr != NULL &&
	    x->val.unary.expr->type == AST_EXPR_TERM &&
	    x->val.unary.expr->val.term.term != NULL &&
	    x->val.unary.expr->val.term.term->type == AST_TERM_INT) {
		*value = -x->val.unary.expr->val.term.term->val.i;
		return true;
	}

	/* Reject non-constant loop bounds. */
	gpu_error(e, "Raw GPU ranged-for bounds must be compile-time int constants.");
	return false;
}

/* Emits a nested statement list inside a fresh lexical scope. */
static bool
gpu_branch(
	struct gpu_emit *e,
	struct ast_stmt_list *list,
	int indent)
{
	bool ok;

	/* Enter a child lexical scope for the branch body. */
	ok = gpu_scope_push(e);
	if (!ok)
		return false;

	/* Emit the branch statements and restore the enclosing scope. */
	ok = gpu_stmts(e, list, indent);
	gpu_scope_pop(e);

	/* Report whether the branch statements emitted cleanly. */
	return ok;
}

/* Validates and emits shader source for a list of AST statements. */
static bool
gpu_stmts(
	struct gpu_emit *e,
	struct ast_stmt_list *list,
	int indent)
{
	struct ast_stmt *s;
	struct ast_stmt *previous;
	struct ast_term *name;
	const char *tn;
	int type;
	int local;
	int start;
	int stop;
	int cond_type;
	int cmp_int;
	int cmp_float;
	int cmp;
	bool ok;

	/* Treat an empty statement list as a no-op. */
	if (list == NULL)
		return true;

	/* Emit each statement in sequence while tracking else-if chaining. */
	previous = NULL;
	for (s = list->list; s != NULL; s = s->next) {
		/* Dispatch emission by AST statement kind. */
		switch (s->type) {
		case AST_STMT_EMPTY:
			break;
		case AST_STMT_ASSIGN:
			if (s->val.assign.is_shared) {
				if (indent != 4) {
					gpu_error(e, "__shared declarations must be at function scope.");
					return false;
				}
				break;
			}

			if ((s->val.assign.is_var || s->val.assign.is_let) &&
			    s->val.assign.lhs != NULL &&
			    s->val.assign.lhs->type == AST_EXPR_TERM) {
				name = s->val.assign.lhs->val.term.term;
				tn = s->val.assign.type_name;
				if (name == NULL ||
				    name->type != AST_TERM_SYMBOL ||
				    tn == NULL) {
					gpu_error(e, "Raw GPU locals require int or float type annotations.");
					return false;
				}

				cmp_int = strcmp(tn, "int");
				cmp_float = strcmp(tn, "float");
				if (cmp_int != 0 && cmp_float != 0) {
					gpu_error(e, "Raw GPU locals require int or float type annotations.");
					return false;
				}

				if (cmp_float == 0)
					type = NOCT_PACKED_FLOAT32;
				else
					type = NOCT_PACKED_INT32;

				ok = gpu_expr_type(e, s->val.assign.rhs, type, &cond_type);
				if (!ok)
					return false;

				local = gpu_add_local(e, name->val.symbol, type, s->val.assign.is_var);
				if (local < 0)
					return false;

				ok = gpu_put(e, "%*s%s v%d = ", indent, "", tn, local);
				if (!ok)
					return false;

				ok = gpu_expr(e, s->val.assign.rhs, type);
				if (!ok)
					return false;

				ok = gpu_put(e, ";\n");
				if (!ok)
					return false;
			} else {
				ok = gpu_put(e, "%*s", indent, "");
				if (!ok)
					return false;

				ok = gpu_store_lhs(e, s->val.assign.lhs, &type);
				if (!ok)
					return false;

				ok = gpu_expr_type(e, s->val.assign.rhs, type, &cond_type);
				if (!ok)
					return false;

				ok = gpu_put(e, " = ");
				if (!ok)
					return false;

				ok = gpu_expr(e, s->val.assign.rhs, type);
				if (!ok)
					return false;

				ok = gpu_put(e, ";\n");
				if (!ok)
					return false;
			}
			break;
		case AST_STMT_IF:
			ok = gpu_expr_type(e, s->val.if_.cond, NOCT_PACKED_INT32, &cond_type);
			if (!ok)
				return false;

			ok = gpu_put(e, "%*sif (", indent, "");
			if (!ok)
				return false;

			ok = gpu_expr(e, s->val.if_.cond, NOCT_PACKED_INT32);
			if (!ok)
				return false;

			ok = gpu_put(e, ") {\n");
			if (!ok)
				return false;

			ok = gpu_branch(e, s->val.if_.stmt_list, indent + 4);
			if (!ok)
				return false;

			ok = gpu_put(e, "%*s}\n", indent, "");
			if (!ok)
				return false;
			break;
		case AST_STMT_ELIF:
			if (previous == NULL ||
			    (previous->type != AST_STMT_IF &&
			     previous->type != AST_STMT_ELIF)) {
				gpu_error(e, "else-if block appeared without a raw GPU if block.");
				return false;
			}

			ok = gpu_expr_type(e, s->val.elif.cond, NOCT_PACKED_INT32, &cond_type);
			if (!ok)
				return false;

			ok = gpu_put(e, "%*selse if (", indent, "");
			if (!ok)
				return false;

			ok = gpu_expr(e, s->val.elif.cond, NOCT_PACKED_INT32);
			if (!ok)
				return false;

			ok = gpu_put(e, ") {\n");
			if (!ok)
				return false;

			ok = gpu_branch(e, s->val.elif.stmt_list, indent + 4);
			if (!ok)
				return false;

			ok = gpu_put(e, "%*s}\n", indent, "");
			if (!ok)
				return false;
			break;
		case AST_STMT_ELSE:
			if (previous == NULL ||
			    (previous->type != AST_STMT_IF &&
			     previous->type != AST_STMT_ELIF)) {
				gpu_error(e, "else block appeared without a raw GPU if block.");
				return false;
			}

			ok = gpu_put(e, "%*selse {\n", indent, "");
			if (!ok)
				return false;

			ok = gpu_branch(e, s->val.else_.stmt_list, indent + 4);
			if (!ok)
				return false;

			ok = gpu_put(e, "%*s}\n", indent, "");
			if (!ok)
				return false;
			break;
		case AST_STMT_FOR:
			if (!s->val.for_.is_range) {
				gpu_error(e, "Collection iteration is unsupported inside __gpu func.");
				return false;
			}

			ok = gpu_const_int(e, s->val.for_.start, &start);
			if (!ok)
				return false;

			ok = gpu_const_int(e, s->val.for_.stop, &stop);
			if (!ok)
				return false;

			if (start < 0 || stop < 0) {
				gpu_error(e, "Raw GPU ranged-for bounds must be non-negative.");
				return false;
			}

			if (start > stop) {
				gpu_error(e, "Raw GPU ranged-for start must not exceed stop.");
				return false;
			}

			if (e->loop_depth >= GPU_LOOP_MAX) {
				gpu_error(e, "Raw GPU loop-nesting limit exceeded.");
				return false;
			}

			ok = gpu_scope_push(e);
			if (!ok)
				return false;

			e->loop_depth++;
			local = gpu_add_local(e, s->val.for_.counter_symbol, NOCT_PACKED_INT32, false);
			if (local < 0) {
				e->loop_depth--;
				gpu_scope_pop(e);
				return false;
			}

			ok = gpu_put(e,
				     "%*sfor (int v%d = %d; v%d < %d; v%d++) {\n",
				     indent,
				     "",
				     local,
				     start,
				     local,
				     stop,
				     local);
			if (!ok) {
				e->loop_depth--;
				gpu_scope_pop(e);
				return false;
			}

			ok = gpu_stmts(e, s->val.for_.stmt_list, indent + 4);
			if (!ok) {
				e->loop_depth--;
				gpu_scope_pop(e);
				return false;
			}

			ok = gpu_put(e, "%*s}\n", indent, "");
			if (!ok) {
				e->loop_depth--;
				gpu_scope_pop(e);
				return false;
			}

			e->loop_depth--;
			gpu_scope_pop(e);
			break;
		case AST_STMT_RETURN:
			if (s->val.return_.has_value) {
				gpu_error(e, "Raw GPU functions cannot return a value.");
				return false;
			}

			if (indent != 4 || s->next != NULL)
				e->has_nonfinal_return = true;

			ok = gpu_put(e, "%*sreturn;\n", indent, "");
			if (!ok)
				return false;
			break;
		case AST_STMT_EXPR:
			if (s->val.expr.expr == NULL ||
			    s->val.expr.expr->type != AST_EXPR_CALL ||
			    s->val.expr.expr->val.call.arg_list != NULL ||
			    s->val.expr.expr->val.call.func == NULL ||
			    s->val.expr.expr->val.call.func->type != AST_EXPR_TERM ||
			    s->val.expr.expr->val.call.func->val.term.term == NULL ||
			    s->val.expr.expr->val.call.func->val.term.term->type != AST_TERM_SYMBOL) {
				gpu_error(e, "Only syncthreads() is allowed as a raw GPU expression statement.");
				return false;
			}

			cmp = strcmp(s->val.expr.expr->val.call.func->val.term.term->val.symbol, "syncthreads");
			if (cmp != 0) {
				gpu_error(e, "Only syncthreads() is allowed as a raw GPU expression statement.");
				return false;
			}

			if (indent != 4) {
				gpu_error(e, "syncthreads() must be at top-level uniform control flow.");
				return false;
			}

			/* Record that this kernel uses a workgroup barrier. */
			e->has_barrier = true;
			if (e->hlsl)
				ok = gpu_put(e, "%*sGroupMemoryBarrierWithGroupSync();\n", indent, "");
			else
				ok = gpu_put(e, "%*smemoryBarrierShared(); barrier();\n", indent, "");
			if (!ok)
				return false;
			break;
		default:
			gpu_error(e, "Unsupported statement in raw GPU function.");
			return false;
		}

		previous = s;
	}

	/* Succeeded: all statements in the list were emitted. */
	return true;
}

/* Collects and validates top-level __shared array declarations. */
static bool
gpu_collect_shared(
	struct gpu_emit *body,
	struct ast_func *afunc)
{
	struct ast_stmt *stmt;
	struct ast_expr *lhs;
	struct ast_expr *rhs;
	struct ast_expr *fn;
	struct ast_expr *arg;
	const char *shared_type_name;
	const char *shared_name;
	bool saw_executable;
	bool reserved;
	int param_index;
	int shared_index;
	int cmp;

	/* Scan top-level statements to gather __shared declarations before code. */
	saw_executable = false;
	for (stmt = afunc->stmt_list != NULL ? afunc->stmt_list->list : NULL;
	     stmt != NULL;
	     stmt = stmt->next) {
		if (stmt->type != AST_STMT_EMPTY &&
		    !(stmt->type == AST_STMT_ASSIGN && stmt->val.assign.is_shared))
			saw_executable = true;

		if (stmt->type != AST_STMT_ASSIGN || !stmt->val.assign.is_shared)
			continue;

		if (saw_executable) {
			gpu_error(body, "__shared declarations must precede executable statements.");
			return false;
		}

		if (body->shared_count == NOCT_ARG_MAX) {
			gpu_error(body, "Too many raw GPU shared declarations.");
			return false;
		}

		/* Require a symbol LHS and a single-argument call RHS. */
		lhs = stmt->val.assign.lhs;
		rhs = stmt->val.assign.rhs;
		if (lhs == NULL ||
		    lhs->type != AST_EXPR_TERM ||
		    lhs->val.term.term == NULL ||
		    lhs->val.term.term->type != AST_TERM_SYMBOL ||
		    rhs == NULL ||
		    rhs->type != AST_EXPR_CALL ||
		    rhs->val.call.arg_list == NULL ||
		    rhs->val.call.arg_list->list == NULL ||
		    rhs->val.call.arg_list->list->next != NULL) {
			gpu_error(body, "Invalid __shared declaration.");
			return false;
		}

		/* Ensure the shared array name does not collide with reserved or existing names. */
		shared_name = lhs->val.term.term->val.symbol;
		reserved = gpu_reserved_name(shared_name);
		param_index = gpu_param(body, shared_name);
		shared_index = gpu_shared(body, shared_name);
		if (reserved || param_index >= 0 || shared_index >= 0) {
			gpu_error_name(body, "Invalid or duplicate raw GPU shared name '%s'.", shared_name);
			return false;
		}

		/* Validate that the initializer is Accel.<type>(positive_int). */
		fn = rhs->val.call.func;
		arg = rhs->val.call.arg_list->list;
		if (fn == NULL ||
		    fn->type != AST_EXPR_DOT ||
		    fn->val.dot.obj == NULL ||
		    fn->val.dot.obj->type != AST_EXPR_TERM ||
		    fn->val.dot.obj->val.term.term == NULL ||
		    fn->val.dot.obj->val.term.term->type != AST_TERM_SYMBOL) {
			gpu_error(body, "__shared requires Accel.int32/uint32/float32(positive constant).");
			return false;
		}

		cmp = strcmp(fn->val.dot.obj->val.term.term->val.symbol, "Accel");
		if (cmp != 0 ||
		    arg->type != AST_EXPR_TERM ||
		    arg->val.term.term == NULL ||
		    arg->val.term.term->type != AST_TERM_INT ||
		    arg->val.term.term->val.i <= 0) {
			gpu_error(body, "__shared requires Accel.int32/uint32/float32(positive constant).");
			return false;
		}

		/* Record the element type, name, and static length. */
		shared_type_name = fn->val.dot.symbol;
		cmp = strcmp(shared_type_name, "int32");
		if (cmp == 0) {
			body->shared_type[body->shared_count] = NOCT_PACKED_INT32;
		} else {
			cmp = strcmp(shared_type_name, "uint32");
			if (cmp == 0) {
				body->shared_type[body->shared_count] = NOCT_PACKED_UINT32;
			} else {
				cmp = strcmp(shared_type_name, "float32");
				if (cmp == 0) {
					body->shared_type[body->shared_count] = NOCT_PACKED_FLOAT32;
				} else {
					gpu_error(body, "__shared supports int32, uint32, or float32.");
					return false;
				}
			}
		}

		body->shared_name[body->shared_count] = shared_name;
		body->shared_length[body->shared_count] = (uint32_t)arg->val.term.term->val.i;
		body->shared_count++;
	}

	/* Succeeded: all __shared declarations are recorded. */
	return true;
}
