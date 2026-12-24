/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * scmback: GNU Guile Scheme translation backend
 *
 * This backend emits Guile Scheme code and assumes a small runtime that
 * provides noct-array-ref, noct-array-set!, noct-dot-ref, noct-dot-set!,
 * noct-dict, noct-new, noct-for-each, noct-for-each-kv and noct-eq?.
 * Noct arrays are emitted as Scheme lists so that subscript assignment can
 * grow them dynamically.
 */

#include <noct/noct.h>
#include "ast.h"
#include "hir.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <assert.h>

/* False assertion sentinel for unreachable switch branches. */
#define NEVER_COME_HERE		0

/* False assertion sentinel for unimplemented HIR node kinds. */
#define NOT_IMPLEMENTED		0

/*
 * Output Scheme source file stream.
 *
 * Opened by noct_scmback_start() and closed by noct_scmback_finalize(); NULL
 * when no translation is active.
 */
static FILE *fp;

/* Current Scheme S-expression indentation depth (two spaces per level). */
static int indent;

/* Whether a top-level Noct main() function was seen in the translated unit. */
static bool has_main;

/* HIR block of the function currently being translated, for scope lookups. */
static struct hir_block *cur_func;

/* Current nesting depth of active loop constructs for break emission. */
static int loop_nest;

/* Duplicated source file name for the function currently being translated. */
static char *scmback_file_name;

/* Current HIR source line number recorded for diagnostic reporting. */
static int scmback_error_line;

/* Formatted fatal error message buffer populated by scmback_fatal(). */
static char scmback_error_message[65536];

/*
 * Forward declarations.
 */
static const char *func_name_sanitizer(const char *name);
static bool scmback_translate_func(struct hir_block *func);
static bool is_parameter_name(const char *symbol);
static bool is_local_name(const char *symbol);
static bool scmback_visit_block(struct hir_block *block);
static bool scmback_visit_basic_block(struct hir_block *block);
static bool scmback_visit_if_block(struct hir_block *block);
static bool scmback_visit_for_block(struct hir_block *block);
static bool scmback_visit_for_range_block(struct hir_block *block);
static bool scmback_visit_for_kv_block(struct hir_block *block);
static bool scmback_visit_for_v_block(struct hir_block *block);
static bool scmback_visit_while_block(struct hir_block *block);
static bool scmback_visit_stmt(struct hir_stmt *stmt);
static bool scmback_visit_expr(struct hir_expr *expr);
static bool scmback_visit_unary_expr(struct hir_expr *expr);
static bool scmback_visit_binary_expr(struct hir_expr *expr);
static bool scmback_visit_dot_expr(struct hir_expr *expr);
static bool scmback_visit_call_expr(struct hir_expr *expr);
static bool scmback_visit_thiscall_expr(struct hir_expr *expr);
static bool scmback_visit_array_expr(struct hir_expr *expr);
static bool scmback_visit_dict_expr(struct hir_expr *expr);
static bool scmback_visit_new_expr(struct hir_expr *expr);
static bool scmback_visit_term(struct hir_term *term);
static void scmback_put(const char *format, ...);
static void scmback_put_indent(void);
static void scmback_put_string_literal(const char *s);
static void scmback_fatal(const char *msg, ...);
static void scmback_out_of_memory(void);

/*
 * Start the Guile Scheme backend and open the destination file.
 *
 * Resets translation state before opening fname for binary writing.
 */
NOCT_DLL
bool
noct_scmback_start(
	const char *fname)
{
	/* Reset per-session indentation and entry-point tracking. */
	indent = 0;
	has_main = false;

	/* Open the destination Scheme file for writing. */
	fp = fopen(fname, "wb");
	if (fp == NULL) {
		scmback_fatal(N_TR("Cannot open file %s."));
		return false;
	}

	/* Succeeded: output stream is ready for Scheme definitions. */
	return true;
}

/*
 * Translate a Noct source buffer into Guile Scheme definitions.
 *
 * Parses the source into AST/HIR and emits one Scheme procedure per function.
 */
NOCT_DLL
bool
noct_scmback_translate(
	const char *fname,
	const char *data)
{
	uint32_t func_count;
	uint32_t i;
	struct hir_block *hfunc;
	uint32_t require_count;
	int cmp;
	bool ok;

	/* Parse the source buffer into an AST. */
	ok = ast_build(fname, data);
	if (!ok) {
		printf(N_TR("Error: %s:%d: %s\n"), ast_get_file_name(), ast_get_error_line(), ast_get_error_message());
		return false;
	}

	/* Reject require directives because Scheme output is emitted as one file. */
	require_count = ast_get_require_count();
	if (require_count != 0) {
		printf("%s", N_TR("Error: require is not supported by the Scheme transpiler.\n"));
		ast_cleanup();
		return false;
	}

	/* Transform the AST into HIR. */
	ok = hir_build();
	if (!ok) {
		printf(N_TR("Error: %s:%d: %s\n"), hir_get_file_name(), hir_get_error_line(), hir_get_error_message());
		return false;
	}

	/* Translate every HIR function into a Guile Scheme procedure. */
	func_count = hir_get_function_count();
	for (i = 0; i < func_count; i++) {
		/* Fetch the next HIR function and reject __fast functions. */
		hfunc = hir_get_function(i);
		if (hfunc->val.func.is_fast) {
			printf("%s", N_TR("Error: __fast func is not supported by the Scheme transpiler.\n"));
			hir_cleanup();
			ast_cleanup();
			return false;
		}

		/* Track the active function so symbol lookups know local scope. */
		cur_func = hfunc;

		/* Record whether a main() entry point is present for finalization. */
		cmp = strcmp(hfunc->val.func.name, "main");
		if (cmp == 0)
			has_main = true;

		/* Emit the Scheme procedure for this HIR function. */
		ok = scmback_translate_func(hfunc);
		if (!ok)
			return false;
	}

	/* Release intermediate AST and HIR state for this source file. */
	hir_cleanup();
	ast_cleanup();

	/* Succeeded: all functions in this file were emitted. */
	return true;
}

/*
 * Finalize the Guile Scheme backend and emit runtime helper definitions.
 *
 * Writes the Scheme runtime helpers, invokes (main) if defined, and closes
 * the output file.
 */
