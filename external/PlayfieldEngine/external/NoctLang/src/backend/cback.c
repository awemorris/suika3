/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * cback: C translation backend
 */

#include <noct/noct.h>
#include "ast.h"
#include "hir.h"
#include "lir.h"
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
 * False assertion sentinel.
 */
#define NEVER_COME_HERE		0

/* Maximum number of arguments supported by a translated call. */
#define CBACK_ARG_MAX		32

/* Maximum number of functions retained for AOT registration. */
#define FUNC_MAX		4096

/*
 * One translated Noct function recorded for AOT registration.
 *
 * Entries are appended as functions are translated and released together
 * when the backend finalizes or restarts.
 */
struct c_func {
	char *name;
	char *c_name;
	uint32_t param_count;
	uint32_t tmpvar_size;
	char *param_name[CBACK_ARG_MAX];
	bool is_fast;
	void *fast_info;
};

/* Error message printed when bytecode decoding encounters a truncated stream. */
static const char BROKEN_BYTECODE[] = "Broken bytecode.";

/*
 * Table of translated functions waiting to be emitted in init_aot_code().
 *
 * func_count tracks the number of valid entries in func_table and is reset to
 * zero by cback_cleanup_func_table().
 */
static struct c_func func_table[FUNC_MAX];
static uint32_t func_count;

/*
 * Output C source file stream.
 *
 * Opened by noct_cback_start() and closed by noct_cback_finalize(); NULL when
 * no translation is active.
 */
static FILE *fp;

/*
 * Compiler optimization level applied to subsequent translations.
 *
 * Defaults to 1; also controls whether line-number comments are emitted.
 */
static int cback_optimize_level = 1;

/* Whether OP_LINEINFO comments are emitted into the generated C output. */
static bool cback_lineinfo = true;

/* Whether SIMD diagnostic information is requested from the HIR optimizer. */
static bool cback_simd_info;

/*
 * Forward declarations.
 */
static bool cback_translate_func(struct lir_func *func);
static bool cback_visit_bytecode(struct lir_func *func);
static char *cback_make_c_name(const char *name);
static void cback_free_func_entry(struct c_func *func);
static void cback_cleanup_func_table(void);
static bool cback_visit_jmpiftrue_op(struct lir_func *func, uint32_t *pc);
static bool cback_visit_op(struct lir_func *func, uint32_t *pc);
static bool cback_write_aot_init(void);
#if defined(NOCT_USE_OPTIMIZER)
static uint32_t cback_fast_extent_count(const struct fast_signature *signature);
static void cback_write_fast_signature_arrays(const struct fast_signature *signature);
#endif

/*
 * Set the optimization level for subsequent translations.
 *
 * Line information comments are enabled automatically at level 0.
 */
void
noct_cback_set_optimize_level(
	int level)
{
	/* Record the requested optimization level and update lineinfo default. */
	cback_optimize_level = level;
	cback_lineinfo = level == 0;
}

/*
 * Enable or disable line-number comments in generated C output.
 */
void
noct_cback_set_lineinfo(
	bool enable)
{
	/* Store the caller's lineinfo preference. */
	cback_lineinfo = enable;
}

/*
 * Enable or disable SIMD diagnostic output during HIR optimization.
 */
void
noct_cback_set_simd_info(
	bool enable)
{
	/* Store the caller's SIMD diagnostic preference. */
	cback_simd_info = enable;
}

/*
 * Start the C backend and open the output C source file.
 *
 * Clears any leftover function entries and writes the runtime header include.
 */
bool
noct_cback_start(
	const char *fname)
{
	/* Discard any entries left from an earlier translation session. */
	cback_cleanup_func_table();

	/* Open the destination C file for writing. */
	fp = fopen(fname, "wb");
	if (fp == NULL) {
		printf(N_TR("Failed to open file \"%s\".\n"), fname);
		return false;
	}

	/* NOCT_AOT_INTERNAL exposes the head layout of rt_env/rt_frame. */
	fprintf(fp, "#define NOCT_AOT_INTERNAL\n");
	fprintf(fp, "#include <noct/executor.h>\n");
	fprintf(fp, "\n");

	/* Succeeded: output stream is ready for translated functions. */
	return true;
}

/*
 * Translate a Noct source buffer into C functions in the active output file.
 *
 * Parses the source, builds and optimizes HIR, lowers each function to LIR,
 * and emits its C implementation.
 */
bool
noct_cback_translate(
	const char *fname,
	const char *data)
{
	uint32_t hfunc_count;
	uint32_t i;
	struct hir_block *hfunc;
	struct lir_func *lfunc;
	uint32_t require_count;
	bool ok;

	/* Propagate the optimization level to the compiler. */
	lir_set_optimize_level(cback_optimize_level);
	lir_set_lineinfo(cback_lineinfo);

	/* Parse the source buffer into an AST. */
	ok = ast_build(fname, data);
	if (!ok) {
		printf(N_TR("Error: %s:%d: %s\n"), ast_get_file_name(), ast_get_error_line(), ast_get_error_message());
		return false;
	}

	/* Reject require directives because AOT C translation links statically. */
	require_count = ast_get_require_count();
	if (require_count != 0) {
		printf(N_TR("%s"), N_TR("Error: require is not supported by the C transpiler.\n"));
		ast_cleanup();
		return false;
	}

	/* Transform the AST into HIR. */
	ok = hir_build();
	if (!ok) {
		printf(N_TR("Error: %s:%d: %s\n"), hir_get_file_name(), hir_get_error_line(), hir_get_error_message());
		return false;
	}

	/* Translate every HIR function into a C function. */
	hfunc_count = hir_get_function_count();
	for (i = 0; i < hfunc_count; i++) {
		/* Run the HIR optimizer (ABCE; no-op below level 2). */
		hfunc = hir_get_function(i);
		ok = hir_optimize_func(hfunc, cback_optimize_level, cback_simd_info, NULL, NULL);
		if (!ok) {
			printf(N_TR("Error: %s\n"), hir_get_error_message());
			return false;
		}

		/* Transform HIR to LIR (bytecode). */
		ok = lir_build(hfunc, &lfunc);
		if (!ok) {
			printf(N_TR("Error: %s:%d: %s\n"), lir_get_file_name(), lir_get_error_line(), lir_get_error_message());
			return false;
		}

		/* Emit the C function for this LIR unit. */
		ok = cback_translate_func(lfunc);
		if (!ok)
			return false;

		/* Release the LIR unit now that its C code is written. */
		lir_cleanup(lfunc);
	}

	/* Release intermediate AST and HIR state for this source file. */
	hir_cleanup();
	ast_cleanup();

	/* Succeeded: all functions in this file were emitted. */
	return true;
}

/*
 * Finalize the C backend and emit the AOT initialization entry point.
 *
 * Writes init_aot_code(), closes the output file, and frees retained metadata.
 */
bool
noct_cback_finalize(void)
{
	bool ok;

	/* Emit the AOT function registration routine. */
	ok = cback_write_aot_init();
	if (!ok) {
		cback_cleanup_func_table();
		return false;
	}

	/* Close the output stream and release all function table entries. */
	fclose(fp);
	fp = NULL;
	cback_cleanup_func_table();

	/* Succeeded: generated C file is complete. */
	return true;
}

/* Translate one LIR function into a C function definition. */
static bool
cback_translate_func(
	struct lir_func *func)
{
	struct c_func entry;
	uint32_t i;
	bool ok;

	/* Reject functions that exceed the static registration or parameter limits. */
	if (func_count >= FUNC_MAX) {
		printf(N_TR("Too many functions or function parameters.\n"));
		return false;
	}
	if (func->param_count > CBACK_ARG_MAX) {
		printf(N_TR("Too many functions or function parameters.\n"));
		return false;
	}

	/* Reject a function whose frame the runtime would refuse at every call. */
	if (func->tmpvar_size > LIR_TMPVAR_MAX) {
		printf("%s: %s(): %s\n", func->file_name, func->func_name, N_TR("Too many local variables."));
		return false;
	}

	/* Clear the staging entry before populating its metadata. */
	memset(&entry, 0, sizeof(entry));

	/* Encode the Noct symbol name into a portable C identifier. */
	entry.c_name = cback_make_c_name(func->func_name);
	if (entry.c_name == NULL) {
		printf(N_TR("Out of memory.\n"));
		return false;
	}

	/* Copy the original Noct function name for runtime registration. */
	entry.name = strdup(func->func_name);
	if (entry.name == NULL) {
		printf(N_TR("Out of memory.\n"));
		cback_free_func_entry(&entry);
		return false;
	}

	/* Record frame sizing and optimizer fast-path metadata. */
	entry.param_count = func->param_count;
	entry.tmpvar_size = func->tmpvar_size;
	entry.is_fast = false;
	entry.fast_info = NULL;
#if defined(NOCT_USE_OPTIMIZER)
	entry.is_fast = func->is_fast;
	if (entry.is_fast) {
		/* Clone the fast signature metadata so LIR can be freed immediately. */
		entry.fast_info = fast_info_clone(func->fast_info);
		if (entry.fast_info == NULL) {
			printf(N_TR("Out of memory.\n"));
			cback_free_func_entry(&entry);
			return false;
		}
	}
#endif

	/* Copy every parameter name for runtime metadata registration. */
	for (i = 0; i < func->param_count; i++) {
		/* Duplicate the parameter name into the retained entry. */
		entry.param_name[i] = strdup(func->param_name[i]);
		if (entry.param_name[i] == NULL) {
			printf(N_TR("Out of memory.\n"));
			cback_free_func_entry(&entry);
			return false;
		}
	}

	/* Emit the C function header. */
	fprintf(fp, "bool L_%s(struct rt_env *env)\n", entry.c_name);
	fprintf(fp, "{\n");

	/* Root every slot of the frame before the body touches one. */
	fprintf(fp, "    if (!noct_ex_reserve_tmpvar_helper(env, %uu))\n", (unsigned int)func->tmpvar_size);
	fprintf(fp, "        return false;\n");

	/* Translate the bytecode stream into C statements. */
	ok = cback_visit_bytecode(func);
	if (!ok) {
		cback_free_func_entry(&entry);
		return false;
	}

	/* Emit the shared epilogue label and closing brace. */
	fprintf(fp, "/* epilogue */\n");
	fprintf(fp, "  L_pc_%d:\n", func->bytecode_size);
	fprintf(fp, "    return true;\n");
	fprintf(fp, "}\n\n");

	/* Publish the completed entry to the registration table. */
	func_table[func_count] = entry;
	func_count++;

	/* Succeeded: C function emitted and registered. */
	return true;
}

/* Encode a link name as a portable C identifier without losing uniqueness. */
static char *
cback_make_c_name(
	const char *name)
{
	static const char hex[] = "0123456789abcdef";
	size_t len;
	size_t i;
	char *encoded;

	/* Guard against integer overflow when computing the hex buffer size. */
	len = strlen(name);
	if (len > (SIZE_MAX - 2) / 2)
		return NULL;

	/* Allocate space for the 'f' prefix, two hex digits per byte, and NUL. */
	encoded = malloc(len * 2 + 2);
	if (encoded == NULL)
		return NULL;

	/* Encode each byte in hexadecimal after a leading identifier character. */
	encoded[0] = 'f';
	for (i = 0; i < len; i++) {
		encoded[1 + i * 2] = hex[((unsigned char)name[i]) >> 4];
		encoded[2 + i * 2] = hex[((unsigned char)name[i]) & 15];
	}
	encoded[1 + len * 2] = '\0';

	/* Succeeded: caller owns the encoded identifier string. */
	return encoded;
}