NOCT_DLL
bool
noct_scmback_finalize(void)
{
	/* Require an active output stream opened by noct_scmback_start(). */
	if (fp == NULL)
		return false;

	/*
	 * Runtime helpers.
	 *
	 * Noct arrays are represented as Scheme lists here, because Guile
	 * vectors are fixed-size.  noct-subscript-set! returns the updated
	 * collection, so the code generator must assign it back to the base
	 * variable when the base is a symbol.
	 */
	scmback_put("(define noct-helpers #t)\n");
	scmback_put("(define (newArray size)\n");
	scmback_put("  (make-list size #f))\n");
	scmback_put("(define (noct-list-set lst idx val)\n");
	scmback_put("  (let loop ((xs lst) (i idx))\n");
	scmback_put("    (cond\n");
	scmback_put("     ((< i 0)\n");
	scmback_put("      (error \"noct-list-set: negative index\" idx))\n");
	scmback_put("     ((null? xs)\n");
	scmback_put("      (if (= i 0)\n");
	scmback_put("          (list val)\n");
	scmback_put("          (cons 0 (loop '() (- i 1)))))\n");
	scmback_put("     ((= i 0)\n");
	scmback_put("      (cons val (cdr xs)))\n");
	scmback_put("     (else\n");
	scmback_put("      (cons (car xs) (loop (cdr xs) (- i 1)))))))\n");
	scmback_put("(define (noct-list-push lst val)\n");
	scmback_put("  (append lst (list val)))\n");
	scmback_put("(define (noct-list-pop lst)\n");
	scmback_put("  (let loop ((xs lst))\n");
	scmback_put("    (cond\n");
	scmback_put("     ((null? xs)\n");
	scmback_put("      '())\n");
	scmback_put("     ((null? (cdr xs))\n");
	scmback_put("      '())\n");
	scmback_put("     (else\n");
	scmback_put("      (cons (car xs) (loop (cdr xs)))))))\n");
	scmback_put("(define (noct-array-ref arr idx)\n");
	scmback_put("  (noct-subscript-ref arr idx))\n");
	scmback_put("(define (noct-array-set! arr idx val)\n");
	scmback_put("  (noct-subscript-set! arr idx val))\n");
	scmback_put("(define (noct-array-push arr val)\n");
	scmback_put("  (cond\n");
	scmback_put("   ((list? arr) (noct-list-push arr val))\n");
	scmback_put("   (else (error \"noct-array-push: unsupported object\" arr))))\n");
	scmback_put("(define (noct-array-pop arr)\n");
	scmback_put("  (cond\n");
	scmback_put("   ((list? arr) (noct-list-pop arr))\n");
	scmback_put("   (else (error \"noct-array-pop: unsupported object\" arr))))\n");
	scmback_put("(define (noct-dot-ref obj key)\n");
	scmback_put("  (cond\n");
	scmback_put("   ((hash-table? obj)\n");
	scmback_put("    (hash-ref obj key #f))\n");
	scmback_put("   ((and (string? obj) (eq? key 'length))\n");
	scmback_put("    (string-length obj))\n");
	scmback_put("   ((and (list? obj) (eq? key 'push))\n");
	scmback_put("    (lambda (val) (noct-list-push obj val)))\n");
	scmback_put("   ((and (list? obj) (eq? key 'pop))\n");
	scmback_put("    (lambda () (noct-list-pop obj)))\n");
	scmback_put("   ((and (list? obj) (eq? key 'length))\n");
	scmback_put("    (length obj))\n");
	scmback_put("   ((and (vector? obj) (eq? key 'length))\n");
	scmback_put("    (vector-length obj))\n");
	scmback_put("   (else\n");
	scmback_put("    (error \"noct-dot-ref: unsupported object/key\" obj key))))\n");
	scmback_put("(define (noct-dot-set! obj key val)\n");
	scmback_put("  (cond\n");
	scmback_put("   ((hash-table? obj)\n");
	scmback_put("    (hash-set! obj key val)\n");
	scmback_put("    val)\n");
	scmback_put("   (else\n");
	scmback_put("    (error \"noct-dot-set!: unsupported object/key\" obj key val))))\n");
	scmback_put("(define (noct-dict . pairs)\n");
	scmback_put("  (let ((h (make-hash-table)))\n");
	scmback_put("    (for-each\n");
	scmback_put("     (lambda (p)\n");
	scmback_put("       (hash-set! h (car p) (cdr p)))\n");
	scmback_put("     pairs)\n");
	scmback_put("    h))\n");
	scmback_put("(define (noct-new cls init)\n");
	scmback_put("  (let ((h (make-hash-table)))\n");
	scmback_put("    (hash-for-each\n");
	scmback_put("     (lambda (k v)\n");
	scmback_put("       (hash-set! h k v))\n");
	scmback_put("     cls)\n");
	scmback_put("    (hash-for-each\n");
	scmback_put("     (lambda (k v)\n");
	scmback_put("       (hash-set! h k v))\n");
	scmback_put("     init)\n");
	scmback_put("    h))\n");
	scmback_put("(define (noct-for-each proc collection)\n");
	scmback_put("  (cond\n");
	scmback_put("   ((list? collection)\n");
	scmback_put("    (for-each proc collection))\n");
	scmback_put("   ((hash-table? collection)\n");
	scmback_put("    (hash-for-each\n");
	scmback_put("     (lambda (k v)\n");
	scmback_put("       (proc v))\n");
	scmback_put("     collection))\n");
	scmback_put("   ((vector? collection)\n");
	scmback_put("    (let loop ((i 0))\n");
	scmback_put("      (if (< i (vector-length collection))\n");
	scmback_put("          (begin\n");
	scmback_put("            (proc (vector-ref collection i))\n");
	scmback_put("            (loop (+ i 1)))\n");
	scmback_put("          #t)))\n");
	scmback_put("   (else\n");
	scmback_put("    (error \"noct-for-each: unsupported collection\" collection))))\n");
	scmback_put("(define (noct-for-each-kv proc collection)\n");
	scmback_put("  (cond\n");
	scmback_put("   ((hash-table? collection)\n");
	scmback_put("    (hash-for-each proc collection))\n");
	scmback_put("   ((list? collection)\n");
	scmback_put("    (let loop ((i 0) (xs collection))\n");
	scmback_put("      (if (null? xs)\n");
	scmback_put("          #t\n");
	scmback_put("          (begin\n");
	scmback_put("            (proc i (car xs))\n");
	scmback_put("            (loop (+ i 1) (cdr xs))))))\n");
	scmback_put("   ((vector? collection)\n");
	scmback_put("    (let loop ((i 0))\n");
	scmback_put("      (if (< i (vector-length collection))\n");
	scmback_put("          (begin\n");
	scmback_put("            (proc i (vector-ref collection i))\n");
	scmback_put("            (loop (+ i 1)))\n");
	scmback_put("          #t)))\n");
	scmback_put("   (else\n");
	scmback_put("    (error \"noct-for-each-kv: unsupported collection\" collection))))\n");
	scmback_put("(define (noct-eq? a b)\n");
	scmback_put("  (equal? a b))\n");
	scmback_put("(define (noct-plus a b)\n");
	scmback_put("  (cond\n");
	scmback_put("   ((and (number? a) (number? b))\n");
	scmback_put("    (+ a b))\n");
	scmback_put("   ((or (string? a) (string? b))\n");
	scmback_put("    (string-append\n");
	scmback_put("     (if (string? a) a (object->string a))\n");
	scmback_put("     (if (string? b) b (object->string b))))\n");
	scmback_put("   (else\n");
	scmback_put("    (error \"unsupported + operands\" a b))))\n");
	scmback_put("(define (noct-subscript-ref obj key)\n");
	scmback_put("  (cond\n");
	scmback_put("   ((list? obj)\n");
	scmback_put("    (list-ref obj key))\n");
	scmback_put("   ((hash-table? obj)\n");
	scmback_put("    (hash-ref obj key #f))\n");
	scmback_put("   ((vector? obj)\n");
	scmback_put("    (vector-ref obj key))\n");
	scmback_put("   (else\n");
	scmback_put("    (error \"noct-subscript-ref: unsupported object\" obj))))\n");
	scmback_put("(define (noct-subscript-set! obj key val)\n");
	scmback_put("  (cond\n");
	scmback_put("   ((list? obj)\n");
	scmback_put("    (noct-list-set obj key val))\n");
	scmback_put("   ((hash-table? obj)\n");
	scmback_put("    (hash-set! obj key val)\n");
	scmback_put("    obj)\n");
	scmback_put("   ((vector? obj)\n");
	scmback_put("    (vector-set! obj key val)\n");
	scmback_put("    obj)\n");
	scmback_put("   (else\n");
	scmback_put("    (error \"noct-subscript-set!: unsupported object\" obj))))\n");
	scmback_put("(define (noct-global-set! sym val)\n");
	scmback_put("  (module-define! (current-module) sym val)\n");
	scmback_put("  val)\n");
	scmback_put("(define (print s) (display s) (newline))\n");
	scmback_put("(define (noct-list-take lst n)\n");
	scmback_put("  (cond\n");
	scmback_put("   ((<= n 0) '())\n");
	scmback_put("   ((null? lst) '())\n");
	scmback_put("   (else\n");
	scmback_put("    (cons (car lst)\n");
	scmback_put("          (noct-list-take (cdr lst) (- n 1))))))\n");
	scmback_put("(define (noct-list-resize lst new-size)\n");
	scmback_put("  (let ((len (length lst)))\n");
	scmback_put("    (cond\n");
	scmback_put("     ((< new-size len)\n");
	scmback_put("      (noct-list-take lst new-size))\n");
	scmback_put("     ((> new-size len)\n");
	scmback_put("      (append lst\n");
	scmback_put("              (make-list (- new-size len) 0)))\n");
	scmback_put("     (else\n");
	scmback_put("      lst))))\n");
	scmback_put("(define (noct-array-resize arr size)\n");
	scmback_put("  (cond\n");
	scmback_put("   ((list? arr)\n");
	scmback_put("    (noct-list-resize arr size))\n");
	scmback_put("   (else\n");
	scmback_put("    (error \"noct-array-resize: unsupported object\" arr))))\n");
	scmback_put("(define (noct-length obj)\n");
	scmback_put("  (cond\n");
	scmback_put("   ((list? obj)\n");
	scmback_put("    (length obj))\n");
	scmback_put("   ((string? obj)\n");
	scmback_put("    (string-length obj))\n");
	scmback_put("   ((vector? obj)\n");
	scmback_put("    (vector-length obj))\n");
	scmback_put("   ((hash-table? obj)\n");
	scmback_put("    (hash-count (const #t) obj))\n");
	scmback_put("   (else\n");
	scmback_put("    (error \"length: unsupported object\" obj))))\n");
	scmback_put("(define (noct-div a b)\n");
	scmback_put("  (cond\n");
	scmback_put("   ((and (integer? a)\n");
	scmback_put("         (integer? b))\n");
	scmback_put("    (quotient a b))\n");
	scmback_put("   (else\n");
	scmback_put("    (/ (exact->inexact a)\n");
	scmback_put("       (exact->inexact b)))))\n");
	scmback_put("(define (noct-and a b)\n");
	scmback_put("  (cond\n");
	scmback_put("   ((and (boolean? a)\n");
	scmback_put("         (boolean? b))\n");
	scmback_put("    (and a b))\n");
	scmback_put("   ((and (integer? a)\n");
	scmback_put("         (integer? b))\n");
	scmback_put("    (logand a b))\n");
	scmback_put("   (else\n");
	scmback_put("    (if a b a))))\n");
	scmback_put("(define (noct-or a b)\n");
	scmback_put("  (cond\n");
	scmback_put("   ((and (boolean? a)\n");
	scmback_put("         (boolean? b))\n");
	scmback_put("    (or a b))\n");
	scmback_put("   ((and (integer? a)\n");
	scmback_put("         (integer? b))\n");
	scmback_put("    (logior a b))\n");
	scmback_put("   (else\n");
	scmback_put("    (if a a b))))\n");

	/* Emit the top-level entry call when main() was translated. */
	if (has_main)
		scmback_put("\n(main)\n");

	/* Close the output Scheme file stream. */
	fclose(fp);
	fp = NULL;

	/* Succeeded: Scheme output file is complete. */
	return true;
}

/* Sanitize a Noct function name into a valid Scheme identifier. */
static const char *
func_name_sanitizer(
	const char *name)
{
	static char buf[1024];
	const char *s;
	char *d;
	int is_alnum;

	/* Leave ordinary identifiers unchanged. */
	if (name[0] != '$')
		return name;

	/* Replace non-alphanumeric characters in compiler-generated names. */
	s = name;
	d = buf;
	while (*s != '\0') {
		is_alnum = isalnum(*s);
		if (is_alnum)
			*d = *s;
		else
			*d = '_';

		s++;
		d++;
	}

	/* Succeeded: sanitized identifier resides in the static buffer. */
	return buf;
}

/* Translate one HIR function into a Guile Scheme procedure definition. */
static bool
scmback_translate_func(
	struct hir_block *func)
{
	struct hir_block *cur_block;
	struct hir_local *local;
	bool first_local;
	bool is_param;
	bool ok;
	uint32_t i;

	/* Record the source file name for error diagnostics in this function. */
	scmback_file_name = strdup(func->val.func.file_name);
	if (scmback_file_name == NULL) {
		scmback_out_of_memory();
		return false;
	}

	/* Emit the Scheme procedure header and parameter list. */
	scmback_put("(define (%s", func_name_sanitizer(func->val.func.name));
	for (i = 0; i < func->val.func.param_count; i++)
		scmback_put(" %s", func->val.func.param_name[i]);

	scmback_put(")\n");

	/* Emit the let-binding frame for non-parameter local variables. */
	indent++;
	scmback_put_indent();
	scmback_put("(let (");
	local = func->val.func.local;
	first_local = true;
	while (local != NULL) {
		/* Bind each local variable that is not already a formal parameter. */
		is_param = is_parameter_name(local->symbol);
		if (!is_param) {
			if (!first_local)
				scmback_put(" ");

			scmback_put("(%s 0)", local->symbol);
			first_local = false;
		}

		local = local->next;
	}
	scmback_put(")\n");

	/* Wrap the body in call/cc so Noct return statements can escape early. */
	indent++;
	scmback_put_indent();
	scmback_put("(call/cc\n");
	indent++;
	scmback_put_indent();
	scmback_put("(lambda (%%return)\n");