/* Release one retained translated-function entry. */
static void
cback_free_func_entry(
	struct c_func *func)
{
	uint32_t i;

	/* Free the function and C identifier strings. */
	free(func->name);
	free(func->c_name);

	/* Release every retained parameter name. */
	for (i = 0; i < CBACK_ARG_MAX; i++)
		free(func->param_name[i]);

#if defined(NOCT_USE_OPTIMIZER)
	/* Release cloned optimizer fast-signature metadata. */
	fast_info_free(func->fast_info);
#endif

	/* Clear the entry so stale pointers cannot be reused. */
	memset(func, 0, sizeof(*func));
}

/* Release all retained translated-function entries. */
static void
cback_cleanup_func_table(void)
{
	uint32_t i;

	/* Release every completed entry. */
	for (i = 0; i < func_count; i++)
		cback_free_func_entry(&func_table[i]);

	/* Reset the active table count. */
	func_count = 0;
}

/* Visit every instruction in a function's bytecode array. */
static bool
cback_visit_bytecode(
	struct lir_func *func)
{
	uint32_t pc;
	bool ok;

	/* Decode and emit each instruction sequentially until bytecode_size. */
	pc = 0;
	while (pc < func->bytecode_size) {
		/* Translate the instruction at the current program counter. */
		ok = cback_visit_op(func, &pc);
		if (!ok)
			return false;
	}

	/* Succeeded: entire bytecode stream translated. */
	return true;
}

/* Read an unsigned 8-bit operand from the bytecode stream. */
static INLINE bool
cback_get_u8(
	struct lir_func *func,
	uint32_t *pc,
	int *val)
{
	/* Verify that one byte remains in the bytecode buffer. */
	if (*pc + 1 > func->bytecode_size) {
		puts(BROKEN_BYTECODE);
		return false;
	}

	/* Decode the byte and advance the program counter. */
	*val = func->bytecode[*pc];
	*pc = *pc + 1;

	/* Succeeded: operand stored in *val. */
	return true;
}

/* Read a 16-bit temporary variable index and validate its slot range. */
static INLINE bool
cback_get_tmpvar(
	struct lir_func *func,
	uint32_t *pc,
	int *val)
{
	/* Verify that two bytes remain in the bytecode buffer. */
	if (*pc + 2 > func->bytecode_size) {
		puts(BROKEN_BYTECODE);
		return false;
	}

	/* Decode the big-endian 16-bit temporary index and check bounds. */
	*val = (int)(((uint32_t)func->bytecode[*pc] << 8) | (uint32_t)func->bytecode[*pc + 1]);
	if ((uint32_t)*val >= (uint32_t)func->tmpvar_size) {
		puts(BROKEN_BYTECODE);
		return false;
	}

	/* Advance past the two-byte operand. */
	*pc = *pc + 2;

	/* Succeeded: validated tmpvar index stored in *val. */
	return true;
}

/* Read an unsigned 32-bit operand from the bytecode stream. */
static INLINE bool
cback_get_u32(
	struct lir_func *func,
	uint32_t *pc,
	uint32_t *val)
{
	/* Verify that four bytes remain in the bytecode buffer. */
	if (*pc + 4 > func->bytecode_size) {
		puts(BROKEN_BYTECODE);
		return false;
	}

	/* Decode the big-endian 32-bit word and advance the program counter. */
	*val = ((uint32_t)func->bytecode[*pc + 0] << 24) |
	       ((uint32_t)func->bytecode[*pc + 1] << 16) |
	       ((uint32_t)func->bytecode[*pc + 2] << 8) |
	       (uint32_t)func->bytecode[*pc + 3];
	*pc = *pc + 4;

	/* Succeeded: 32-bit value stored in *val. */
	return true;
}

/* Read an unsigned 64-bit operand from the bytecode stream. */
static INLINE bool
cback_get_u64(
	struct lir_func *func,
	uint32_t *pc,
	uint64_t *val)
{
	/* Verify that eight bytes remain in the bytecode buffer. */
	if (*pc + 8 > func->bytecode_size) {
		puts(BROKEN_BYTECODE);
		return false;
	}

	/* Decode the big-endian 64-bit word and advance the program counter. */
	*val = (((uint64_t)func->bytecode[*pc]) << 56) |
	       (((uint64_t)func->bytecode[*pc + 1]) << 48) |
	       (((uint64_t)func->bytecode[*pc + 2]) << 40) |
	       (((uint64_t)func->bytecode[*pc + 3]) << 32) |
	       (((uint64_t)func->bytecode[*pc + 4]) << 24) |
	       (((uint64_t)func->bytecode[*pc + 5]) << 16) |
	       (((uint64_t)func->bytecode[*pc + 6]) << 8) |
	       ((uint64_t)func->bytecode[*pc + 7]);
	*pc += 8;

	/* Succeeded: 64-bit value stored in *val. */
	return true;
}

/* Read a 32-bit branch target address and validate its range. */
static INLINE bool
cback_get_addr(
	struct lir_func *func,
	uint32_t *pc,
	uint32_t *val)
{
	/* Verify that four bytes remain in the bytecode buffer. */
	if (*pc + 4 > func->bytecode_size) {
		puts(BROKEN_BYTECODE);
		return false;
	}

	/* Decode the big-endian target offset and validate it against bytecode_size. */
	*val = ((uint32_t)func->bytecode[*pc + 0] << 24) |
	       ((uint32_t)func->bytecode[*pc + 1] << 16) |
	       ((uint32_t)func->bytecode[*pc + 2] << 8) |
	       (uint32_t)func->bytecode[*pc + 3];
	if (*val > (uint32_t)func->bytecode_size + 1) {
		puts(BROKEN_BYTECODE);
		return false;
	}

	/* Advance past the four-byte address operand. */
	*pc = *pc + 4;

	/* Succeeded: validated branch target stored in *val. */
	return true;
}

/* Read a length-prefixed, pre-hashed string constant from bytecode. */
static INLINE bool
cback_get_string(
	struct lir_func *func,
	uint32_t *pc,
	const char **s,
	uint32_t *len,
	uint32_t *hash)
{
	/* Verify that the length and hash header bytes are present. */
	if (*pc + 8 > func->bytecode_size) {
		puts(BROKEN_BYTECODE);
		return false;
	}

	/* Decode the string byte length and precomputed hash. */
	*len = ((uint32_t)func->bytecode[*pc + 0] << 24) |
	       ((uint32_t)func->bytecode[*pc + 1] << 16) |
	       ((uint32_t)func->bytecode[*pc + 2] << 8) |
	       (uint32_t)func->bytecode[*pc + 3];
	*hash = ((uint32_t)func->bytecode[*pc + 4] << 24) |
		((uint32_t)func->bytecode[*pc + 5] << 16) |
		((uint32_t)func->bytecode[*pc + 6] << 8) |
		(uint32_t)func->bytecode[*pc + 7];

	/* Verify that the string payload lies within the bytecode buffer. */
	if ((uint32_t)*pc + 8 + *len > (uint32_t)func->bytecode_size) {
		puts(BROKEN_BYTECODE);
		return false;
	}

	/* Point into the bytecode payload and advance past the string. */
	*s = (const char *)&func->bytecode[*pc + 8];
	*pc = *pc + 8 + *len;

	/* Succeeded: string pointer, length, and hash populated. */
	return true;
}

/* Emit a unary runtime helper call for a destination and source tmpvar. */
static INLINE bool
cback_emit_unary_op(
	struct lir_func *func,
	uint32_t *pc,
	const char *helper)
{
	int dst;
	int src;
	bool ok;

	/* Read the destination tmpvar index. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	/* Read the source tmpvar index. */
	ok = cback_get_tmpvar(func, pc, &src);
	if (!ok)
		return false;

	/* Emit the guarded runtime helper call. */
	fprintf(fp, "    if (!%s(env, %d, %d))", helper, dst, src);
	fprintf(fp, "        return false;\n");

	/* Succeeded: unary instruction emitted. */
	return true;
}

/* Emit a binary runtime helper call for destination and two source tmpvars. */
static INLINE bool
cback_emit_binary_op(
	struct lir_func *func,
	uint32_t *pc,
	const char *helper)
{
	int dst;
	int src1;
	int src2;
	bool ok;

	/* Read the destination tmpvar index. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	/* Read the first source tmpvar index. */
	ok = cback_get_tmpvar(func, pc, &src1);
	if (!ok)
		return false;

	/* Read the second source tmpvar index. */
	ok = cback_get_tmpvar(func, pc, &src2);
	if (!ok)
		return false;

	/* Emit the guarded runtime helper call. */
	fprintf(fp, "    if (!%s(env, %d, %d, %d))", helper, dst, src1, src2);
	fprintf(fp, "        return false;\n");

	/* Succeeded: binary instruction emitted. */
	return true;
}

/* Emit a source line-number comment for LOP_LINEINFO. */
static INLINE bool
cback_visit_lineinfo_op(
	struct lir_func *func,
	uint32_t *pc)
{
	uint32_t line;
	bool ok;

	/* Read the source line number from bytecode. */
	ok = cback_get_u32(func, pc, &line);
	if (!ok)
		return false;

	/* Emit the line marker comment into the generated C body. */
	fprintf(fp, "/* line: %d */\n", line);

	/* Succeeded: line comment emitted. */
	return true;
}

/* Emit a tmpvar-to-tmpvar copy for LOP_ASSIGN. */
static INLINE bool
cback_visit_assign_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	int src;
	bool ok;

	/* Read the destination and source tmpvar indices. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &src);
	if (!ok)
		return false;

	/* Emit the direct slot assignment. */
	fprintf(fp, "    env->frame->tmpvar[%d] = env->frame->tmpvar[%d];\n", dst, src);

	/* Succeeded: assignment emitted. */
	return true;
}

/* Emit a 32-bit integer constant load for LOP_ICONST. */
static INLINE bool
cback_visit_iconst_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	uint32_t val;
	bool ok;

	/* Read the destination slot and immediate 32-bit integer value. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_u32(func, pc, &val);
	if (!ok)
		return false;

	/* Emit the typed integer slot initialization. */
	fprintf(fp, "    env->frame->tmpvar[%d].type = NOCT_VALUE_INT;\n", dst);
	fprintf(fp, "    env->frame->tmpvar[%d].val.i = %d;\n", dst, val);

	/* Succeeded: integer constant load emitted. */
	return true;
}