	/* Emit every reachable HIR block in the function body. */
	indent++;
	cur_block = func->val.func.inner;
	while (cur_block != NULL) {
		/* Translate the current HIR block. */
		ok = scmback_visit_block(cur_block);
		if (!ok)
			return false;

		/* Stop after an unconditional control-flow terminator block. */
		if (cur_block->stop)
			break;

		cur_block = cur_block->succ;
	}

	/* Emit the default fallthrough return value and close all forms. */
	scmback_put_indent();
	scmback_put("0\n");

	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n\n");

	/* Succeeded: Scheme procedure emitted. */
	return true;
}

/* Check whether symbol names a formal parameter of the active function. */
static bool
is_parameter_name(
	const char *symbol)
{
	uint32_t i;
	int cmp;

	/* Scan the current function's parameter list for an exact match. */
	for (i = 0; i < cur_func->val.func.param_count; i++) {
		cmp = strcmp(cur_func->val.func.param_name[i], symbol);
		if (cmp == 0)
			return true;
	}

	/* Report that symbol is not a formal parameter. */
	return false;
}

/* Check whether symbol names a local variable of the active function. */
static bool
is_local_name(
	const char *symbol)
{
	struct hir_local *local;
	int cmp;

	/* Walk the current function's local variable list for an exact match. */
	local = cur_func->val.func.local;
	while (local != NULL) {
		cmp = strcmp(local->symbol, symbol);
		if (cmp == 0)
			return true;

		local = local->next;
	}

	/* Report that symbol is not a local variable. */
	return false;
}

/* Dispatch translation for one HIR block node. */
static bool
scmback_visit_block(
	struct hir_block *block)
{
	bool ok;

	assert(block != NULL);

	/* Record the block's line number for error reporting. */
	scmback_error_line = block->line;

	/* Emit Scheme code according to the HIR block kind. */
	switch (block->type) {
	case HIR_BLOCK_BASIC:
		ok = scmback_visit_basic_block(block);
		if (!ok)
			return false;
		break;
	case HIR_BLOCK_IF:
		ok = scmback_visit_if_block(block);
		if (!ok)
			return false;
		break;
	case HIR_BLOCK_FOR:
		ok = scmback_visit_for_block(block);
		if (!ok)
			return false;
		break;
	case HIR_BLOCK_WHILE:
		ok = scmback_visit_while_block(block);
		if (!ok)
			return false;
		break;
	case HIR_BLOCK_END:
		/* Succeeded: end marker emits no code. */
		return true;
	default:
		assert(NEVER_COME_HERE);
		break;
	}

	/* Succeeded: HIR block emitted. */
	return true;
}

/* Emit every statement in a basic block sequentially. */
static bool
scmback_visit_basic_block(
	struct hir_block *block)
{
	struct hir_stmt *stmt;
	bool ok;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_BASIC);

	/* Translate each statement in the basic block's linked list. */
	stmt = block->val.basic.stmt_list;
	while (stmt != NULL) {
		/* Emit Scheme code for the current statement. */
		ok = scmback_visit_stmt(stmt);
		if (!ok)
			return false;

		stmt = stmt->next;
	}

	/* Succeeded: basic block emitted. */
	return true;
}

/* Emit a Scheme conditional form for an HIR if/else-if/else chain. */
static bool
scmback_visit_if_block(
	struct hir_block *block)
{
	struct hir_block *b;
	bool ok;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_IF);

	/* Emit the opening (if <cond> header. */
	scmback_put_indent();
	scmback_put("(if ");
	ok = scmback_visit_expr(block->val.if_.cond);
	if (!ok)
		return false;

	scmback_put("\n");

	/* Emit the consequent branch body or a dummy 0 if empty. */
	b = block->val.if_.inner;
	if (b != NULL) {
		indent++;
		scmback_put_indent();
		scmback_put("(begin\n");
		indent++;

		/* Emit each block in the consequent arm until termination or break. */
		while (b != NULL) {
			/* Translate the next block in the arm. */
			ok = scmback_visit_block(b);
			if (!ok)
				return false;

			/* Emit a loop continue or break escape when the block terminates early. */
			if (b->stop) {
				if (b->succ != NULL &&
				    b->succ->parent != NULL &&
				    (b->succ->parent->type == HIR_BLOCK_FOR ||
				     b->succ->parent->type == HIR_BLOCK_WHILE)) {
					scmback_put_indent();
					scmback_put("(%%continue 0)\n");
					break;
				} else {
					if (loop_nest > 0) {
						scmback_put_indent();
						scmback_put("(%%break 0)\n");
						break;
					}
				}
			}

			b = b->succ;
		}

		indent--;
		scmback_put_indent();
		scmback_put(")\n");
	} else {
		indent++;
		scmback_put_indent();
		scmback_put("0\n");
		indent--;
	}

	/* Emit the chained else-if / else branch, or #f if there is none. */
	if (block->val.if_.chain_next != NULL) {
		if (block->val.if_.chain_next->val.if_.cond == NULL) {
			/* Emit the terminal else arm. */
			b = block->val.if_.chain_next->val.if_.inner;
			if (b != NULL) {
				scmback_put_indent();
				scmback_put("(begin\n");
				indent++;

				/* Emit each block in the else arm until termination or break. */
				while (b != NULL) {
					/* Translate the next block in the else arm. */
					ok = scmback_visit_block(b);
					if (!ok)
						return false;

					/* Emit a loop continue or break escape when the block terminates early. */
					if (b->stop) {
						if (b->succ != NULL &&
						    b->succ->parent != NULL &&
						    (b->succ->parent->type == HIR_BLOCK_FOR ||
						     b->succ->parent->type == HIR_BLOCK_WHILE)) {
							scmback_put_indent();
							scmback_put("(%%continue 0)\n");
							break;
						} else {
							if (loop_nest > 0) {
								scmback_put_indent();
								scmback_put("(%%break 0)\n");
								break;
							}
						}
					}

					b = b->succ;
				}

				indent--;
				scmback_put_indent();
				scmback_put(")\n");
			} else {
				scmback_put_indent();
				scmback_put("0\n");
				indent--;
			}
		} else {
			/* Recurse for the next else-if condition in the chain. */
			ok = scmback_visit_if_block(block->val.if_.chain_next);
			if (!ok)
				return false;
		}
	} else {
		scmback_put_indent();
		scmback_put("#f\n");
	}

	/* Close the (if ...) form. */
	indent--;
	scmback_put_indent();
	scmback_put(")\n");

	/* Succeeded: if/else-if/else chain emitted. */
	return true;
}

/* Dispatch translation for ranged, key-value, and value-only for loops. */
static bool
scmback_visit_for_block(
	struct hir_block *block)
{
	bool ok;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_FOR);

	/* Dispatch by loop form. */
	if (block->val.for_.is_ranged) {
		/* This is a ranged-for loop. */
		ok = scmback_visit_for_range_block(block);
		if (!ok)
			return false;
	} else if (block->val.for_.key_symbol != NULL) {
		/* This is a for-each-key-and-value loop. */
		ok = scmback_visit_for_kv_block(block);
		if (!ok)
			return false;
	} else {
		/* This is a for-each-value loop. */
		ok = scmback_visit_for_v_block(block);
		if (!ok)
			return false;
	}

	/* Succeeded: for loop emitted. */
	return true;
}

/* Emit a named-let loop for a ranged for (i in start..stop) block. */
static bool
scmback_visit_for_range_block(
	struct hir_block *block)
{
	struct hir_block *b;
	bool ok;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_FOR);
	assert(block->val.for_.is_ranged);

	/* Skip emitting any loop wrapper when the loop body is empty. */
	b = block->val.for_.inner;
	if (b == NULL)
		return true;

	/*
	 * Wrap the whole loop with call/cc so that (%break 0) can escape
	 * from anywhere inside the loop body.
	 */
	scmback_put_indent();
	scmback_put("(call/cc\n");
	indent++;
	scmback_put_indent();
	scmback_put("(lambda (%%break)\n");
	indent++;

	/* Emit the named-let counter initialization and upper-bound guard. */
	scmback_put_indent();
	scmback_put("(let %%noct-loop ((%s ", block->val.for_.counter_symbol);
	ok = scmback_visit_expr(block->val.for_.start);
	if (!ok)
		return false;

	scmback_put("))\n");
	indent++;
	scmback_put_indent();
	scmback_put("(if (< %s ", block->val.for_.counter_symbol);
	ok = scmback_visit_expr(block->val.for_.stop);
	if (!ok)
		return false;

	scmback_put(")\n");
	indent++;
	scmback_put_indent();
	scmback_put("(begin\n");
	indent++;
	scmback_put_indent();
	scmback_put("(call/cc\n");
	indent++;
	scmback_put_indent();
	scmback_put("(lambda (%%continue)\n");
	indent++;
	scmback_put_indent();
	scmback_put("(begin\n");
	indent++;

	/* Emit the loop body blocks with active loop nesting tracked. */
	loop_nest++;
	while (b != NULL) {
		/* Translate the next block in the loop body. */
		ok = scmback_visit_block(b);
		if (!ok)
			return false;

		if (b->stop)
			break;

		b = b->succ;
	}
	loop_nest--;

	/* Close the continue wrapper, advance the counter, and close all forms. */
	scmback_put_indent();
	scmback_put("0\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	scmback_put_indent();
	scmback_put("(%%noct-loop (+ %s 1))\n", block->val.for_.counter_symbol);
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	scmback_put_indent();
	scmback_put("0\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");

	/* Succeeded: ranged for loop emitted. */
	return true;
}

/* Emit a noct-for-each-kv iteration for a key-value for loop. */
static bool
scmback_visit_for_kv_block(
	struct hir_block *block)
{
	struct hir_block *b;
	bool ok;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_FOR);

	/* Skip emitting any loop wrapper when the loop body is empty. */
	b = block->val.for_.inner;
	if (b == NULL)
		return true;

	/*
	 * noct-for-each-kv itself is not break-aware, so wrap the call in
	 * call/cc and let (%break 0) escape from the callback.
	 */
	scmback_put_indent();
	scmback_put("(call/cc\n");
	indent++;
	scmback_put_indent();
	scmback_put("(lambda (%%break)\n");
	indent++;

	/* Emit the callback lambda taking key and value parameters. */
	scmback_put_indent();
	scmback_put("(noct-for-each-kv\n");
	indent++;
	scmback_put_indent();
	scmback_put("(lambda (%s %s)\n", block->val.for_.key_symbol, block->val.for_.value_symbol);
	indent++;
	scmback_put_indent();
	scmback_put("(begin\n");
	indent++;
	scmback_put_indent();
	scmback_put("(call/cc\n");
	indent++;
	scmback_put_indent();
	scmback_put("(lambda (%%continue)\n");
	indent++;

	/* Emit the loop body blocks with active loop nesting tracked. */
	loop_nest++;
	while (b != NULL) {
		/* Translate the next block in the loop body. */
		ok = scmback_visit_block(b);
		if (!ok)
			return false;

		if (b->stop)
			break;

		b = b->succ;
	}
	loop_nest--;

	/* Close the callback and emit the collection expression. */
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	ok = scmback_visit_expr(block->val.for_.collection);
	if (!ok)
		return false;

	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");

	/* Succeeded: key-value for loop emitted. */
	return true;
}

/* Emit a noct-for-each iteration for a value-only for loop. */
static bool
scmback_visit_for_v_block(
	struct hir_block *block)
{
	struct hir_block *b;
	bool ok;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_FOR);

	/* Skip emitting any loop wrapper when the loop body is empty. */
	b = block->val.for_.inner;
	if (b == NULL)
		return true;

	/*
	 * noct-for-each itself is not break-aware, so wrap the call in
	 * call/cc and let (%break 0) escape from the callback.
	 */
	scmback_put_indent();
	scmback_put("(call/cc\n");
	indent++;
	scmback_put_indent();
	scmback_put("(lambda (%%break)\n");
	indent++;

	/* Emit the callback lambda taking the element value parameter. */
	scmback_put_indent();
	scmback_put("(noct-for-each\n");
	indent++;
	scmback_put_indent();
	scmback_put("(lambda (%s)\n", block->val.for_.value_symbol);
	indent++;
	scmback_put_indent();
	scmback_put("(begin\n");
	indent++;
	scmback_put_indent();
	scmback_put("(call/cc\n");
	indent++;
	scmback_put_indent();
	scmback_put("(lambda (%%continue)\n");
	indent++;

	/* Emit the loop body blocks with active loop nesting tracked. */
	loop_nest++;
	while (b != NULL) {
		/* Translate the next block in the loop body. */
		ok = scmback_visit_block(b);
		if (!ok)
			return false;

		if (b->stop)
			break;

		b = b->succ;
	}
	loop_nest--;

	/* Close the callback and emit the collection expression. */
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	scmback_put_indent();
	ok = scmback_visit_expr(block->val.for_.collection);
	if (!ok)
		return false;

	scmback_put("\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");

	/* Succeeded: value-only for loop emitted. */
	return true;
}