/* Emit a 32-bit float constant load for LOP_FCONST. */
static INLINE bool
cback_visit_fconst_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	uint32_t raw;
	float val;
	bool ok;

	/* Read the destination slot and raw IEEE-754 float bits. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_u32(func, pc, &raw);
	if (!ok)
		return false;

	/* Reinterpret the 32-bit bit pattern as a float literal. */
	val = *(float *)&raw;

	/* Emit the typed float slot initialization. */
	fprintf(fp, "    env->frame->tmpvar[%d].type = NOCT_VALUE_FLOAT;\n", dst);
	fprintf(fp, "    env->frame->tmpvar[%d].val.f = %ff;\n", dst, val);

	/* Succeeded: float constant load emitted. */
	return true;
}

/* Emit a string constant construction for LOP_SCONST. */
static INLINE bool
cback_visit_sconst_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	const char *s;
	uint32_t len;
	uint32_t hash;
	bool ok;

	/* Read the destination slot and pre-hashed string literal. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_string(func, pc, &s, &len, &hash);
	if (!ok)
		return false;

	/* len includes the tail NUL, same as the interpreter passes. */
	fprintf(fp, "    if (!noct_ex_make_string_with_hash(env, &env->frame->tmpvar[%d], \"%s\", %uU, 0x%08x))\n", dst, s, len, hash);
	fprintf(fp, "        return false;\n");

	/* Succeeded: string constant load emitted. */
	return true;
}

/* Emit an empty array allocation for LOP_ACONST. */
static INLINE bool
cback_visit_aconst_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	bool ok;

	/* Read the destination tmpvar slot. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	/* Emit the guarded empty-array constructor call. */
	fprintf(fp, "    if (!noct_ex_make_empty_array(env, &env->frame->tmpvar[%d]))\n", dst);
	fprintf(fp, "        return false;\n");

	/* Succeeded: empty array allocation emitted. */
	return true;
}

/* Emit an empty dictionary allocation for LOP_DCONST. */
static INLINE bool
cback_visit_dconst_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	bool ok;

	/* Read the destination tmpvar slot. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	/* Emit the guarded empty-dictionary constructor call. */
	fprintf(fp, "    if (!noct_ex_make_empty_dict(env, &env->frame->tmpvar[%d]))\n", dst);
	fprintf(fp, "        return false;\n");

	/* Succeeded: empty dictionary allocation emitted. */
	return true;
}

/* Emit an in-place integer increment for LOP_INC. */
static INLINE bool
cback_visit_inc_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	int step;
	bool ok;

	/* Read the target tmpvar slot and immediate step count. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &step);
	if (!ok)
		return false;

	/* In-place integer increment (same semantics as the interpreter). */
	fprintf(fp, "    if (env->frame->tmpvar[%d].type != NOCT_VALUE_INT) return false;\n", dst);
	fprintf(fp, "    env->frame->tmpvar[%d].val.i += %d;\n", dst, step);

	/* Succeeded: increment emitted. */
	return true;
}

/* Emit a dynamic addition helper call for LOP_ADD. */
static INLINE bool
cback_visit_add_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the binary addition helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_add_helper");
	if (!ok)
		return false;

	/* Succeeded: addition emitted. */
	return true;
}

/* Emit a dynamic subtraction helper call for LOP_SUB. */
static INLINE bool
cback_visit_sub_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the binary subtraction helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_sub_helper");
	if (!ok)
		return false;

	/* Succeeded: subtraction emitted. */
	return true;
}

/* Emit a dynamic multiplication helper call for LOP_MUL. */
static INLINE bool
cback_visit_mul_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the binary multiplication helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_mul_helper");
	if (!ok)
		return false;

	/* Succeeded: multiplication emitted. */
	return true;
}

/* Emit a dynamic division helper call for LOP_DIV. */
static INLINE bool
cback_visit_div_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the binary division helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_div_helper");
	if (!ok)
		return false;

	/* Succeeded: division emitted. */
	return true;
}

/* Emit a dynamic modulo helper call for LOP_MOD. */
static INLINE bool
cback_visit_mod_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the binary modulo helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_mod_helper");
	if (!ok)
		return false;

	/* Succeeded: modulo emitted. */
	return true;
}

/* Emit a dynamic bitwise-AND helper call for LOP_AND. */
static INLINE bool
cback_visit_and_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the binary bitwise-AND helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_and_helper");
	if (!ok)
		return false;

	/* Succeeded: bitwise-AND emitted. */
	return true;
}

/* Emit a dynamic bitwise-OR helper call for LOP_OR. */
static INLINE bool
cback_visit_or_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the binary bitwise-OR helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_or_helper");
	if (!ok)
		return false;

	/* Succeeded: bitwise-OR emitted. */
	return true;
}

/* Emit a dynamic bitwise-XOR helper call for LOP_XOR. */
static INLINE bool
cback_visit_xor_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the binary bitwise-XOR helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_xor_helper");
	if (!ok)
		return false;

	/* Succeeded: bitwise-XOR emitted. */
	return true;
}

/* Emit a dynamic left-shift helper call for LOP_SHL. */
static INLINE bool
cback_visit_shl_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the binary left-shift helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_shl_helper");
	if (!ok)
		return false;

	/* Succeeded: left-shift emitted. */
	return true;
}

/* Emit a dynamic right-shift helper call for LOP_SHR. */
static INLINE bool
cback_visit_shr_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the binary right-shift helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_shr_helper");
	if (!ok)
		return false;

	/* Succeeded: right-shift emitted. */
	return true;
}

/* Emit a unary negation helper call for LOP_NEG. */
static INLINE bool
cback_visit_neg_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the unary negation helper. */
	ok = cback_emit_unary_op(func, pc, "noct_ex_neg_helper");
	if (!ok)
		return false;

	/* Succeeded: negation emitted. */
	return true;
}

/* Emit a unary logical-NOT helper call for LOP_NOT. */
static INLINE bool
cback_visit_not_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the unary logical-NOT helper. */
	ok = cback_emit_unary_op(func, pc, "noct_ex_not_helper");
	if (!ok)
		return false;

	/* Succeeded: logical-NOT emitted. */
	return true;
}

/* Emit a unary condition normalization helper call for OP_COND. */
static INLINE bool
cback_visit_cond_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the unary condition normalization helper. */
	ok = cback_emit_unary_op(func, pc, "noct_ex_cond_helper");
	if (!ok)
		return false;

	/* Succeeded: condition normalization emitted. */
	return true;
}

/* Emit a less-than comparison helper call for LOP_LT. */
static INLINE bool
cback_visit_lt_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the less-than comparison helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_lt_helper");
	if (!ok)
		return false;

	/* Succeeded: less-than emitted. */
	return true;
}

/* Emit a less-or-equal comparison helper call for LOP_LTE. */
static INLINE bool
cback_visit_lte_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the less-or-equal comparison helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_lte_helper");
	if (!ok)
		return false;

	/* Succeeded: less-or-equal emitted. */
	return true;
}

/* Emit a greater-than comparison helper call for LOP_GT. */
static INLINE bool
cback_visit_gt_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the greater-than comparison helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_gt_helper");
	if (!ok)
		return false;

	/* Succeeded: greater-than emitted. */
	return true;
}

/* Emit a greater-or-equal comparison helper call for LOP_GTE. */
static INLINE bool
cback_visit_gte_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the greater-or-equal comparison helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_gte_helper");
	if (!ok)
		return false;

	/* Succeeded: greater-or-equal emitted. */
	return true;
}

/* Emit an equality comparison helper call for LOP_EQ. */
static INLINE bool
cback_visit_eq_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the equality comparison helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_eq_helper");
	if (!ok)
		return false;

	/* Succeeded: equality emitted. */
	return true;
}

/* Emit an inequality comparison helper call for LOP_NEQ. */
static INLINE bool
cback_visit_neq_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the inequality comparison helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_neq_helper");
	if (!ok)
		return false;

	/* Succeeded: inequality emitted. */
	return true;
}

/* Emit an indexed element store helper call for LOP_STOREARRAY. */
static INLINE bool
cback_visit_storearray_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the subscript store helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_storearray_helper");
	if (!ok)
		return false;

	/* Succeeded: array store emitted. */
	return true;
}

/* Emit an indexed element load helper call for LOP_LOADARRAY. */
static INLINE bool
cback_visit_loadarray_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the subscript load helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_loadarray_helper");
	if (!ok)
		return false;

	/* Succeeded: array load emitted. */
	return true;
}

/* Emit a collection length query helper call for LOP_LEN. */
static INLINE bool
cback_visit_len_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the unary length helper. */
	ok = cback_emit_unary_op(func, pc, "noct_ex_len_helper");
	if (!ok)
		return false;

	/* Succeeded: length query emitted. */
	return true;
}

/* Emit a dictionary key-by-index lookup helper call for LOP_GETDICTKEYBYINDEX. */
static INLINE bool
cback_visit_getdictkeybyindex_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the dictionary key lookup helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_getdictkeybyindex_helper");
	if (!ok)
		return false;

	/* Succeeded: dictionary key lookup emitted. */
	return true;
}

/* Emit a dictionary value-by-index lookup helper call for LOP_GETDICTVALBYINDEX. */
static INLINE bool
cback_visit_getdictvalbyindex_op(
	struct lir_func *func,
	uint32_t *pc)
{
	bool ok;

	/* Emit the dictionary value lookup helper. */
	ok = cback_emit_binary_op(func, pc, "noct_ex_getdictvalbyindex_helper");
	if (!ok)
		return false;

	/* Succeeded: dictionary value lookup emitted. */
	return true;
}

/* Emit a symbol load helper call for LOP_LOADSYMBOL. */
static INLINE bool
cback_visit_loadsymbol_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	const char *symbol;
	uint32_t len;
	uint32_t hash;
	bool ok;

	/* Read the destination slot and symbol name metadata. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_string(func, pc, &symbol, &len, &hash);
	if (!ok)
		return false;

	/* Emit the guarded symbol lookup helper call. */
	fprintf(fp, "    if (!noct_ex_loadsymbol_helper(env, %d, \"%s\", %uu, %uu))\n", dst, symbol, len, hash);
	fprintf(fp, "        return false;\n");

	/* Succeeded: symbol load emitted. */
	return true;
}

/* Emit a symbol store helper call for LOP_STORESYMBOL. */
static INLINE bool
cback_visit_storesymbol_op(
	struct lir_func *func,
	uint32_t *pc)
{
	const char *symbol;
	uint32_t len;
	uint32_t hash;
	int src;
	bool ok;

	/* Read the symbol name metadata and source tmpvar slot. */
	ok = cback_get_string(func, pc, &symbol, &len, &hash);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &src);
	if (!ok)
		return false;

	/* Emit the guarded symbol store helper call. */
	fprintf(fp, "    if (!noct_ex_storesymbol_helper(env, \"%s\", %uu, %uu, %d))\n", symbol, len, hash, src);
	fprintf(fp, "        return false;\n");

	/* Succeeded: symbol store emitted. */
	return true;
}