/* Emit a named-let loop for an HIR while block. */
static bool
scmback_visit_while_block(
	struct hir_block *block)
{
	struct hir_block *b;
	bool ok;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_WHILE);

	/* Skip emitting any loop wrapper when the loop body is empty. */
	b = block->val.while_.inner;
	if (b == NULL)
		return true;

	/*
	 * Wrap the whole loop with call/cc so that (%break 0) can escape
	 * from anywhere inside the loop body.
	 */
	scmback_put_indent();
	scmback_put("(call/cc\n");
	indent++;
	scmback_put_indent();
	scmback_put("(lambda (%%break)\n");
	indent++;

	/* Emit the named-let loop and condition test. */
	scmback_put_indent();
	scmback_put("(let %%noct-loop ()\n");
	indent++;
	scmback_put_indent();
	scmback_put("(if ");
	ok = scmback_visit_expr(block->val.while_.cond);
	if (!ok)
		return false;

	scmback_put("\n");
	indent++;
	scmback_put_indent();
	scmback_put("(begin\n");
	indent++;
	scmback_put_indent();
	scmback_put("(call/cc\n");
	indent++;
	scmback_put_indent();
	scmback_put("(lambda (%%continue)\n");
	indent++;

	/* Emit the loop body blocks with active loop nesting tracked. */
	loop_nest++;
	while (b != NULL) {
		/* Translate the next block in the loop body. */
		ok = scmback_visit_block(b);
		if (!ok)
			return false;

		if (b->stop)
			break;

		b = b->succ;
	}
	loop_nest--;

	/* Close the continue wrapper, recurse to loop top, and close all forms. */
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	scmback_put_indent();
	scmback_put("(%%noct-loop)\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");
	indent--;
	scmback_put_indent();
	scmback_put(")\n");

	/* Succeeded: while loop emitted. */
	return true;
}

/* Emit Scheme code for a single HIR assignment or expression statement. */
static bool
scmback_visit_stmt(
	struct hir_stmt *stmt)
{
	struct hir_expr *base;
	const char *symbol;
	int cmp;
	bool is_local;
	bool is_param;
	bool ok;

	assert(stmt != NULL);
	assert(stmt->rhs != NULL);

	/* Emit an assignment or return form when the statement has an LHS target. */
	if (stmt->lhs != NULL) {
		if (stmt->lhs->type == HIR_EXPR_TERM) {
			assert(stmt->lhs->val.term.term->type == HIR_TERM_SYMBOL);
			scmback_put_indent();

			/* Emit either a (%return ...) escape or a variable/global assignment. */
			cmp = strcmp(stmt->lhs->val.term.term->val.symbol, "$return");
			if (cmp == 0) {
				scmback_put("(%%return ");
				ok = scmback_visit_expr(stmt->rhs);
				if (!ok)
					return false;

				scmback_put(")\n");
			} else {
				is_local = is_local_name(stmt->lhs->val.term.term->val.symbol);
				is_param = is_parameter_name(stmt->lhs->val.term.term->val.symbol);
				if (is_local || is_param) {
					scmback_put("(set! %s ", stmt->lhs->val.term.term->val.symbol);
				} else {
					scmback_put("(noct-global-set! '%s ", stmt->lhs->val.term.term->val.symbol);
				}

				ok = scmback_visit_expr(stmt->rhs);
				if (!ok)
					return false;

				scmback_put(")\n");
			}
		} else if (stmt->lhs->type == HIR_EXPR_SUBSCR) {
			base = stmt->lhs->val.binary.expr[0];
			scmback_put_indent();

			/*
			 * For list-backed arrays, noct-subscript-set! returns the
			 * updated collection.  If the base is a simple symbol, store
			 * the result back into that symbol.
			 */
			if (base->type == HIR_EXPR_TERM &&
			    base->val.term.term->type == HIR_TERM_SYMBOL) {
				symbol = base->val.term.term->val.symbol;
				is_local = is_local_name(symbol);
				is_param = is_parameter_name(symbol);
				if (is_local || is_param) {
					scmback_put("(set! %s ", symbol);
				} else {
					scmback_put("(noct-global-set! '%s ", symbol);
				}

				scmback_put("(noct-subscript-set! ");
				ok = scmback_visit_expr(base);
				if (!ok)
					return false;

				scmback_put(" ");
				ok = scmback_visit_expr(stmt->lhs->val.binary.expr[1]);
				if (!ok)
					return false;

				scmback_put(" ");
				ok = scmback_visit_expr(stmt->rhs);
				if (!ok)
					return false;

				scmback_put(")");
				scmback_put(")\n");
			} else {
				scmback_put("(noct-subscript-set! ");
				ok = scmback_visit_expr(base);
				if (!ok)
					return false;

				scmback_put(" ");
				ok = scmback_visit_expr(stmt->lhs->val.binary.expr[1]);
				if (!ok)
					return false;

				scmback_put(" ");
				ok = scmback_visit_expr(stmt->rhs);
				if (!ok)
					return false;

				scmback_put(")\n");
			}
		} else if (stmt->lhs->type == HIR_EXPR_DOT) {
			scmback_put_indent();
			scmback_put("(noct-dot-set! ");
			ok = scmback_visit_expr(stmt->lhs->val.dot.obj);
			if (!ok)
				return false;

			scmback_put(" \"%s\" ", stmt->lhs->val.dot.symbol);
			ok = scmback_visit_expr(stmt->rhs);
			if (!ok)
				return false;

			scmback_put(")\n");
		} else {
			scmback_fatal(N_TR("LHS is not a symbol or an array element."));
			return false;
		}
	}

	/* Emit the RHS expression for standalone or side-effecting statements. */
	scmback_put_indent();
	ok = scmback_visit_expr(stmt->rhs);
	if (!ok)
		return false;

	/* Succeeded: statement emitted. */
	return true;
}

/* Emit a Scheme S-expression for an HIR expression node. */
static bool
scmback_visit_expr(
	struct hir_expr *expr)
{
	bool ok;

	assert(expr != NULL);

	/* Dispatch to the emitter for the HIR expression kind. */
	switch (expr->type) {
	case HIR_EXPR_TERM:
		ok = scmback_visit_term(expr->val.term.term);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_PAR:
		assert(NOT_IMPLEMENTED);
		scmback_put("(");
		ok = scmback_visit_expr(expr->val.unary.expr);
		if (!ok)
			return false;

		scmback_put(")");
		break;
	case HIR_EXPR_NOT:
	case HIR_EXPR_NEG:
		ok = scmback_visit_unary_expr(expr);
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
	case HIR_EXPR_LAND:
	case HIR_EXPR_LOR:
	case HIR_EXPR_XOR:
	case HIR_EXPR_SUBSCR:
		ok = scmback_visit_binary_expr(expr);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_SHL:
		scmback_put("(ash ");
		ok = scmback_visit_expr(expr->val.binary.expr[0]);
		if (!ok)
			return false;

		scmback_put(" ");
		ok = scmback_visit_expr(expr->val.binary.expr[1]);
		if (!ok)
			return false;

		scmback_put(")");
		break;
	case HIR_EXPR_SHR:
		scmback_put("(ash ");
		ok = scmback_visit_expr(expr->val.binary.expr[0]);
		if (!ok)
			return false;

		scmback_put(" (- ");
		ok = scmback_visit_expr(expr->val.binary.expr[1]);
		if (!ok)
			return false;

		scmback_put("))");
		break;
	case HIR_EXPR_DOT:
		ok = scmback_visit_dot_expr(expr);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_CALL:
		ok = scmback_visit_call_expr(expr);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_THISCALL:
		ok = scmback_visit_thiscall_expr(expr);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_ARRAY:
		ok = scmback_visit_array_expr(expr);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_DICT:
		ok = scmback_visit_dict_expr(expr);
		if (!ok)
			return false;
		break;
	case HIR_EXPR_NEW:
		ok = scmback_visit_new_expr(expr);
		if (!ok)
			return false;
		break;
	default:
		printf(N_TR("unimplemented expr: %d\n"), expr->type);
		assert(NEVER_COME_HERE);
		abort();
		break;
	}