/* Emit a field load helper call for LOP_LOADDOT. */
static INLINE bool
cback_visit_loaddot_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	int dict;
	const char *field;
	uint32_t len;
	uint32_t hash;
	bool ok;

	/* Read the destination slot, receiver slot, and field name metadata. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &dict);
	if (!ok)
		return false;

	ok = cback_get_string(func, pc, &field, &len, &hash);
	if (!ok)
		return false;

	/* Emit the guarded field load helper call. */
	fprintf(fp, "    if (!noct_ex_loaddot_helper(env, %d, %d, \"%s\", %uu, %uu))\n", dst, dict, field, len, hash);
	fprintf(fp, "        return false;\n");

	/* Succeeded: field load emitted. */
	return true;
}

/* Emit a field store helper call for LOP_STOREDOT. */
static INLINE bool
cback_visit_storedot_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int src;
	int dict;
	const char *field;
	uint32_t len;
	uint32_t hash;
	bool ok;

	/* Read the receiver slot, field name metadata, and source slot. */
	ok = cback_get_tmpvar(func, pc, &dict);
	if (!ok)
		return false;

	ok = cback_get_string(func, pc, &field, &len, &hash);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &src);
	if (!ok)
		return false;

	/* Emit the guarded field store helper call. */
	fprintf(fp, "    if (!noct_ex_storedot_helper(env, %d, \"%s\", %uu, %uu, %d))\n", dict, field, len, hash, src);
	fprintf(fp, "        return false;\n");

	/* Succeeded: field store emitted. */
	return true;
}

/* Emit a function call helper invocation for LOP_CALL. */
static INLINE bool
cback_visit_call_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst_tmpvar;
	int func_tmpvar;
	int arg_count;
	int arg_tmpvar;
	int arg[CBACK_ARG_MAX];
	int i;
	bool ok;

	/* Read the destination slot, callee slot, and argument count. */
	ok = cback_get_tmpvar(func, pc, &dst_tmpvar);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &func_tmpvar);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &arg_count);
	if (!ok)
		return false;

	/* Read each argument tmpvar index in call order. */
	for (i = 0; i < arg_count; i++) {
		/* Decode the next argument tmpvar slot. */
		ok = cback_get_tmpvar(func, pc, &arg_tmpvar);
		if (!ok)
			return false;

		arg[i] = arg_tmpvar;
	}

	/* Emit the argument array and guarded call helper invocation. */
	fprintf(fp, "    {\n");
	fprintf(fp, "        int arg[%d] = {", arg_count);
	for (i = 0; i < arg_count; i++)
		fprintf(fp, "%d,", arg[i]);

	fprintf(fp, "};\n");
	fprintf(fp, "        if (!noct_ex_call_helper(env, %d, %d, %d, arg))\n", dst_tmpvar, func_tmpvar, arg_count);
	fprintf(fp, "            return false;\n");
	fprintf(fp, "    }\n");

	/* Succeeded: call instruction emitted. */
	return true;
}

/* Emit a method call helper invocation for LOP_THISCALL. */
static INLINE bool
cback_visit_thiscall_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst_tmpvar;
	int obj_tmpvar;
	int func_tmpvar;
	int arg_count;
	int arg_tmpvar;
	int arg[CBACK_ARG_MAX];
	int i;
	bool ok;

	/* Read the destination slot, receiver slot, method slot, and arity. */
	ok = cback_get_tmpvar(func, pc, &dst_tmpvar);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &obj_tmpvar);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &func_tmpvar);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &arg_count);
	if (!ok)
		return false;

	/* Read each argument tmpvar index in call order. */
	for (i = 0; i < arg_count; i++) {
		/* Decode the next argument tmpvar slot. */
		ok = cback_get_tmpvar(func, pc, &arg_tmpvar);
		if (!ok)
			return false;

		arg[i] = arg_tmpvar;
	}

	/* Emit the argument array and guarded method-call helper invocation. */
	fprintf(fp, "    {\n");
	fprintf(fp, "        int arg[%d] = {", arg_count);
	for (i = 0; i < arg_count; i++)
		fprintf(fp, "%d,", arg[i]);

	fprintf(fp, "};\n");
	fprintf(fp, "        if (!noct_ex_thiscall_helper(env, %d, %d, NULL, 0, %uu, %d, arg))\n", dst_tmpvar, obj_tmpvar, (uint32_t)func_tmpvar, arg_count);
	fprintf(fp, "            return false;\n");
	fprintf(fp, "    }\n");

	/* Succeeded: method call instruction emitted. */
	return true;
}

/* Emit an unconditional branch for LOP_JMP. */
static INLINE bool
cback_visit_jmp_op(
	struct lir_func *func,
	uint32_t *pc)
{
	uint32_t target;
	bool ok;

	/* Read the target bytecode offset. */
	ok = cback_get_addr(func, pc, &target);
	if (!ok)
		return false;

	/* Emit the C goto to the target PC label. */
	fprintf(fp, "    goto L_pc_%d;\n", target);

	/* Succeeded: unconditional branch emitted. */
	return true;
}

/* Emit a branch-if-nonzero for LOP_JMPIFTRUE and LOP_JMPIFEQ. */
static bool
cback_visit_jmpiftrue_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int src;
	uint32_t target;
	bool ok;

	/* Read the condition tmpvar slot and branch target offset. */
	ok = cback_get_tmpvar(func, pc, &src);
	if (!ok)
		return false;

	ok = cback_get_addr(func, pc, &target);
	if (!ok)
		return false;

	/* Emit the conditional goto when the integer flag is nonzero. */
	fprintf(fp, "    if (env->frame->tmpvar[%d].val.i != 0)\n", src);
	fprintf(fp, "        goto L_pc_%d;\n", target);

	/* Succeeded: conditional true branch emitted. */
	return true;
}

/* Emit a branch-if-zero for LOP_JMPIFFALSE. */
static INLINE bool
cback_visit_jmpiffalse_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int src;
	uint32_t target;
	bool ok;

	/* Read the condition tmpvar slot and branch target offset. */
	ok = cback_get_tmpvar(func, pc, &src);
	if (!ok)
		return false;

	ok = cback_get_addr(func, pc, &target);
	if (!ok)
		return false;

	/* Emit the conditional goto when the integer flag is zero. */
	fprintf(fp, "    if (env->frame->tmpvar[%d].val.i == 0)\n", src);
	fprintf(fp, "        goto L_pc_%d;\n", target);

	/* Succeeded: conditional false branch emitted. */
	return true;
}

/* Emit a 64-bit integer constant load for LOP_LICONST. */
static INLINE bool
cback_visit_liconst_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	uint64_t raw;
	bool ok;

	/* Read the destination slot and immediate 64-bit integer value. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_u64(func, pc, &raw);
	if (!ok)
		return false;

	/* Emit the typed 64-bit integer slot initialization. */
	fprintf(fp, "    env->frame->tmpvar[%d].type = NOCT_VALUE_LONG;\n", dst);
	fprintf(fp, "    env->frame->tmpvar[%d].val.l = (int64_t)%lldLL;\n", dst, (long long)(int64_t)raw);

	/* Succeeded: 64-bit integer constant load emitted. */
	return true;
}

/* Emit a 64-bit float constant load for LOP_LFCONST. */
static INLINE bool
cback_visit_lfconst_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	uint64_t raw;
	double val;
	bool ok;

	/* Read the destination slot and raw IEEE-754 double bits. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_u64(func, pc, &raw);
	if (!ok)
		return false;

	/* Reinterpret the 64-bit bit pattern as a double literal. */
	memcpy(&val, &raw, sizeof(double));

	/* Emit the typed double slot initialization. */
	fprintf(fp, "    env->frame->tmpvar[%d].type = NOCT_VALUE_DOUBLE;\n", dst);
	fprintf(fp, "    env->frame->tmpvar[%d].val.lf = %.17g;\n", dst, val);

	/* Succeeded: 64-bit float constant load emitted. */
	return true;
}

/* Emit a runtime safepoint poll for LOP_SAFEPOINT. */
static INLINE bool
cback_visit_safepoint_op(
	struct lir_func *func,
	uint32_t *pc)
{
	UNUSED_PARAMETER(func);
	UNUSED_PARAMETER(pc);

	/* Emit the guarded safepoint poll helper call. */
	fprintf(fp, "    if (!noct_ex_safepoint_helper(env)) return false;\n");

	/* Succeeded: safepoint poll emitted. */
	return true;
}

/* Emit a Packed base-pointer extraction for LOP_PBASE. */
static INLINE bool
cback_visit_pbase_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	int src;
	int base_id;
	bool ok;

	/* Read the destination slot, Packed source slot, and unused base ID. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &src);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &base_id);
	if (!ok)
		return false;

	UNUSED_PARAMETER(base_id);

	/* Emit the guarded base-pointer extraction helper call. */
	fprintf(fp, "    if (!noct_ex_pbase_helper(env, %d, %d)) return false;\n", dst, src);

	/* Succeeded: base-pointer extraction emitted. */
	return true;
}

/* Emit a Packed element-count extraction for LOP_PLEN. */
static INLINE bool
cback_visit_plen_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	int src;
	bool ok;

	/* Read the destination slot and Packed source slot. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &src);
	if (!ok)
		return false;

	/* Emit the guarded Packed length helper call. */
	fprintf(fp, "    if (!noct_ex_plen_helper(env, %d, %d)) return false;\n", dst, src);

	/* Succeeded: Packed length extraction emitted. */
	return true;
}

/* Emit a Packed type and bounds check for LOP_PCHECK. */
static INLINE bool
cback_visit_pcheck_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	int src;
	int type;
	bool ok;

	/* Read the destination slot, source slot, and expected element tag. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &src);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &type);
	if (!ok)
		return false;

	/* Emit the guarded Packed check helper call. */
	fprintf(fp, "    if (!noct_ex_pcheck_helper(env, %d, %d, %d)) return false;\n", dst, src, type);

	/* Succeeded: Packed check emitted. */
	return true;
}

/* Emit a runtime type predicate for LOP_TYPEIS. */
static INLINE bool
cback_visit_typeis_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	int src;
	int type;
	bool ok;

	/* Read the destination slot, source slot, and target value type tag. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &src);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &type);
	if (!ok)
		return false;

	/* Emit the guarded type predicate helper call. */
	fprintf(fp, "    if (!noct_ex_typeis_helper(env, %d, %d, %d)) return false;\n", dst, src, type);

	/* Succeeded: type predicate emitted. */
	return true;
}

/* Emit an unchecked unsigned 8-bit Packed load for LOP_PLOAD8U. */
static INLINE bool
cback_visit_pload8u_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	int base;
	int ofs;
	bool ok;

	/* Read the destination, base-pointer, and byte-offset tmpvar slots. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &base);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &ofs);
	if (!ok)
		return false;

	/* Emit the direct zero-extended 8-bit load. */
	fprintf(fp, "    env->frame->tmpvar[%d].type = NOCT_VALUE_INT;\n", dst);
	fprintf(fp, "    env->frame->tmpvar[%d].val.i = (int)*((const unsigned char *)(intptr_t)env->frame->tmpvar[%d].val.l + env->frame->tmpvar[%d].val.i);\n", dst, base, ofs);

	/* Succeeded: unsigned 8-bit Packed load emitted. */
	return true;
}