	/* Succeeded: expression emitted. */
	return true;
}

/* Emit a Scheme form for a unary HIR expression. */
static bool
scmback_visit_unary_expr(
	struct hir_expr *expr)
{
	bool ok;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_NEG || expr->type == HIR_EXPR_NOT);

	/* Emit the Scheme prefix operator and its single operand. */
	switch (expr->type) {
	case HIR_EXPR_NEG:
		scmback_put("(- ");
		ok = scmback_visit_expr(expr->val.unary.expr);
		if (!ok)
			return false;

		scmback_put(")");
		break;
	case HIR_EXPR_NOT:
		scmback_put("(not ");
		ok = scmback_visit_expr(expr->val.unary.expr);
		if (!ok)
			return false;

		scmback_put(")");
		break;
	default:
		assert(NEVER_COME_HERE);
		break;
	}

	/* Succeeded: unary expression emitted. */
	return true;
}

/* Emit a Scheme form for a binary HIR expression. */
static bool
scmback_visit_binary_expr(
	struct hir_expr *expr)
{
	bool ok;

	assert(expr != NULL);

	/* Emit the Scheme prefix operator for this binary operation. */
	switch (expr->type) {
	case HIR_EXPR_LT:
		scmback_put("(< ");
		break;
	case HIR_EXPR_LTE:
		scmback_put("(<= ");
		break;
	case HIR_EXPR_EQ:
		scmback_put("(noct-eq? ");
		break;
	case HIR_EXPR_NEQ:
		scmback_put("(not (noct-eq? ");
		break;
	case HIR_EXPR_GTE:
		scmback_put("(>= ");
		break;
	case HIR_EXPR_GT:
		scmback_put("(> ");
		break;
	case HIR_EXPR_PLUS:
		scmback_put("(noct-plus ");
		break;
	case HIR_EXPR_MINUS:
		scmback_put("(- ");
		break;
	case HIR_EXPR_MUL:
		scmback_put("(* ");
		break;
	case HIR_EXPR_DIV:
		scmback_put("(noct-div ");
		break;
	case HIR_EXPR_MOD:
		scmback_put("(modulo ");
		break;
	case HIR_EXPR_AND:
		scmback_put("(logand ");
		break;
	case HIR_EXPR_OR:
		scmback_put("(logior ");
		break;
	case HIR_EXPR_LAND:
		scmback_put("(noct-and ");
		break;
	case HIR_EXPR_LOR:
		scmback_put("(noct-or ");
		break;
	case HIR_EXPR_XOR:
		scmback_put("(logxor ");
		break;
	case HIR_EXPR_SUBSCR:
		scmback_put("(noct-subscript-ref ");
		break;
	default:
		assert(NEVER_COME_HERE);
		break;
	}

	/* Emit both operand subexpressions separated by a space. */
	ok = scmback_visit_expr(expr->val.binary.expr[0]);
	if (!ok)
		return false;

	scmback_put(" ");
	ok = scmback_visit_expr(expr->val.binary.expr[1]);
	if (!ok)
		return false;

	/* Close the outer (not ...) wrapper for inequality comparisons. */
	if (expr->type == HIR_EXPR_NEQ)
		scmback_put(")");

	/* Close the operator form. */
	scmback_put(")");

	/* Succeeded: binary expression emitted. */
	return true;
}

/* Emit a Scheme property or length lookup for a dot expression. */
static bool
scmback_visit_dot_expr(
	struct hir_expr *expr)
{
	int cmp;
	bool ok;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_DOT);
	assert(expr->val.dot.obj != NULL);
	assert(expr->val.dot.symbol != NULL);

	/* Special-case .length so arrays, strings, and dicts share noct-length. */
	cmp = strcmp(expr->val.dot.symbol, "length");
	if (cmp == 0) {
		scmback_put("(noct-length ");
		ok = scmback_visit_expr(expr->val.dot.obj);
		if (!ok)
			return false;

		scmback_put(")");
	} else {
		scmback_put("(noct-dot-ref ");
		ok = scmback_visit_expr(expr->val.dot.obj);
		if (!ok)
			return false;

		scmback_put(" \"%s\")", expr->val.dot.symbol);
	}

	/* Succeeded: dot expression emitted. */
	return true;
}

/* Emit a Scheme procedure application for an HIR call expression. */
static bool
scmback_visit_call_expr(
	struct hir_expr *expr)
{
	uint32_t arg_count;
	uint32_t i;
	bool ok;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_CALL);
	assert(expr->val.call.func != NULL);
	assert(expr->val.call.arg_count <= HIR_PARAM_SIZE);

	arg_count = expr->val.call.arg_count;

	/* Emit the opening parenthesis and callee expression. */
	scmback_put("(");
	ok = scmback_visit_expr(expr->val.call.func);
	if (!ok)
		return false;

	/* Emit each call argument separated by spaces. */
	for (i = 0; i < arg_count; i++) {
		scmback_put(" ");
		ok = scmback_visit_expr(expr->val.call.arg[i]);
		if (!ok)
			return false;
	}

	/* Close the procedure call form. */
	scmback_put(")");

	/* Succeeded: call expression emitted. */
	return true;
}