/* Emit an unchecked 8-bit Packed store for LOP_PSTORE8. */
static INLINE bool
cback_visit_pstore8_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int base;
	int ofs;
	int src;
	bool ok;

	/* Read the base-pointer, byte-offset, and source tmpvar slots. */
	ok = cback_get_tmpvar(func, pc, &base);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &ofs);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &src);
	if (!ok)
		return false;

	/* Emit the direct 8-bit store. */
	fprintf(fp, "    *((unsigned char *)(intptr_t)env->frame->tmpvar[%d].val.l + env->frame->tmpvar[%d].val.i) = (unsigned char)env->frame->tmpvar[%d].val.i;\n", base, ofs, src);

	/* Succeeded: 8-bit Packed store emitted. */
	return true;
}

/* Emit an unchecked signed 8-bit Packed load for LOP_PLOAD8S. */
static INLINE bool
cback_visit_pload8s_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	int base;
	int ofs;
	bool ok;

	/* Read the destination, base-pointer, and byte-offset tmpvar slots. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &base);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &ofs);
	if (!ok)
		return false;

	/* Emit the direct sign-extended 8-bit load. */
	fprintf(fp, "    env->frame->tmpvar[%d].type = NOCT_VALUE_INT;\n", dst);
	fprintf(fp, "    env->frame->tmpvar[%d].val.i = (int)*((const int8_t *)(intptr_t)env->frame->tmpvar[%d].val.l + env->frame->tmpvar[%d].val.i);\n", dst, base, ofs);

	/* Succeeded: signed 8-bit Packed load emitted. */
	return true;
}

/* Emit an unchecked unsigned 16-bit Packed load for LOP_PLOAD16U. */
static INLINE bool
cback_visit_pload16u_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	int base;
	int ofs;
	bool ok;

	/* Read the destination, base-pointer, and element-offset tmpvar slots. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &base);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &ofs);
	if (!ok)
		return false;

	/* Emit the direct zero-extended 16-bit load. */
	fprintf(fp, "    env->frame->tmpvar[%d].type = NOCT_VALUE_INT;\n", dst);
	fprintf(fp, "    env->frame->tmpvar[%d].val.i = (int)*((const uint16_t *)(intptr_t)env->frame->tmpvar[%d].val.l + env->frame->tmpvar[%d].val.i);\n", dst, base, ofs);

	/* Succeeded: unsigned 16-bit Packed load emitted. */
	return true;
}

/* Emit an unchecked signed 16-bit Packed load for LOP_PLOAD16S. */
static INLINE bool
cback_visit_pload16s_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	int base;
	int ofs;
	bool ok;

	/* Read the destination, base-pointer, and element-offset tmpvar slots. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &base);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &ofs);
	if (!ok)
		return false;

	/* Emit the direct sign-extended 16-bit load. */
	fprintf(fp, "    env->frame->tmpvar[%d].type = NOCT_VALUE_INT;\n", dst);
	fprintf(fp, "    env->frame->tmpvar[%d].val.i = (int)*((const int16_t *)(intptr_t)env->frame->tmpvar[%d].val.l + env->frame->tmpvar[%d].val.i);\n", dst, base, ofs);

	/* Succeeded: signed 16-bit Packed load emitted. */
	return true;
}

/* Emit an unchecked signed 32-bit Packed load for LOP_PLOAD32. */
static INLINE bool
cback_visit_pload32_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	int base;
	int ofs;
	bool ok;

	/* Read the destination, base-pointer, and element-offset tmpvar slots. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &base);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &ofs);
	if (!ok)
		return false;

	/* Emit the direct 32-bit integer load. */
	fprintf(fp, "    env->frame->tmpvar[%d].type = NOCT_VALUE_INT;\n", dst);
	fprintf(fp, "    env->frame->tmpvar[%d].val.i = (int)*((const int32_t *)(intptr_t)env->frame->tmpvar[%d].val.l + env->frame->tmpvar[%d].val.i);\n", dst, base, ofs);

	/* Succeeded: 32-bit Packed load emitted. */
	return true;
}

/* Emit an unchecked signed 64-bit Packed load for LOP_PLOAD64. */
static INLINE bool
cback_visit_pload64_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	int base;
	int ofs;
	bool ok;

	/* Read the destination, base-pointer, and element-offset tmpvar slots. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &base);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &ofs);
	if (!ok)
		return false;

	/* Emit the direct 64-bit integer load. */
	fprintf(fp, "    env->frame->tmpvar[%d].type = NOCT_VALUE_LONG;\n", dst);
	fprintf(fp, "    env->frame->tmpvar[%d].val.l = *((const int64_t *)(intptr_t)env->frame->tmpvar[%d].val.l + env->frame->tmpvar[%d].val.i);\n", dst, base, ofs);

	/* Succeeded: 64-bit Packed load emitted. */
	return true;
}

/* Emit an unchecked 16-bit Packed store for LOP_PSTORE16. */
static INLINE bool
cback_visit_pstore16_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int base;
	int ofs;
	int src;
	bool ok;

	/* Read the base-pointer, element-offset, and source tmpvar slots. */
	ok = cback_get_tmpvar(func, pc, &base);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &ofs);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &src);
	if (!ok)
		return false;

	/* Emit the direct 16-bit store. */
	fprintf(fp, "    *((uint16_t *)(intptr_t)env->frame->tmpvar[%d].val.l + env->frame->tmpvar[%d].val.i) = (uint16_t)env->frame->tmpvar[%d].val.i;\n", base, ofs, src);

	/* Succeeded: 16-bit Packed store emitted. */
	return true;
}

/* Emit an unchecked 32-bit Packed store for LOP_PSTORE32. */
static INLINE bool
cback_visit_pstore32_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int base;
	int ofs;
	int src;
	bool ok;

	/* Read the base-pointer, element-offset, and source tmpvar slots. */
	ok = cback_get_tmpvar(func, pc, &base);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &ofs);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &src);
	if (!ok)
		return false;

	/* Emit the direct 32-bit store. */
	fprintf(fp, "    *((uint32_t *)(intptr_t)env->frame->tmpvar[%d].val.l + env->frame->tmpvar[%d].val.i) = (uint32_t)env->frame->tmpvar[%d].val.i;\n", base, ofs, src);

	/* Succeeded: 32-bit Packed store emitted. */
	return true;
}

/* Emit a 64-bit Packed store helper call for LOP_PSTORE64. */
static INLINE bool
cback_visit_pstore64_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int base;
	int ofs;
	int src;
	bool ok;

	/* Read the base-pointer, element-offset, and source tmpvar slots. */
	ok = cback_get_tmpvar(func, pc, &base);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &ofs);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &src);
	if (!ok)
		return false;

	/* Emit the guarded 64-bit store helper call. */
	fprintf(fp, "    if (!noct_ex_pstore64_helper(env, %d, %d, %d)) return false;\n", base, ofs, src);

	/* Succeeded: 64-bit Packed store emitted. */
	return true;
}

/* Emit a 32-bit float Packed load helper call for LOP_PLOADF32. */
static INLINE bool
cback_visit_ploadf32_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int dst;
	int base;
	int ofs;
	bool ok;

	/* Read the destination, base-pointer, and element-offset tmpvar slots. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &base);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &ofs);
	if (!ok)
		return false;

	/* Emit the guarded 32-bit float load helper call. */
	fprintf(fp, "    if (!noct_ex_ploadf32_helper(env, %d, %d, %d)) return false;\n", dst, base, ofs);

	/* Succeeded: 32-bit float Packed load emitted. */
	return true;
}

/* Emit a 32-bit float Packed store helper call for LOP_PSTOREF32. */
static INLINE bool
cback_visit_pstoref32_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int base;
	int ofs;
	int src;
	bool ok;

	/* Read the base-pointer, element-offset, and source tmpvar slots. */
	ok = cback_get_tmpvar(func, pc, &base);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &ofs);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &src);
	if (!ok)
		return false;

	/* Emit the guarded 32-bit float store helper call. */
	fprintf(fp, "    if (!noct_ex_pstoref32_helper(env, %d, %d, %d)) return false;\n", base, ofs, src);

	/* Succeeded: 32-bit float Packed store emitted. */
	return true;
}

/* Emit a runtime type assertion helper call for LOP_CHECKTYPE. */
static INLINE bool
cback_visit_checktype_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int slot;
	int type;
	bool ok;

	/* Read the tmpvar slot and expected value type tag. */
	ok = cback_get_tmpvar(func, pc, &slot);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &type);
	if (!ok)
		return false;

	/* Emit the guarded type check helper call. */
	fprintf(fp, "    if (!noct_ex_checktype_helper(env, %d, %d)) return false;\n", slot, type);

	/* Succeeded: type check emitted. */
	return true;
}

#if defined(NOCT_USE_OPTIMIZER)
/*
 * Emit an OP_IADD..OP_FGTE typed arithmetic or comparison instruction.
 *
 * Open-codes arithmetic into C so the C compiler can fold and inline; IDIV
 * and IMOD call runtime helpers to preserve division-by-zero error reporting.
 */