/* Emit a Scheme call for a method-call (thiscall) expression. */
static bool
scmback_visit_thiscall_expr(
	struct hir_expr *expr)
{
	uint32_t arg_count;
	uint32_t i;
	int cmp;
	bool ok;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_THISCALL);
	assert(expr->val.thiscall.func != NULL);
	assert(expr->val.thiscall.arg_count <= HIR_PARAM_SIZE);

	arg_count = expr->val.thiscall.arg_count;

	/* Handle built-in array push() method. */
	cmp = strcmp(expr->val.thiscall.func, "push");
	if (cmp == 0) {
		assert(expr->val.thiscall.arg_count == 1);
		scmback_put("(noct-array-push ");
		ok = scmback_visit_expr(expr->val.thiscall.obj);
		if (!ok)
			return false;

		scmback_put(" ");
		ok = scmback_visit_expr(expr->val.thiscall.arg[0]);
		if (!ok)
			return false;

		scmback_put(")");
		return true;
	}

	/* Handle built-in array pop() method. */
	cmp = strcmp(expr->val.thiscall.func, "pop");
	if (cmp == 0) {
		assert(expr->val.thiscall.arg_count == 0);
		scmback_put("(noct-array-pop ");
		ok = scmback_visit_expr(expr->val.thiscall.obj);
		if (!ok)
			return false;

		scmback_put(")");
		return true;
	}

	/* Handle built-in array resize() method. */
	cmp = strcmp(expr->val.thiscall.func, "resize");
	if (cmp == 0) {
		assert(expr->val.thiscall.arg_count == 1);
		scmback_put("(noct-array-resize ");
		ok = scmback_visit_expr(expr->val.thiscall.obj);
		if (!ok)
			return false;

		scmback_put(" ");
		ok = scmback_visit_expr(expr->val.thiscall.arg[0]);
		if (!ok)
			return false;

		scmback_put(")");
		return true;
	}

	/* Handle built-in string charAt() method. */
	cmp = strcmp(expr->val.thiscall.func, "charAt");
	if (cmp == 0) {
		assert(expr->val.thiscall.arg_count == 1);
		scmback_put("(string (string-ref ");
		ok = scmback_visit_expr(expr->val.thiscall.obj);
		if (!ok)
			return false;

		scmback_put(" ");
		ok = scmback_visit_expr(expr->val.thiscall.arg[0]);
		if (!ok)
			return false;

		scmback_put("))");
		return true;
	}

	/* Emit a generic method dispatch with the receiver passed as the trailing argument. */
	scmback_put("((noct-dot-ref ");
	ok = scmback_visit_expr(expr->val.thiscall.obj);
	if (!ok)
		return false;

	scmback_put(" \"%s\")", expr->val.thiscall.func);

	/* Emit every explicit method argument. */
	for (i = 0; i < arg_count; i++) {
		scmback_put(" ");
		ok = scmback_visit_expr(expr->val.thiscall.arg[i]);
		if (!ok)
			return false;
	}

	/* Append the receiver object as the final `this` parameter. */
	scmback_put(" ");
	ok = scmback_visit_expr(expr->val.thiscall.obj);
	if (!ok)
		return false;

	scmback_put(")");

	/* Succeeded: method call expression emitted. */
	return true;
}

/* Emit a Scheme list literal for a non-empty array expression. */
static bool
scmback_visit_array_expr(
	struct hir_expr *expr)
{
	size_t elem_count;
	size_t i;
	bool ok;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_ARRAY);
	assert(expr->val.array.elem_count > 0);

	/* Emit (list elem0 elem1 ...). */
	elem_count = expr->val.array.elem_count;
	scmback_put("(list");
	for (i = 0; i < elem_count; i++) {
		scmback_put(" ");
		ok = scmback_visit_expr(expr->val.array.elem[i]);
		if (!ok)
			return false;
	}
	scmback_put(")");

	/* Succeeded: array literal emitted. */
	return true;
}

/* Emit a Scheme hash-table constructor for a dictionary expression. */
static bool
scmback_visit_dict_expr(
	struct hir_expr *expr)
{
	size_t kv_count;
	size_t i;
	bool ok;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_DICT);

	/* Emit (noct-dict (cons key val) ...). */
	kv_count = expr->val.dict.kv_count;
	scmback_put("(noct-dict");
	for (i = 0; i < kv_count; i++) {
		scmback_put(" (cons \"%s\" ", expr->val.dict.key[i]);
		ok = scmback_visit_expr(expr->val.dict.value[i]);
		if (!ok)
			return false;

		scmback_put(")");
	}
	scmback_put(")");

	/* Succeeded: dictionary literal emitted. */
	return true;
}

/* Emit a Scheme object instantiation form for a new expression. */
static bool
scmback_visit_new_expr(
	struct hir_expr *expr)
{
	size_t i;
	size_t kv_count;
	bool ok;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_NEW);

	/* Emit the noct-new call with an optional initializer dictionary. */
	scmback_put("(noct-new %s (noct-dict", expr->val.new_.cls);
	if (expr->val.new_.init != NULL) {
		kv_count = expr->val.new_.init->val.dict.kv_count;

		/* Emit each overriding field pair from the initializer literal. */
		for (i = 0; i < kv_count; i++) {
			scmback_put(" (cons \"%s\" ", expr->val.new_.init->val.dict.key[i]);
			ok = scmback_visit_expr(expr->val.new_.init->val.dict.value[i]);
			if (!ok)
				return false;

			scmback_put(")");
		}
	}
	scmback_put("))");

	/* Succeeded: object instantiation emitted. */
	return true;
}

/* Emit a Scheme leaf expression for an HIR term. */
static bool
scmback_visit_term(
	struct hir_term *term)
{
	assert(term != NULL);

	/* Emit the literal or identifier representation for the term kind. */
	switch (term->type) {
	case HIR_TERM_SYMBOL:
		scmback_put(func_name_sanitizer(term->val.symbol));
		break;
	case HIR_TERM_INT:
		scmback_put("%d", term->val.i);
		break;
	case HIR_TERM_FLOAT:
		scmback_put("%f", term->val.f);
		break;
	case HIR_TERM_STRING:
		scmback_put_string_literal(term->val.s);
		break;
	case HIR_TERM_EMPTY_ARRAY:
		scmback_put("(list)");
		break;
	case HIR_TERM_EMPTY_DICT:
		scmback_put("(noct-dict)");
		break;
	default:
		assert(NEVER_COME_HERE);
		break;
	}

	/* Succeeded: term emitted. */
	return true;
}

/* Emit an escaped Guile Scheme string literal. */
static void
scmback_put_string_literal(
	const char *s)
{
	const unsigned char *p;
	char buf[2];

	/* Emit the opening quote, escaped characters, and closing quote. */
	scmback_put("\"");
	for (p = (const unsigned char *)s; *p != '\0'; p++) {
		/* Escape special characters and control bytes for Guile. */
		switch (*p) {
		case '\\':
			scmback_put("\\\\");
			break;
		case '"':
			scmback_put("\\\"");
			break;
		case '\n':
			scmback_put("\\n");
			break;
		case '\r':
			scmback_put("\\r");
			break;
		case '\t':
			scmback_put("\t");
			break;
		default:
			if (*p < 0x20) {
				scmback_put("\\x%02x;", *p);
			} else {
				buf[0] = (char)*p;
				buf[1] = '\0';
				scmback_put("%s", buf);
			}
			break;
		}
	}
	scmback_put("\"");
}

/* Write formatted Scheme output to the active output file. */
static void
scmback_put(
	const char *format,
	...)
{
	va_list ap;

	/* Forward the formatted text to the output stream. */
	va_start(ap, format);
	vfprintf(fp, format, ap);
	va_end(ap);
}

/* Write the current Scheme indentation spaces to the active output file. */
static void
scmback_put_indent(void)
{
	int i;

	/* Emit two spaces per active indentation level. */
	for (i = 0; i < indent; i++)
		fprintf(fp, "  ");
}

/* Format and store a fatal backend error message. */
static void
scmback_fatal(
	const char *msg,
	...)
{
	va_list ap;

	/* Format the error message into the static diagnostic buffer. */
	va_start(ap, msg);
	vsnprintf(scmback_error_message, sizeof(scmback_error_message), msg, ap);
	va_end(ap);
}

/* Report an out-of-memory error to standard output. */
static void
scmback_out_of_memory(void)
{
	/* Print the localized out-of-memory message. */
	printf(N_TR("Out of memory.\n"));
}