static INLINE bool
cback_visit_typed_op(
	struct lir_func *func,
	uint32_t *pc,
	int op)
{
	/* Indexed by (op - OP_IADD); NULL = special-cased below. */
	static const char *iexpr[] = {
		"(a + b)",	/* IADD */
		"(a - b)",	/* ISUB */
		"(a * b)",	/* IMUL */
		NULL,		/* IDIV */
		NULL,		/* IMOD */
		"(a & b)",	/* IAND */
		"(a | b)",	/* IOR  */
		"(a ^ b)"	/* IXOR */
	};
	int dst;
	int src1;
	int src2;
	const char *op_str;
	bool ok;

	/* Read the destination and first source tmpvar slots. */
	ok = cback_get_tmpvar(func, pc, &dst);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &src1);
	if (!ok)
		return false;

	/* Read the second operand: immediate shift count or source tmpvar slot. */
	if (op == OP_ISHL || op == OP_ISHR) {
		/* The shift count is an imm8, not a tmpvar. */
		ok = cback_get_u8(func, pc, &src2);
		if (!ok)
			return false;
	} else {
		/* All other typed ops take a second source tmpvar. */
		ok = cback_get_tmpvar(func, pc, &src2);
		if (!ok)
			return false;
	}

	/* Emit the C code corresponding to the typed opcode. */
	switch (op) {
	case OP_IADD:
	case OP_ISUB:
	case OP_IMUL:
	case OP_IAND:
	case OP_IOR:
	case OP_IXOR:
		fprintf(fp, "    {\n");
		fprintf(fp, "        uint32_t a = (uint32_t)env->frame->tmpvar[%d].val.i;\n", src1);
		fprintf(fp, "        uint32_t b = (uint32_t)env->frame->tmpvar[%d].val.i;\n", src2);
		fprintf(fp, "        env->frame->tmpvar[%d].val.i = (int32_t)%s;\n", dst, iexpr[op - OP_IADD]);
		fprintf(fp, "        env->frame->tmpvar[%d].type = NOCT_VALUE_INT;\n", dst);
		fprintf(fp, "    }\n");
		break;
	case OP_IDIV:
		fprintf(fp, "    if (!noct_ex_idiv_helper(env, %d, %d, %d)) return false;\n", dst, src1, src2);
		break;
	case OP_IMOD:
		fprintf(fp, "    if (!noct_ex_imod_helper(env, %d, %d, %d)) return false;\n", dst, src1, src2);
		break;
	case OP_ISHL:
	case OP_ISHR:
		/* Select the C shift operator for this opcode. */
		if (op == OP_ISHL)
			op_str = "<<";
		else
			op_str = ">>";

		/* src2 is the shift-count immediate (0..31). */
		fprintf(fp, "    env->frame->tmpvar[%d].val.i = (int32_t)((uint32_t)env->frame->tmpvar[%d].val.i %s %d);\n", dst, src1, op_str, src2 & 31);
		fprintf(fp, "    env->frame->tmpvar[%d].type = NOCT_VALUE_INT;\n", dst);
		break;
	case OP_ILT:
	case OP_ILTE:
	case OP_IGT:
	case OP_IGTE:
		/* Select the C integer comparison operator for this opcode. */
		if (op == OP_ILT)
			op_str = "<";
		else if (op == OP_ILTE)
			op_str = "<=";
		else if (op == OP_IGT)
			op_str = ">";
		else
			op_str = ">=";

		fprintf(fp, "    env->frame->tmpvar[%d].val.i = (env->frame->tmpvar[%d].val.i %s env->frame->tmpvar[%d].val.i) ? 1 : 0;\n", dst, src1, op_str, src2);
		fprintf(fp, "    env->frame->tmpvar[%d].type = NOCT_VALUE_INT;\n", dst);
		break;
	case OP_FADD:
	case OP_FSUB:
	case OP_FMUL:
	case OP_FDIV:
		/* Select the C floating-point operator for this opcode. */
		if (op == OP_FADD)
			op_str = "+";
		else if (op == OP_FSUB)
			op_str = "-";
		else if (op == OP_FMUL)
			op_str = "*";
		else
			op_str = "/";

		fprintf(fp, "    env->frame->tmpvar[%d].val.f = env->frame->tmpvar[%d].val.f %s env->frame->tmpvar[%d].val.f;\n", dst, src1, op_str, src2);
		fprintf(fp, "    env->frame->tmpvar[%d].type = NOCT_VALUE_FLOAT;\n", dst);
		break;
	case OP_FLT:
	case OP_FLTE:
	case OP_FGT:
	case OP_FGTE:
		/* Select the C floating-point comparison operator for this opcode. */
		if (op == OP_FLT)
			op_str = "<";
		else if (op == OP_FLTE)
			op_str = "<=";
		else if (op == OP_FGT)
			op_str = ">";
		else
			op_str = ">=";

		fprintf(fp, "    env->frame->tmpvar[%d].val.i = (env->frame->tmpvar[%d].val.f %s env->frame->tmpvar[%d].val.f) ? 1 : 0;\n", dst, src1, op_str, src2);
		fprintf(fp, "    env->frame->tmpvar[%d].type = NOCT_VALUE_INT;\n", dst);
		break;
	default:
		return false;
	}

	/* Succeeded: typed instruction emitted. */
	return true;
}
#endif

#if defined(NOCT_USE_OPTIMIZER)
/*
 * Emit an OP_VLOADI32X4..OP_VCVTF32I32X4 128-bit SIMD helper call.
 *
 * Emits calls to the portable runtime emulation helpers declared in executor.h.
 */
static INLINE bool
cback_visit_vector_op(
	struct lir_func *func,
	uint32_t *pc,
	int op)
{
	static const char *helper_name[] = {
		"noct_ex_vloadi32x4_helper",
		"noct_ex_vstorei32x4_helper",
		"noct_ex_vsplati32_helper",
		"noct_ex_vgetlanei32_helper",
		"noct_ex_vmov128_helper",
		"noct_ex_vaddi32x4_helper",
		"noct_ex_vsubi32x4_helper",
		"noct_ex_vmuli32x4_helper",
		"noct_ex_vand128_helper",
		"noct_ex_vor128_helper",
		"noct_ex_vxor128_helper",
		"noct_ex_vshli32x4_helper",
		"noct_ex_vshri32x4_helper",
		"noct_ex_vloadf32x4_helper",
		"noct_ex_vstoref32x4_helper",
		"noct_ex_vsplatf32_helper",
		"noct_ex_vgetlanef32_helper",
		"noct_ex_vaddf32x4_helper",
		"noct_ex_vsubf32x4_helper",
		"noct_ex_vmulf32x4_helper",
		"noct_ex_vdivf32x4_helper",
		"noct_ex_vcvti32f32x4_helper",
		"noct_ex_vcvtf32i32x4_helper"
	};
	int a;
	int b;
	int c;
	bool ok;

	/* Decode the three operands according to the vector opcode format. */
	switch (op) {
	case OP_VLOADI32X4:
	case OP_VLOADF32X4:
		ok = cback_get_u8(func, pc, &a);
		if (!ok)
			return false;
		ok = cback_get_tmpvar(func, pc, &b);
		if (!ok)
			return false;
		ok = cback_get_tmpvar(func, pc, &c);
		if (!ok)
			return false;
		break;
	case OP_VSTOREI32X4:
	case OP_VSTOREF32X4:
		ok = cback_get_tmpvar(func, pc, &a);
		if (!ok)
			return false;
		ok = cback_get_tmpvar(func, pc, &b);
		if (!ok)
			return false;
		ok = cback_get_u8(func, pc, &c);
		if (!ok)
			return false;
		break;
	case OP_VSPLATI32:
	case OP_VSPLATF32:
		ok = cback_get_u8(func, pc, &a);
		if (!ok)
			return false;
		ok = cback_get_tmpvar(func, pc, &b);
		if (!ok)
			return false;
		c = 0;
		break;
	case OP_VGETLANEI32:
	case OP_VGETLANEF32:
		ok = cback_get_tmpvar(func, pc, &a);
		if (!ok)
			return false;
		ok = cback_get_u8(func, pc, &b);
		if (!ok)
			return false;
		ok = cback_get_u8(func, pc, &c);
		if (!ok)
			return false;
		break;
	case OP_VMOV128:
	case OP_VCVTI32F32X4:
	case OP_VCVTF32I32X4:
		ok = cback_get_u8(func, pc, &a);
		if (!ok)
			return false;
		ok = cback_get_u8(func, pc, &b);
		if (!ok)
			return false;
		c = 0;
		break;
	default:
		ok = cback_get_u8(func, pc, &a);
		if (!ok)
			return false;
		ok = cback_get_u8(func, pc, &b);
		if (!ok)
			return false;
		ok = cback_get_u8(func, pc, &c);
		if (!ok)
			return false;
		break;
	}

	/* Emit the guarded vector emulation helper call. */
	fprintf(fp, "    if (!%s(env, %d, %d, %d)) return false;\n", helper_name[op - OP_VLOADI32X4], a, b, c);

	/* Succeeded: vector instruction emitted. */
	return true;
}
#endif

#if defined(NOCT_USE_OPTIMIZER)
/* Consume and ignore a JIT vector-index hint for OP_VINDEX_HINT. */
static INLINE bool
cback_visit_vindex_hint_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int index_tmp;
	int stop_tmp;
	int remaining_tmp;
	int index_id;
	int lanes;
	int flags;
	bool ok;

	/* Read and validate the hint operands to advance PC cleanly. */
	ok = cback_get_tmpvar(func, pc, &index_tmp);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &stop_tmp);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &remaining_tmp);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &index_id);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &lanes);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &flags);
	if (!ok)
		return false;

	UNUSED_PARAMETER(index_tmp);
	UNUSED_PARAMETER(stop_tmp);
	UNUSED_PARAMETER(remaining_tmp);
	UNUSED_PARAMETER(index_id);
	UNUSED_PARAMETER(lanes);
	UNUSED_PARAMETER(flags);

	/* Succeeded: hint operands consumed. */
	return true;
}
#endif

#if defined(NOCT_USE_OPTIMIZER)
/* Consume and ignore a JIT Packed-loop hint for OP_PLOOP_HINT. */
static INLINE bool
cback_visit_ploop_hint_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int index_tmp;
	int stop_tmp;
	int remaining_tmp;
	int lanes;
	int flags;
	bool ok;

	/* Read and validate the hint operands to advance PC cleanly. */
	ok = cback_get_tmpvar(func, pc, &index_tmp);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &stop_tmp);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &remaining_tmp);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &lanes);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &flags);
	if (!ok)
		return false;

	UNUSED_PARAMETER(index_tmp);
	UNUSED_PARAMETER(stop_tmp);
	UNUSED_PARAMETER(remaining_tmp);
	UNUSED_PARAMETER(lanes);
	UNUSED_PARAMETER(flags);

	/* Succeeded: hint operands consumed. */
	return true;
}
#endif

#if defined(NOCT_USE_OPTIMIZER)
/* Validate and consume a temporary-type annotation for OP_TMPVAR_TYPE. */
static INLINE bool
cback_visit_tmpvar_type_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int tmp;
	int type;
	bool ok;

	/* Read the tmpvar slot and annotated type tag. */
	ok = cback_get_tmpvar(func, pc, &tmp);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &type);
	if (!ok)
		return false;

	UNUSED_PARAMETER(tmp);

	/* Strip the compiler-temporary marker bit before validating the type tag. */
	type &= ~TMPVAR_TYPE_COMPILER_TEMP;

	/* Accept dynamic and supported scalar numeric tmpvar types. */
	if (type == TMPVAR_TYPE_DYNAMIC)
		return true;
	if (type == NOCT_VALUE_INT)
		return true;
	if (type == NOCT_VALUE_LONG)
		return true;
	if (type == NOCT_VALUE_FLOAT)
		return true;
	if (type == NOCT_VALUE_DOUBLE)
		return true;

	/* Reject unsupported tmpvar type annotations. */
	return false;
}
#endif

#if defined(NOCT_USE_OPTIMIZER)
/* Validate and consume a type-materialization annotation for OP_MATERIALIZE_TYPE. */
static INLINE bool
cback_visit_materialize_type_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int tmp;
	int type;
	bool ok;

	/* Read the tmpvar slot and materialized type tag. */
	ok = cback_get_tmpvar(func, pc, &tmp);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &type);
	if (!ok)
		return false;

	UNUSED_PARAMETER(tmp);

	/* Accept supported scalar numeric materialization types. */
	if (type == NOCT_VALUE_INT)
		return true;
	if (type == NOCT_VALUE_LONG)
		return true;
	if (type == NOCT_VALUE_FLOAT)
		return true;
	if (type == NOCT_VALUE_DOUBLE)
		return true;

	/* Reject unsupported materialization types. */
	return false;
}
#endif

#if defined(NOCT_USE_OPTIMIZER)
/* Emit a decrement-and-branch-if-nonzero loop step for OP_SUBJNZ. */
static INLINE bool
cback_visit_subjnz_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int value;
	int decrement;
	uint32_t target;
	bool ok;

	/* Read the counter slot, decrement amount, and loop-top target offset. */
	ok = cback_get_tmpvar(func, pc, &value);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &decrement);
	if (!ok)
		return false;

	ok = cback_get_u32(func, pc, &target);
	if (!ok)
		return false;

	/* Emit the decrement and conditional loop branch. */
	fprintf(fp, "    env->frame->tmpvar[%d].val.i -= %d;\n", value, decrement);
	fprintf(fp, "    if (env->frame->tmpvar[%d].val.i != 0) goto L_pc_%u;\n", value, target);

	/* Succeeded: loop-step branch emitted. */
	return true;
}
#endif

#if defined(NOCT_USE_OPTIMIZER)
/* Emit a 128-bit vector OR-immediate helper call for OP_VORI32X4I. */
static INLINE bool
cback_visit_vori32x4i_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int vd;
	int vs;
	int imm;
	int shift;
	bool ok;

	/* Read the destination register, source register, immediate, and shift. */
	ok = cback_get_u8(func, pc, &vd);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &vs);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &imm);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &shift);
	if (!ok)
		return false;

	/* Emit the guarded vector OR-immediate helper call. */
	fprintf(fp, "    if (!noct_ex_vori32x4i_helper(env, %d, %d, %d)) return false;\n", vd, vs, (imm << 8) | shift);

	/* Succeeded: vector OR-immediate emitted. */
	return true;
}
#endif

#if defined(NOCT_USE_OPTIMIZER)
/* Emit a 4-lane float fused multiply-add helper call for OP_VFMAF32X4. */
static INLINE bool
cback_visit_vfmaf32x4_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int vd;
	int va;
	int vb;
	int vc;
	bool ok;

	/* Read the destination and three source vector register indices. */
	ok = cback_get_u8(func, pc, &vd);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &va);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &vb);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &vc);
	if (!ok)
		return false;

	/* Emit the guarded vector FMA helper call. */
	fprintf(fp, "    if (!noct_ex_vfmaf32x4_helper(env, %d, %d, %d)) return false;\n", vd, va, (vb << 8) | vc);

	/* Succeeded: vector FMA emitted. */
	return true;
}
#endif

#if defined(NOCT_USE_OPTIMIZER)
/* Emit a 4-lane vector comparison helper call for OP_VCMPI32X4 / OP_VCMPF32X4. */
static INLINE bool
cback_visit_vcmp_op(
	struct lir_func *func,
	uint32_t *pc,
	bool is_float)
{
	int vd;
	int va;
	int vb;
	int pred;
	const char *helper;
	bool ok;

	/* Read the mask destination, source vectors, and comparison predicate. */
	ok = cback_get_u8(func, pc, &vd);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &va);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &vb);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &pred);
	if (!ok)
		return false;

	/* Select the float or integer vector comparison helper. */
	if (is_float)
		helper = "noct_ex_vcmpf32x4_helper";
	else
		helper = "noct_ex_vcmpi32x4_helper";

	/* Emit the guarded vector comparison helper call. */
	fprintf(fp, "    if (!%s(env, %d, %d, %d)) return false;\n", helper, vd, va, (vb << 8) | pred);

	/* Succeeded: vector comparison emitted. */
	return true;
}
#endif

#if defined(NOCT_USE_OPTIMIZER)
/* Emit a 128-bit masked vector select helper call for OP_VSELECT128. */
static INLINE bool
cback_visit_vselect128_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int vd;
	int vm;
	int vt;
	int vf;
	bool ok;

	/* Read the destination, mask, true-source, and false-source registers. */
	ok = cback_get_u8(func, pc, &vd);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &vm);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &vt);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &vf);
	if (!ok)
		return false;

	/* Emit the guarded vector select helper call. */
	fprintf(fp, "    if (!noct_ex_vselect128_helper(env, %d, %d, %d)) return false;\n", vd, vm, (vt << 8) | vf);

	/* Succeeded: vector select emitted. */
	return true;
}
#endif

#if defined(NOCT_USE_OPTIMIZER)
/* Emit a 4-lane signed min/max helper call for OP_VMINS32X4 / OP_VMAXS32X4. */
static INLINE bool
cback_visit_vminmaxs32x4_op(
	struct lir_func *func,
	uint32_t *pc,
	bool is_max)
{
	int vd;
	int va;
	int vb;
	const char *helper;
	bool ok;

	/* Read the destination and two source vector register indices. */
	ok = cback_get_u8(func, pc, &vd);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &va);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &vb);
	if (!ok)
		return false;

	/* Select the max or min vector helper. */
	if (is_max)
		helper = "noct_ex_vmaxs32x4_helper";
	else
		helper = "noct_ex_vmins32x4_helper";

	/* Emit the guarded vector min/max helper call. */
	fprintf(fp, "    if (!%s(env, %d, %d, %d)) return false;\n", helper, vd, va, vb);

	/* Succeeded: vector min/max emitted. */
	return true;
}
#endif

#if defined(NOCT_USE_OPTIMIZER)
/* Emit a masked 4-lane 32-bit store helper call for OP_VMASKSTOREI32X4. */
static INLINE bool
cback_visit_vmaskstorei32x4_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int base;
	int ofs;
	int vs;
	int vm;
	bool ok;

	/* Read the base-pointer, offset, source vector, and mask registers. */
	ok = cback_get_tmpvar(func, pc, &base);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &ofs);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &vs);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &vm);
	if (!ok)
		return false;

	/* Emit the guarded masked vector store helper call. */
	fprintf(fp, "    if (!noct_ex_vmaskstorei32x4_helper(env, %d, %d, %d)) return false;\n", base, ofs, (vs << 8) | vm);

	/* Succeeded: masked vector store emitted. */
	return true;
}
#endif

#if defined(NOCT_USE_OPTIMIZER)
/* Emit a 4-lane float induction-vector helper call for OP_VINDUCTF32X4. */
static INLINE bool
cback_visit_vinductf32x4_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int vd;
	int state;
	int step;
	bool ok;

	/* Read the destination vector, state slot, and step slot. */
	ok = cback_get_u8(func, pc, &vd);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &state);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &step);
	if (!ok)
		return false;

	/* Emit the guarded float induction helper call. */
	fprintf(fp, "    if (!noct_ex_vinductf32x4_helper(env, %d, %d, %d)) return false;\n", vd, state, step);

	/* Succeeded: float induction vector emitted. */
	return true;
}
#endif

#if defined(NOCT_USE_OPTIMIZER)
/* Emit a bounds-checked 4-lane gather helper call for OP_VGATHERI32X4_CHECKED. */
static INLINE bool
cback_visit_vgatheri32x4_checked_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int vd;
	int base;
	int plen;
	int vi;
	bool ok;

	/* Read the destination vector, base slot, length slot, and index vector. */
	ok = cback_get_u8(func, pc, &vd);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &base);
	if (!ok)
		return false;

	ok = cback_get_tmpvar(func, pc, &plen);
	if (!ok)
		return false;

	ok = cback_get_u8(func, pc, &vi);
	if (!ok)
		return false;

	/* Emit the guarded bounds-checked gather helper call. */
	fprintf(fp, "    if (!noct_ex_vgatheri32x4_checked_helper(env, %d, %d, %d)) return false;\n", vd, base, (plen << 8) | vi);

	/* Succeeded: bounds-checked gather emitted. */
	return true;
}
#endif

/* Decode and emit one bytecode instruction at *pc. */
static bool
cback_visit_op(
	struct lir_func *func,
	uint32_t *pc)
{
	int op;
	bool ok;

	/* Emit the jump target label for this instruction's bytecode offset. */
	fprintf(fp, "  L_pc_%d:\n", *pc);

	/* Read the instruction opcode byte. */
	ok = cback_get_u8(func, pc, &op);
	if (!ok)
		return false;

	/* Dispatch to the handler for the decoded opcode. */
	switch (op) {
	case OP_NOP:
		/* Advance past the single-byte no-op. */
		(*pc)++;
		break;
	case OP_LINEINFO:
		ok = cback_visit_lineinfo_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_ASSIGN:
		ok = cback_visit_assign_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_ICONST:
		ok = cback_visit_iconst_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_FCONST:
		ok = cback_visit_fconst_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_SCONST:
		ok = cback_visit_sconst_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_ACONST:
		ok = cback_visit_aconst_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_DCONST:
		ok = cback_visit_dconst_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_INC:
		ok = cback_visit_inc_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_ADD:
		ok = cback_visit_add_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_SUB:
		ok = cback_visit_sub_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_MUL:
		ok = cback_visit_mul_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_DIV:
		ok = cback_visit_div_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_MOD:
		ok = cback_visit_mod_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_AND:
		ok = cback_visit_and_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_OR:
		ok = cback_visit_or_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_XOR:
		ok = cback_visit_xor_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_NEG:
		ok = cback_visit_neg_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_NOT:
		ok = cback_visit_not_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_COND:
		ok = cback_visit_cond_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_LT:
		ok = cback_visit_lt_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_LTE:
		ok = cback_visit_lte_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_GT:
		ok = cback_visit_gt_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_GTE:
		ok = cback_visit_gte_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_EQ:
		ok = cback_visit_eq_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_EQI:
		/* Same as EQ. EQI is an optimization hint for JIT-compiler. */
		ok = cback_visit_eq_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_NEQ:
		ok = cback_visit_neq_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_SHL:
		ok = cback_visit_shl_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_SHR:
		ok = cback_visit_shr_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_STOREARRAY:
		ok = cback_visit_storearray_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_LOADARRAY:
		ok = cback_visit_loadarray_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_LEN:
		ok = cback_visit_len_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_GETDICTKEYBYINDEX:
		ok = cback_visit_getdictkeybyindex_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_GETDICTVALBYINDEX:
		ok = cback_visit_getdictvalbyindex_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_LOADSYMBOL:
		ok = cback_visit_loadsymbol_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_STORESYMBOL:
		ok = cback_visit_storesymbol_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_LOADDOT:
		ok = cback_visit_loaddot_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_STOREDOT:
		ok = cback_visit_storedot_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_CALL:
		ok = cback_visit_call_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_THISCALL:
		ok = cback_visit_thiscall_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_JMP:
		ok = cback_visit_jmp_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_JMPIFTRUE:
		ok = cback_visit_jmpiftrue_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_JMPIFFALSE:
		ok = cback_visit_jmpiffalse_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_JMPIFEQ:
		/* Same as JMPIFTRUE. (JMPIFEQ is an optimization hint for JIT-compiler.) */
		ok = cback_visit_jmpiftrue_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_LICONST:
		ok = cback_visit_liconst_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_LFCONST:
		ok = cback_visit_lfconst_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_SAFEPOINT:
		ok = cback_visit_safepoint_op(func, pc);
		if (!ok)
			return false;
		break;
#if defined(NOCT_USE_OPTIMIZER)
	case OP_PBASE:
		ok = cback_visit_pbase_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_PLEN:
		ok = cback_visit_plen_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_PCHECK:
		ok = cback_visit_pcheck_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_TYPEIS:
		ok = cback_visit_typeis_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_PLOAD8U:
		ok = cback_visit_pload8u_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_PSTORE8:
		ok = cback_visit_pstore8_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_CHECKTYPE:
		ok = cback_visit_checktype_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_PLOAD8S:
		ok = cback_visit_pload8s_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_PLOAD16U:
		ok = cback_visit_pload16u_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_PLOAD16S:
		ok = cback_visit_pload16s_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_PLOAD32:
		ok = cback_visit_pload32_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_PLOAD64:
		ok = cback_visit_pload64_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_PSTORE16:
		ok = cback_visit_pstore16_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_PSTORE32:
		ok = cback_visit_pstore32_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_PSTORE64:
		ok = cback_visit_pstore64_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_PLOADF32:
		ok = cback_visit_ploadf32_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_PSTOREF32:
		ok = cback_visit_pstoref32_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_IADD:
	case OP_ISUB:
	case OP_IMUL:
	case OP_IDIV:
	case OP_IMOD:
	case OP_IAND:
	case OP_IOR:
	case OP_IXOR:
	case OP_ISHL:
	case OP_ISHR:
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
		ok = cback_visit_typed_op(func, pc, op);
		if (!ok)
			return false;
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
		ok = cback_visit_vector_op(func, pc, op);
		if (!ok)
			return false;
		break;
	case OP_VINDEX_HINT:
		ok = cback_visit_vindex_hint_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_PLOOP_HINT:
		ok = cback_visit_ploop_hint_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_TMPVAR_TYPE:
		ok = cback_visit_tmpvar_type_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_MATERIALIZE_TYPE:
		ok = cback_visit_materialize_type_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_SUBJNZ:
		ok = cback_visit_subjnz_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_VORI32X4I:
		ok = cback_visit_vori32x4i_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_VFMAF32X4:
		ok = cback_visit_vfmaf32x4_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_VCMPI32X4:
		ok = cback_visit_vcmp_op(func, pc, false);
		if (!ok)
			return false;
		break;
	case OP_VCMPF32X4:
		ok = cback_visit_vcmp_op(func, pc, true);
		if (!ok)
			return false;
		break;
	case OP_VSELECT128:
		ok = cback_visit_vselect128_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_VMASKSTOREI32X4:
		ok = cback_visit_vmaskstorei32x4_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_VINDUCTF32X4:
		ok = cback_visit_vinductf32x4_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_VGATHERI32X4_CHECKED:
		ok = cback_visit_vgatheri32x4_checked_op(func, pc);
		if (!ok)
			return false;
		break;
	case OP_VMINS32X4:
	case OP_VMAXS32X4:
		ok = cback_visit_vminmaxs32x4_op(func, pc, op == OP_VMAXS32X4);
		if (!ok)
			return false;
		break;
#endif
	default:
		printf(N_TR("Unknown opcode."));
		return false;
	}

	/* Succeeded: instruction decoded and emitted. */
	return true;
}

#if defined(NOCT_USE_OPTIMIZER)
/* Count the entries in a signature's sparse extent table. */
static uint32_t
cback_fast_extent_count(
	const struct fast_signature *signature)
{
	uint32_t count;
	uint32_t i;

	count = 0;

	/* Sum each exact parameter rank. */
	for (i = 0; i < signature->param_count; i++)
		count += signature->param[i].rank;

	/* Succeeded: total sparse extent entries counted. */
	return count;
}

/* Write the parallel arrays for one generated fast signature. */
static void
cback_write_fast_signature_arrays(
	const struct fast_signature *signature)
{
	const struct fast_param_contract *contract;
	const struct fast_extent *extent;
	uint32_t extent_count;
	uint32_t i;
	uint32_t axis;
	int restricted_flag;

	/* Compute the total number of flattened extent entries. */
	extent_count = cback_fast_extent_count(signature);

	/* Emit per-parameter contract arrays when the function takes parameters. */
	if (signature->param_count > 0) {
		fprintf(fp, "        const int fast_value_type[%u] = {", (unsigned int)signature->param_count);

		/* Write every exact runtime value tag. */
		for (i = 0; i < signature->param_count; i++)
			fprintf(fp, "%d,", signature->param[i].value_type);

		fprintf(fp, "};\n");
		fprintf(fp, "        const int fast_packed_type[%u] = {", (unsigned int)signature->param_count);

		/* Write every exact Packed element tag. */
		for (i = 0; i < signature->param_count; i++)
			fprintf(fp, "%d,", signature->param[i].packed_type);

		fprintf(fp, "};\n");
		fprintf(fp, "        const int fast_restricted[%u] = {", (unsigned int)signature->param_count);

		/* Preserve every explicit restricted declaration. */
		for (i = 0; i < signature->param_count; i++) {
			restricted_flag = signature->param[i].restricted ? 1 : 0;
			fprintf(fp, "%d,", restricted_flag);
		}

		fprintf(fp, "};\n");
		fprintf(fp, "        const uint32_t fast_rank[%u] = {", (unsigned int)signature->param_count);

		/* Write every parameter rank. */
		for (i = 0; i < signature->param_count; i++)
			fprintf(fp, "%u,", (unsigned int)signature->param[i].rank);

		fprintf(fp, "};\n");
	}

	/* Skip the sparse extent arrays when no parameter carries Packed extents. */
	if (extent_count == 0)
		return;

	/* Emit the sparse extent kind array. */
	fprintf(fp, "        const int fast_extent_kind[%u] = {", (unsigned int)extent_count);

	/* Flatten each exact-rank table in parameter order. */
	for (i = 0; i < signature->param_count; i++) {
		contract = &signature->param[i];

		/* Write every meaningful extent for this Packed parameter. */
		for (axis = 0; axis < contract->rank; axis++)
			fprintf(fp, "%d,", contract->extent[axis].kind);
	}

	/* Emit the sparse extent value array. */
	fprintf(fp, "};\n");
	fprintf(fp, "        const int64_t fast_extent_value[%u] = {", (unsigned int)extent_count);

	/* Flatten every extent value in the same sparse order. */
	for (i = 0; i < signature->param_count; i++) {
		contract = &signature->param[i];

		/* Write constants or referenced parameter indices. */
		for (axis = 0; axis < contract->rank; axis++) {
			extent = &contract->extent[axis];
			if (extent->kind == FAST_EXTENT_PARAM) {
				fprintf(fp, "%lldLL,", (long long)extent->value.param_index);
			} else {
				fprintf(fp, "%lldLL,", (long long)extent->value.constant);
			}
		}
	}

	fprintf(fp, "};\n");
}
#endif

/* Write the function-registration entry point for generated code. */
static bool
cback_write_aot_init(void)
{
	uint32_t i;
	uint32_t j;
	bool has_initializer;
	const char *out_func_arg;
#if defined(NOCT_USE_OPTIMIZER)
	const struct fast_signature *signature;
	uint32_t extent_count;
	const char *val_types_arg;
	const char *packed_types_arg;
	const char *restricted_arg;
	const char *rank_arg;
	const char *extent_kind_arg;
	const char *extent_value_arg;
#endif

	has_initializer = false;

	/* Find whether generated initialization needs a return slot. */
	for (i = 0; i < func_count; i++) {
		if (strncmp(func_table[i].name, "$init.", 6) == 0) {
			has_initializer = true;
			break;
		}
	}

	/* Emit the init_aot_code() header and optional initializer return slot. */
	fprintf(fp, "bool init_aot_code(NoctEnv *env)\n");
	fprintf(fp, "{\n");
	if (has_initializer)
		fprintf(fp, "    NoctValue init_ret;\n");

	/* Register every translated function and restore fast metadata. */
	for (i = 0; i < func_count; i++) {
		fprintf(fp, "    {\n");
		if (func_table[i].is_fast)
			fprintf(fp, "        NoctFunc *registered_func;\n");

		/* Emit the parameter name array when the function accepts parameters. */
		if (func_table[i].param_count > 0) {
			fprintf(fp, "        const char *params[] = {");

			/* Write every source-level parameter name. */
			for (j = 0; j < func_table[i].param_count; j++)
				fprintf(fp, "\"%s\",", func_table[i].param_name[j]);

			fprintf(fp, "};\n");
		}

		/* Emit fast-signature metadata arrays when the function is fast-eligible. */
		if (func_table[i].is_fast) {
#if defined(NOCT_USE_OPTIMIZER)
			signature = fast_info_signature(func_table[i].fast_info);
			if (signature == NULL)
				return false;

			cback_write_fast_signature_arrays(signature);
#else
			return false;
#endif
		}

		/* Select the output handle argument when fast metadata must be attached. */
		if (func_table[i].is_fast)
			out_func_arg = "&registered_func";
		else
			out_func_arg = "NULL";

		/* Register the C function with the Noct runtime environment. */
		if (func_table[i].param_count > 0) {
			fprintf(fp,
				"        if (!noct_register_cfunc(env, \"%s\", %d, params, L_%s, %s))\n",
				func_table[i].name,
				func_table[i].param_count,
				func_table[i].c_name,
				out_func_arg);
			fprintf(fp, "            return false;\n");
		} else {
			fprintf(fp,
				"        if (!noct_register_cfunc(env, \"%s\", 0, NULL, L_%s, %s))\n",
				func_table[i].name,
				func_table[i].c_name,
				out_func_arg);
			fprintf(fp, "            return false;\n");
		}

		/* Attach fast-path contract arrays to the registered NoctFunc. */
		if (func_table[i].is_fast) {
#if defined(NOCT_USE_OPTIMIZER)
			signature = fast_info_signature(func_table[i].fast_info);
			extent_count = cback_fast_extent_count(signature);

			/* Select parameter-array symbols or NULL for zero-parameter functions. */
			if (signature->param_count > 0) {
				val_types_arg = "fast_value_type";
				packed_types_arg = "fast_packed_type";
				restricted_arg = "fast_restricted";
				rank_arg = "fast_rank";
			} else {
				val_types_arg = "NULL";
				packed_types_arg = "NULL";
				restricted_arg = "NULL";
				rank_arg = "NULL";
			}

			/* Select sparse extent-array symbols or NULL when no extents exist. */
			if (extent_count > 0) {
				extent_kind_arg = "fast_extent_kind";
				extent_value_arg = "fast_extent_value";
			} else {
				extent_kind_arg = "NULL";
				extent_value_arg = "NULL";
			}

			fprintf(fp,
				"        if (!noct_ex_mark_fast_func(registered_func, %u, %d, %u, %s, %s, %s, %s, %s, %s))\n",
				(unsigned int)func_table[i].tmpvar_size,
				signature->return_type,
				(unsigned int)signature->param_count,
				val_types_arg,
				packed_types_arg,
				restricted_arg,
				rank_arg,
				extent_kind_arg,
				extent_value_arg);
			fprintf(fp, "            return false;\n");
#else
			return false;
#endif
		}

		fprintf(fp, "    }\n");
	}

	/* Execute every translated load-time initializer. */
	for (i = 0; i < func_count; i++) {
		if (strncmp(func_table[i].name, "$init.", 6) != 0)
			continue;

		fprintf(fp,
			"    if (!noct_enter_vm(env, \"%s\", 0, NULL, &init_ret))\n",
			func_table[i].name);
		fprintf(fp, "        return false;\n");
	}

	/* Emit the init_aot_code() success return and closing brace. */
	fprintf(fp, "    return true;\n");
	fprintf(fp, "}\n");
	fprintf(fp, "\n");

	/* Succeeded: AOT initialization entry point emitted. */
	return true;
}
