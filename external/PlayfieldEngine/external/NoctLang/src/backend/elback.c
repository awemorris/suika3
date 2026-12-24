/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * elispback: GNU Emacs Lisp translation backend
 */

#include <noct/noct.h>
#include "ast.h"
#include "hir.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <assert.h>

/* False assertions for unreachable or unimplemented HIR cases. */
#define NEVER_COME_HERE		0
#define NOT_IMPLEMENTED		0

/* Chunk size for disabled in-memory translation buffer. */
#define ALLOC_SIZE		(8192)

/* Maximum number of entries in the namespace mapping table. */
#define ELBACK_NS_MAX		512

/*
 * Output file stream for the active Emacs Lisp translation session.
 * Opened by noct_elback_start() and closed by noct_elback_finalize().
 */
static FILE *fp;

/*
 * Current S-expression indentation depth in two-space levels.
 * Reset to zero in noct_elback_start() and balanced around each form.
 */
static int indent;

#if 0
static char *body;
static size_t body_len;
static size_t body_alloc_size;
#endif

/*
 * Source file name of the function currently being translated.
 * Duplicated per function in elback_translate_func() for error reporting.
 */
static char *elback_file_name;

/*
 * Source line number of the HIR block currently being translated.
 * Updated at entry to elback_visit_block() for error diagnostics.
 */
static int elback_error_line;

/*
 * Formatted error message buffer populated by elback_fatal().
 * Holds the most recent fatal backend diagnostic message.
 */
static char elback_error_message[65536];

/*
 * Namespace map: "Base.member" -> target function name.
 *
 * Loaded from a file given as a "--ns-map=FILE" pseudo-input. A mapped
 * namespace call is emitted as a direct call of the target, which is
 * how Editor.gotoChar() becomes (goto-char ...).
 */
static char *elback_ns_from[ELBACK_NS_MAX];

/*
 * Target Emacs Lisp symbol names corresponding to entries in elback_ns_from.
 * Valid for indices [0, elback_ns_count); populated once by noct_elback_load_ns_map().
 */
static char *elback_ns_to[ELBACK_NS_MAX];

/*
 * Number of active namespace mappings in elback_ns_from and elback_ns_to.
 * Bounded by ELBACK_NS_MAX and incremented only during map loading.
 */
static int elback_ns_count;

static bool elback_translate_func(struct hir_block *func);
static bool is_parameter_name(struct hir_block *func, const char *symbol);
static bool elback_visit_block(struct hir_block *block);
static bool elback_visit_basic_block(struct hir_block *block);
static bool elback_visit_if_block(struct hir_block *block);
static bool elback_visit_for_block(struct hir_block *block);
static bool elback_visit_for_range_block(struct hir_block *block);
static bool elback_visit_for_kv_block(struct hir_block *block);
static bool elback_visit_for_v_block(struct hir_block *block);
static bool elback_visit_while_block(struct hir_block *block);
static bool elback_visit_stmt(struct hir_stmt *stmt);
static bool elback_visit_expr(struct hir_expr *expr);
static bool elback_visit_unary_expr(struct hir_expr *expr);
static bool elback_visit_binary_expr(struct hir_expr *expr);
static bool elback_visit_dot_expr(struct hir_expr *expr);
static bool elback_visit_call_expr(struct hir_expr *expr);
static bool elback_visit_thiscall_expr(struct hir_expr *expr);
static bool elback_visit_array_expr(struct hir_expr *expr);
static bool elback_visit_dict_expr(struct hir_expr *expr);
static bool elback_visit_new_expr(struct hir_expr *expr);
static bool elback_visit_term(struct hir_term *term);
static bool elback_put(const char *format, ...);
static void elback_put_symbol(const char *name);
static const char *elback_ns_lookup(struct hir_expr *callee);
static bool elback_put_indent(void);
static void elback_fatal(const char *msg, ...);
static void elback_out_of_memory(void);

/*
 * Loads a tab-separated namespace mapping table for Emacs Lisp calls.
 */
NOCT_DLL
bool
noct_elback_load_ns_map(
	const char *fname)
{
	FILE *map_fp;
	char line[256];
	char *line_read;
	char *tab;
	char *nl;

	/* Opens the namespace map file for reading. */
	map_fp = fopen(fname, "rb");
	if (map_fp == NULL) {
		elback_fatal(N_TR("Cannot open file %s."), fname);
		return false;
	}

	/* Reads each mapping line until end-of-file or table capacity. */
	line_read = fgets(line, sizeof(line), map_fp);
	while (line_read != NULL) {
		/* Ignores comment lines and blank lines. */
		if (line[0] != '#' && line[0] != '\n') {
			/* Splits the line on the tab separating source and target names. */
			tab = strchr(line, '\t');
			if (tab != NULL) {
				*tab = '\0';
				nl = strchr(tab + 1, '\n');
				if (nl != NULL)
					*nl = '\0';

				/* Stops loading once the fixed namespace table is full. */
				if (elback_ns_count >= ELBACK_NS_MAX)
					break;

				/* Stores the source-to-target mapping pair. */
				elback_ns_from[elback_ns_count] = strdup(line);
				elback_ns_to[elback_ns_count] = strdup(tab + 1);
				elback_ns_count++;
			}
		}

		/* Advances to the next line in the mapping file. */
		line_read = fgets(line, sizeof(line), map_fp);
	}

	/* Closes the mapping file after loading all entries. */
	fclose(map_fp);

	/* Succeeded: the namespace mapping table is loaded. */
	return true;
}

/*
 * Starts an Emacs Lisp translation output session.
 */
NOCT_DLL
bool
noct_elback_start(
	const char *fname)
{
	/* Resets indentation and opens the target Emacs Lisp file. */
	indent = 0;
	fp = fopen(fname, "wb");
	if (fp == NULL) {
		elback_fatal(N_TR("Cannot open file %s."));
		return false;
	}

	/* Succeeded: the output stream is open for translation. */
	return true;

	/* For in-memory translation. */
#if 0
	if (body != NULL) {
		free(body);
		body = NULL;
	}

	body = malloc(ALLOC_SIZE);
	if (body == NULL) {
		elback_out_of_memory();
		return false;
	}
	body_len = 0;
	body_alloc_size = ALLOC_SIZE;

	return true;
#endif
}

/*
 * Translates one source module into Emacs Lisp on the active output stream.
 */
NOCT_DLL
bool
noct_elback_translate(
	const char *fname,
	const char *data)
{
	struct hir_block *hfunc;
	uint32_t func_count;
	uint32_t i;
	uint32_t require_count;
	bool built;
	bool translated;

	/* Parses the source text into an AST. */
	built = ast_build(fname, data);
	if (!built) {
		printf(N_TR("Error: %s:%d: %s\n"),
		       ast_get_file_name(),
		       ast_get_error_line(),
		       ast_get_error_message());
		return false;
	}

	/* Rejects modules that use require since elisp output is single-file. */
	require_count = ast_get_require_count();
	if (require_count != 0) {
		printf("%s", N_TR("Error: require is not supported by the Emacs Lisp transpiler.\n"));
		ast_cleanup();
		return false;
	}

	/* Lowers the AST into HIR functions. */
	built = hir_build();
	if (!built) {
		printf(N_TR("Error: %s:%d: %s\n"),
		       hir_get_file_name(),
		       hir_get_error_line(),
		       hir_get_error_message());
		return false;
	}

	/* Translates each HIR function into an Emacs Lisp defun. */
	func_count = hir_get_function_count();
	for (i = 0; i < func_count; i++) {
		hfunc = hir_get_function(i);

		/* Rejects fast-compiled functions which cannot be emitted as elisp. */
		if (hfunc->val.func.is_fast) {
			printf("%s",
			       N_TR("Error: __fast func is not supported by the Emacs Lisp transpiler.\n"));
			hir_cleanup();
			ast_cleanup();
			return false;
		}

		/* Emits the Emacs Lisp definition for this function. */
		translated = elback_translate_func(hfunc);
		if (!translated)
			return false;
	}

	/* Releases the HIR and AST arenas after translating all functions. */
	hir_cleanup();
	ast_cleanup();

	/* Succeeded: all functions in the module were translated. */
	return true;
}

/*
 * Finalizes the Emacs Lisp translation output session.
 */
NOCT_DLL
bool
noct_elback_finalize(
	void)
{
	/* Refuses finalization when no output stream is open. */
	if (fp == NULL)
		return false;

	/* Closes the output stream and clears the session handle. */
	fclose(fp);
	fp = NULL;

	/* Succeeded: the Emacs Lisp output file is closed. */
	return true;
}

/* Translate a function into an Emacs Lisp defun. */
static bool
elback_translate_func(
	struct hir_block *func)
{
	struct hir_block *cur_block;
	struct hir_local *local;
	uint32_t i;
	bool emitted;
	bool is_param;

	/* Copies the source file name for diagnostic reporting. */
	elback_file_name = strdup(func->val.func.file_name);
	if (elback_file_name == NULL) {
		elback_out_of_memory();
		return false;
	}

	/* Opens the defun header and function name. */
	elback_put("(defun ");
	elback_put_symbol(func->val.func.name);
	elback_put(" (");

	/* Emits the formal parameter list. */
	for (i = 0; i < func->val.func.param_count; i++) {
		emitted = elback_put("%s", func->val.func.param_name[i]);
		if (!emitted)
			return false;

		if (i != func->val.func.param_count - 1) {
			emitted = elback_put(" ");
			if (!emitted)
				return false;
		}
	}

	/* Closes the formal parameter list. */
	emitted = elback_put(")\n");
	if (!emitted)
		return false;

	/* Opens the let-binding list for non-parameter local variables. */
	indent++;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	elback_put("(let (");
	local = func->val.func.local;
	while (local != NULL) {
		is_param = is_parameter_name(func, local->symbol);
		if (!is_param) {
			if (local != func->val.func.local) {
				emitted = elback_put(" ");
				if (!emitted)
					return false;
			}

			elback_put("(%s 0)", local->symbol);
		}

		local = local->next;
	}

	elback_put(")\n");

	/* Opens the catch form used to implement early returns. */
	indent++;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put("(catch \'early-return\n");
	if (!emitted)
		return false;

	/* Translates every reachable HIR block in the function body. */
	indent++;
	cur_block = func->val.func.inner;
	while (cur_block != NULL) {
		/* Emits the Emacs Lisp forms for this block. */
		elback_visit_block(cur_block);

		/* Stops traversal after a terminal block. */
		if (cur_block->stop)
			break;

		/* Advances to the successor block. */
		cur_block = cur_block->succ;
	}

	/* Emits the default fall-through return value and closes the catch form. */
	emitted = elback_put("\n");
	if (!emitted)
		return false;

	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put("0\n");
	if (!emitted)
		return false;

	indent--;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put(")\n");
	if (!emitted)
		return false;

	/* Closes the let-binding form. */
	indent--;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put(")\n");
	if (!emitted)
		return false;

	/* Closes the defun form. */
	indent--;
	elback_put(")\n");

	/* Succeeded: the function was translated to Emacs Lisp. */
	return true;
}

/* Check whether a symbol matches one of the function's formal parameters. */
static bool
is_parameter_name(
	struct hir_block *func,
	const char *symbol)
{
	uint32_t i;
	int matched;

	/* Scans the parameter list for a matching symbol name. */
	for (i = 0; i < func->val.func.param_count; i++) {
		matched = strcmp(func->val.func.param_name[i], symbol);
		if (matched == 0)
			return true;
	}

	/* Succeeded: the symbol is not a formal parameter. */
	return false;
}

/* Dispatch translation of one HIR block by its block kind. */
static bool
elback_visit_block(
	struct hir_block *block)
{
	bool visited;

	assert(block != NULL);

	/* Records the current source line for diagnostics. */
	elback_error_line = block->line;

	/* Visits the block according to its HIR control-flow kind. */
	switch (block->type) {
	case HIR_BLOCK_BASIC:
		visited = elback_visit_basic_block(block);
		if (!visited)
			return false;
		break;
	case HIR_BLOCK_IF:
		visited = elback_visit_if_block(block);
		if (!visited)
			return false;
		break;
	case HIR_BLOCK_FOR:
		visited = elback_visit_for_block(block);
		if (!visited)
			return false;
		break;
	case HIR_BLOCK_WHILE:
		visited = elback_visit_while_block(block);
		if (!visited)
			return false;
		break;
	case HIR_BLOCK_END:
		return true;
	default:
		assert(NEVER_COME_HERE);
		break;
	}

	/* Succeeded: the HIR block was translated. */
	return true;
}

/* Visit all statements in a basic block. */
static bool
elback_visit_basic_block(
	struct hir_block *block)
{
	struct hir_stmt *stmt;
	bool visited;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_BASIC);

	/* Translates each statement in the basic block in order. */
	stmt = block->val.basic.stmt_list;
	while (stmt != NULL) {
		visited = elback_visit_stmt(stmt);
		if (!visited)
			return false;

		stmt = stmt->next;
	}

	/* Succeeded: all statements in the basic block were translated. */
	return true;
}

/* Visit an if/else-if/else block chain. */
static bool
elback_visit_if_block(
	struct hir_block *block)
{
	struct hir_block *b;
	bool emitted;
	bool visited;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_IF);

	/* Emits the if form and its truthiness-wrapped condition. */
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put("(if (noct-truthy ");
	if (!emitted)
		return false;

	visited = elback_visit_expr(block->val.if_.cond);
	if (!visited)
		return false;

	emitted = elback_put(")");
	if (!emitted)
		return false;

	/* Opens the then-branch progn form. */
	emitted = elback_put("\n");
	if (!emitted)
		return false;

	indent++;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put("(progn\n");
	if (!emitted)
		return false;

	/* Translates every block inside the then-branch. */
	indent++;
	b = block->val.if_.inner;
	while (b != NULL) {
		visited = elback_visit_block(b);
		if (!visited)
			return false;

		if (b->stop)
			break;

		b = b->succ;
	}

	/* Closes the then-branch progn form. */
	indent--;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put(")\n");
	if (!emitted)
		return false;

	/* Emits the else or else-if branch when chained. */
	if (block->val.if_.chain_next != NULL) {
		if (block->val.if_.chain_next->val.if_.cond == NULL) {
			/* Opens the terminal else-branch progn form. */
			emitted = elback_put_indent();
			if (!emitted)
				return false;

			emitted = elback_put("(progn\n");
			if (!emitted)
				return false;

			/* Translates every block inside the terminal else-branch. */
			indent++;
			b = block->val.if_.chain_next->val.if_.inner;
			while (b != NULL) {
				visited = elback_visit_block(b);
				if (!visited)
					return false;

				if (b->stop)
					break;

				b = b->succ;
			}

			/* Closes the terminal else-branch progn form. */
			indent--;
			emitted = elback_put_indent();
			if (!emitted)
				return false;

			emitted = elback_put(")\n");
			if (!emitted)
				return false;
		} else {
			/* Recursively emits the chained else-if branch. */
			visited = elback_visit_if_block(block->val.if_.chain_next);
			if (!visited)
				return false;
		}
	}

	/* Closes the outer if form. */
	indent--;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put(")\n");
	if (!emitted)
		return false;

	/* Succeeded: the if block chain was translated. */
	return true;
}

/* Dispatch translation of a for loop by its iteration form. */
static bool
elback_visit_for_block(
	struct hir_block *block)
{
	bool visited;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_FOR);

	/* Selects ranged, key-value, or value-only loop emission. */
	if (block->val.for_.is_ranged) {
		visited = elback_visit_for_range_block(block);
		if (!visited)
			return false;
	} else if (block->val.for_.key_symbol != NULL) {
		visited = elback_visit_for_kv_block(block);
		if (!visited)
			return false;
	} else {
		visited = elback_visit_for_v_block(block);
		if (!visited)
			return false;
	}

	/* Succeeded: the for loop was translated. */
	return true;
}

/* Visit a ranged for loop (e.g., "for (i in 0..10)"). */
static bool
elback_visit_for_range_block(
	struct hir_block *block)
{
	struct hir_block *b;
	bool emitted;
	bool visited;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_FOR);
	assert(block->val.for_.is_ranged);
	assert(block->val.for_.counter_symbol);
	assert(block->val.for_.start);
	assert(block->val.for_.stop);

	/* Binds the loop counter to the evaluated start expression. */
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put("(let ((%s ", block->val.for_.counter_symbol);
	if (!emitted)
		return false;

	visited = elback_visit_expr(block->val.for_.start);
	if (!visited)
		return false;

	emitted = elback_put("))\n");
	if (!emitted)
		return false;

	/* Opens the while loop testing the counter against the stop expression. */
	indent++;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put("(while (< %s ", block->val.for_.counter_symbol);
	if (!emitted)
		return false;

	visited = elback_visit_expr(block->val.for_.stop);
	if (!visited)
		return false;

	emitted = elback_put(")\n");
	if (!emitted)
		return false;

	/* Opens the loop body progn form. */
	indent++;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put("(progn\n");
	if (!emitted)
		return false;

	/* Translates every block inside the ranged loop body. */
	indent++;
	b = block->val.for_.inner;
	while (b != NULL) {
		visited = elback_visit_block(b);
		if (!visited)
			return false;

		if (b->stop)
			break;

		b = b->succ;
	}

	/* Increments the loop counter at the end of each iteration. */
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put("(setq %s (+ 1 %s))\n",
			     block->val.for_.counter_symbol,
			     block->val.for_.counter_symbol);
	if (!emitted)
		return false;

	/* Closes the progn, while, and let forms. */
	indent--;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put(")\n");
	if (!emitted)
		return false;

	indent--;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put(")\n");
	if (!emitted)
		return false;

	indent--;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put(")\n");
	if (!emitted)
		return false;

	/* Succeeded: the ranged for loop was translated. */
	return true;
}

/* Visit a key-value for-each loop. */
static bool
elback_visit_for_kv_block(
	struct hir_block *block)
{
	struct hir_block *b;
	bool emitted;
	bool visited;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_FOR);
	assert(!block->val.for_.is_ranged);
	assert(block->val.for_.key_symbol != NULL);
	assert(block->val.for_.value_symbol != NULL);
	assert(block->val.for_.collection != NULL);

	/* Opens the dolist iteration over key-value cons pairs. */
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put("(dolist (pair ");
	if (!emitted)
		return false;

	visited = elback_visit_expr(block->val.for_.collection);
	if (!visited)
		return false;

	emitted = elback_put("))\n");
	if (!emitted)
		return false;

	/* Binds the key and value variables from each pair. */
	indent++;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put("(let ((%s (car pair))\n", block->val.for_.key_symbol);
	if (!emitted)
		return false;

	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put("      (%s (cdr pair)))\n", block->val.for_.value_symbol);
	if (!emitted)
		return false;

	/* Translates every block inside the key-value loop body. */
	indent++;
	b = block->val.for_.inner;
	while (b != NULL) {
		visited = elback_visit_block(b);
		if (!visited)
			return false;

		if (b->stop)
			break;

		b = b->succ;
	}

	/* Closes the let and dolist forms. */
	indent--;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put(")\n");
	if (!emitted)
		return false;

	indent--;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put(")\n");
	if (!emitted)
		return false;

	/* Succeeded: the key-value for loop was translated. */
	return true;
}

/* Visit a value-only for-each loop. */
static bool
elback_visit_for_v_block(
	struct hir_block *block)
{
	struct hir_block *b;
	bool emitted;
	bool visited;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_FOR);
	assert(!block->val.for_.is_ranged);
	assert(block->val.for_.value_symbol != NULL);
	assert(block->val.for_.collection != NULL);

	/* Opens the dolist iteration binding each element to value_symbol. */
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put("(dolist (%s ", block->val.for_.value_symbol);
	if (!emitted)
		return false;

	visited = elback_visit_expr(block->val.for_.collection);
	if (!visited)
		return false;

	emitted = elback_put(")\n");
	if (!emitted)
		return false;

	/* Opens the loop body progn form. */
	indent++;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put("(progn\n");
	if (!emitted)
		return false;

	/* Translates every block inside the value loop body. */
	indent++;
	b = block->val.for_.inner;
	while (b != NULL) {
		visited = elback_visit_block(b);
		if (!visited)
			return false;

		if (b->stop)
			break;

		b = b->succ;
	}

	/* Closes the progn and dolist forms. */
	emitted = elback_put("\n");
	if (!emitted)
		return false;

	indent--;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put(")\n");
	if (!emitted)
		return false;

	indent--;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put(")\n");
	if (!emitted)
		return false;

	/* Succeeded: the value for loop was translated. */
	return true;
}

/* Visit a while loop block. */
static bool
elback_visit_while_block(
	struct hir_block *block)
{
	struct hir_block *b;
	bool emitted;
	bool visited;

	assert(block != NULL);
	assert(block->type == HIR_BLOCK_WHILE);

	/* Emits the while form and its truthiness-wrapped condition. */
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put("(while (noct-truthy ");
	if (!emitted)
		return false;

	visited = elback_visit_expr(block->val.while_.cond);
	if (!visited)
		return false;

	emitted = elback_put(")");
	if (!emitted)
		return false;

	/* Opens the loop body progn form. */
	indent++;
	emitted = elback_put("\n");
	if (!emitted)
		return false;

	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put("(progn\n");
	if (!emitted)
		return false;

	/* Translates every block inside the while loop body. */
	indent++;
	b = block->val.while_.inner;
	while (b != NULL) {
		visited = elback_visit_block(b);
		if (!visited)
			return false;

		if (b->stop)
			break;

		b = b->succ;
	}

	/* Closes the progn and while forms. */
	indent--;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put(")\n");
	if (!emitted)
		return false;

	indent--;
	emitted = elback_put_indent();
	if (!emitted)
		return false;

	emitted = elback_put(")\n");
	if (!emitted)
		return false;

	/* Succeeded: the while loop was translated. */
	return true;
}

/* Visit one HIR statement (assignment, return, or expression). */
static bool
elback_visit_stmt(
	struct hir_stmt *stmt)
{
	bool emitted;
	bool visited;
	int is_return;

	assert(stmt != NULL);
	assert(stmt->rhs != NULL);

	/* Emits an assignment, return throw, or bare expression statement. */
	if (stmt->lhs != NULL) {
		if (stmt->lhs->type == HIR_EXPR_TERM) {
			assert(stmt->lhs->val.term.term->type == HIR_TERM_SYMBOL);

			emitted = elback_put_indent();
			if (!emitted)
				return false;

			/* Emits $return as a throw to the function's early-return catch. */
			is_return = strcmp(stmt->lhs->val.term.term->val.symbol, "$return");
			if (is_return == 0) {
				emitted = elback_put("(throw \'early-return ");
				if (!emitted)
					return false;

				visited = elback_visit_expr(stmt->rhs);
				if (!visited)
					return false;

				elback_put(")\n");
			} else {
				emitted = elback_put("(setq %s ", stmt->lhs->val.term.term->val.symbol);
				if (!emitted)
					return false;

				visited = elback_visit_expr(stmt->rhs);
				if (!visited)
					return false;

				elback_put(")\n");
			}
		} else if (stmt->lhs->type == HIR_EXPR_SUBSCR) {
			/* Emits an indexed array element assignment. */
			emitted = elback_put_indent();
			if (!emitted)
				return false;

			emitted = elback_put("(noct-array-assign ");
			if (!emitted)
				return false;

			visited = elback_visit_expr(stmt->lhs->val.binary.expr[0]);
			if (!visited)
				return false;

			emitted = elback_put(" ");
			if (!emitted)
				return false;

			visited = elback_visit_expr(stmt->lhs->val.binary.expr[1]);
			if (!visited)
				return false;

			emitted = elback_put(" ");
			if (!emitted)
				return false;

			visited = elback_visit_expr(stmt->rhs);
			if (!visited)
				return false;

			emitted = elback_put(")");
			if (!emitted)
				return false;
		} else if (stmt->lhs->type == HIR_EXPR_DOT) {
			/* Emits a member property assignment. */
			emitted = elback_put_indent();
			if (!emitted)
				return false;

			emitted = elback_put("(noct-dot-assign ");
			if (!emitted)
				return false;

			visited = elback_visit_expr(stmt->lhs->val.dot.obj);
			if (!visited)
				return false;

			emitted = elback_put(" %s ", stmt->lhs->val.dot.symbol);
			if (!emitted)
				return false;

			visited = elback_visit_expr(stmt->rhs);
			if (!visited)
				return false;

			emitted = elback_put(")");
			if (!emitted)
				return false;
		} else {
			elback_fatal(N_TR("LHS is not a symbol or an array element."));
			return false;
		}
	} else {
		/* Emits a standalone expression statement. */
		emitted = elback_put_indent();
		if (!emitted)
			return false;

		visited = elback_visit_expr(stmt->rhs);
		if (!visited)
			return false;
	}

	/* Succeeded: the statement was translated. */
	return true;
}

/* Dispatch translation of an HIR expression node. */
static bool
elback_visit_expr(
	struct hir_expr *expr)
{
	bool emitted;
	bool visited;

	assert(expr != NULL);

	/* Translates the expression according to its HIR operator kind. */
	switch (expr->type) {
	case HIR_EXPR_TERM:
		visited = elback_visit_term(expr->val.term.term);
		if (!visited)
			return false;
		break;
	case HIR_EXPR_PAR:
		assert(NOT_IMPLEMENTED);
		emitted = elback_put("(");
		if (!emitted)
			return false;
		visited = elback_visit_expr(expr->val.unary.expr);
		if (!visited)
			return false;
		emitted = elback_put(")");
		if (!emitted)
			return false;
		break;
	case HIR_EXPR_NEG:
		visited = elback_visit_unary_expr(expr);
		if (!visited)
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
	case HIR_EXPR_SUBSCR:
		visited = elback_visit_binary_expr(expr);
		if (!visited)
			return false;
		break;
	case HIR_EXPR_DOT:
		visited = elback_visit_dot_expr(expr);
		if (!visited)
			return false;
		break;
	case HIR_EXPR_CALL:
		visited = elback_visit_call_expr(expr);
		if (!visited)
			return false;
		break;
	case HIR_EXPR_THISCALL:
		visited = elback_visit_thiscall_expr(expr);
		if (!visited)
			return false;
		break;
	case HIR_EXPR_ARRAY:
		visited = elback_visit_array_expr(expr);
		if (!visited)
			return false;
		break;
	case HIR_EXPR_DICT:
		visited = elback_visit_dict_expr(expr);
		if (!visited)
			return false;
		break;
	case HIR_EXPR_NEW:
		visited = elback_visit_new_expr(expr);
		if (!visited)
			return false;
		break;
	default:
		assert(NEVER_COME_HERE);
		abort();
		break;
	}

	/* Succeeded: the expression was translated. */
	return true;
}

/* Visit a unary expression. */
static bool
elback_visit_unary_expr(
	struct hir_expr *expr)
{
	bool emitted;
	bool visited;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_NEG);

	/* Emits the unary negation operator and operand. */
	switch (expr->type) {
	case HIR_EXPR_NEG:
		emitted = elback_put("(- ");
		if (!emitted)
			return false;
		visited = elback_visit_expr(expr->val.unary.expr);
		if (!visited)
			return false;
		emitted = elback_put(")");
		if (!emitted)
			return false;
		break;
	default:
		assert(NEVER_COME_HERE);
		break;
	}

	/* Succeeded: the unary expression was translated. */
	return true;
}

/* Visit a binary expression. */
static bool
elback_visit_binary_expr(
	struct hir_expr *expr)
{
	bool emitted;
	bool visited;

	assert(expr != NULL);

	/*
	 * Comparisons, +, and the logical operators go through noct-*
	 * runtime functions: they must return Noct's 1/0 (not t/nil),
	 * handle strings, and keep + as concatenation.
	 */
	switch (expr->type) {
	case HIR_EXPR_LT:
		emitted = elback_put("(noct-lt ");
		if (!emitted)
			return false;
		break;
	case HIR_EXPR_LTE:
		emitted = elback_put("(noct-lte ");
		if (!emitted)
			return false;
		break;
	case HIR_EXPR_EQ:
		emitted = elback_put("(noct-eq ");
		if (!emitted)
			return false;
		break;
	case HIR_EXPR_NEQ:
		emitted = elback_put("(noct-neq ");
		if (!emitted)
			return false;
		break;
	case HIR_EXPR_GTE:
		emitted = elback_put("(noct-gte ");
		if (!emitted)
			return false;
		break;
	case HIR_EXPR_GT:
		emitted = elback_put("(noct-gt ");
		if (!emitted)
			return false;
		break;
	case HIR_EXPR_PLUS:
		emitted = elback_put("(noct-add ");
		if (!emitted)
			return false;
		break;
	case HIR_EXPR_MINUS:
		emitted = elback_put("(- ");
		if (!emitted)
			return false;
		break;
	case HIR_EXPR_MUL:
		emitted = elback_put("(* ");
		if (!emitted)
			return false;
		break;
	case HIR_EXPR_DIV:
		emitted = elback_put("(/ ");
		if (!emitted)
			return false;
		break;
	case HIR_EXPR_MOD:
		emitted = elback_put("(%% ");
		if (!emitted)
			return false;
		break;
	case HIR_EXPR_AND:
		emitted = elback_put("(logand ");
		if (!emitted)
			return false;
		break;
	case HIR_EXPR_OR:
		emitted = elback_put("(logior ");
		if (!emitted)
			return false;
		break;
	case HIR_EXPR_LAND:
		emitted = elback_put("(noct-and ");
		if (!emitted)
			return false;
		break;
	case HIR_EXPR_LOR:
		emitted = elback_put("(noct-or ");
		if (!emitted)
			return false;
		break;
	case HIR_EXPR_SUBSCR:
		emitted = elback_put("(noct-array ");
		if (!emitted)
			return false;
		break;
	default:
		assert(NEVER_COME_HERE);
		break;
	}

	/* Emits the left and right operand expressions separated by a space. */
	visited = elback_visit_expr(expr->val.binary.expr[0]);
	if (!visited)
		return false;

	emitted = elback_put(" ");
	if (!emitted)
		return false;

	visited = elback_visit_expr(expr->val.binary.expr[1]);
	if (!visited)
		return false;

	/* Closes the binary S-expression. */
	emitted = elback_put(")");
	if (!emitted)
		return false;

	/* Succeeded: the binary expression was translated. */
	return true;
}

/* Visit a dot member-access expression. */
static bool
elback_visit_dot_expr(
	struct hir_expr *expr)
{
	bool emitted;
	bool visited;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_DOT);
	assert(expr->val.dot.obj != NULL);
	assert(expr->val.dot.symbol != NULL);

	/* Emits a runtime member lookup form for the target object and field. */
	emitted = elback_put("(noct-dot ");
	if (!emitted)
		return false;

	visited = elback_visit_expr(expr->val.dot.obj);
	if (!visited)
		return false;

	emitted = elback_put(" %s)", expr->val.dot.symbol);
	if (!emitted)
		return false;

	/* Succeeded: the dot expression was translated. */
	return true;
}

/* Visit a function call expression. */
static bool
elback_visit_call_expr(
	struct hir_expr *expr)
{
	const char *mapped;
	uint32_t arg_count;
	uint32_t i;
	bool emitted;
	bool visited;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_CALL);
	assert(expr->val.call.func != NULL);
	assert(expr->val.call.arg_count <= HIR_PARAM_SIZE);

	/* Captures the argument count for the trailing argument loop. */
	arg_count = expr->val.call.arg_count;

	/*
	 * Calling through a namespace dictionary: a mapped name becomes
	 * a direct call, anything else goes through funcall, because
	 * Emacs Lisp separates the function and value namespaces.
	 */
	mapped = elback_ns_lookup(expr->val.call.func);
	if (mapped != NULL) {
		emitted = elback_put("(%s", mapped);
		if (!emitted)
			return false;
	} else if (expr->val.call.func->type == HIR_EXPR_TERM &&
		   expr->val.call.func->val.term.term->type == HIR_TERM_SYMBOL) {
		/* Emits a plain named call as a direct defun invocation. */
		emitted = elback_put("(");
		if (!emitted)
			return false;

		elback_put_symbol(expr->val.call.func->val.term.term->val.symbol);
	} else {
		/* Emits an indirect call through funcall. */
		emitted = elback_put("(funcall ");
		if (!emitted)
			return false;

		visited = elback_visit_expr(expr->val.call.func);
		if (!visited)
			return false;
	}

	/* Emits each call argument separated by spaces. */
	for (i = 0; i < arg_count; i++) {
		emitted = elback_put(" ");
		if (!emitted)
			return false;

		visited = elback_visit_expr(expr->val.call.arg[i]);
		if (!visited)
			return false;
	}

	/* Closes the call S-expression. */
	emitted = elback_put(")");
	if (!emitted)
		return false;

	/* Succeeded: the call expression was translated. */
	return true;
}

/* Visit a method call expression. */
static bool
elback_visit_thiscall_expr(
	struct hir_expr *expr)
{
	uint32_t arg_count;
	uint32_t i;
	bool emitted;
	bool visited;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_THISCALL);
	assert(expr->val.thiscall.func != NULL);
	assert(expr->val.thiscall.arg_count <= HIR_PARAM_SIZE);

	/* Captures the explicit method argument count. */
	arg_count = expr->val.thiscall.arg_count;

	/* Emits "(funcall (noct-dot obj func) obj ...)" for dynamic method dispatch. */
	emitted = elback_put("(funcall (noct-dot ");
	if (!emitted)
		return false;

	visited = elback_visit_expr(expr->val.thiscall.obj);
	if (!visited)
		return false;

	emitted = elback_put(" %s)", expr->val.thiscall.func);
	if (!emitted)
		return false;

	/* Emits each method argument separated by spaces. */
	for (i = 0; i < arg_count; i++) {
		emitted = elback_put(" ");
		if (!emitted)
			return false;

		visited = elback_visit_expr(expr->val.thiscall.arg[i]);
		if (!visited)
			return false;
	}

	/* Closes the funcall S-expression. */
	emitted = elback_put(")");
	if (!emitted)
		return false;

	/* Succeeded: the method call expression was translated. */
	return true;
}

/* Visit an array literal expression (e.g., "[1 2 3]"). */
static bool
elback_visit_array_expr(
	struct hir_expr *expr)
{
	size_t elem_count;
	size_t i;
	bool emitted;
	bool visited;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_ARRAY);
	assert(expr->val.array.elem_count > 0);

	/* Captures the element count and opens a fresh list form so elements evaluate. */
	elem_count = expr->val.array.elem_count;
	emitted = elback_put("(list ");
	if (!emitted)
		return false;

	/* Emits each evaluated array element separated by spaces. */
	for (i = 0; i < elem_count; i++) {
		visited = elback_visit_expr(expr->val.array.elem[i]);
		if (!visited)
			return false;

		if (i != elem_count - 1) {
			emitted = elback_put(" ");
			if (!emitted)
				return false;
		}
	}

	/* Closes the list form. */
	emitted = elback_put(")");
	if (!emitted)
		return false;

	/* Succeeded: the array literal was translated. */
	return true;
}

/* Visit a dictionary literal expression (e.g., "{key: value}"). */
static bool
elback_visit_dict_expr(
	struct hir_expr *expr)
{
	size_t kv_count;
	size_t i;
	bool emitted;
	bool visited;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_DICT);
	assert(expr->val.dict.kv_count > 0);

	/* Captures the entry count. */
	kv_count = expr->val.dict.kv_count;

	/*
	 * A quoted alist literal would be constant data; dictionaries
	 * are mutable, so build fresh conses every time.
	 */
	emitted = elback_put("(list");
	if (!emitted)
		return false;

	/* Emits one cons pair per dictionary entry. */
	for (i = 0; i < kv_count; i++) {
		emitted = elback_put(" (cons \'%s ", expr->val.dict.key[i]);
		if (!emitted)
			return false;

		visited = elback_visit_expr(expr->val.dict.value[i]);
		if (!visited)
			return false;

		emitted = elback_put(")");
		if (!emitted)
			return false;
	}

	/* Closes the list form. */
	emitted = elback_put(")");
	if (!emitted)
		return false;

	/* Succeeded: the dictionary literal was translated. */
	return true;
}

/* Visit a class instantiation expression. */
static bool
elback_visit_new_expr(
	struct hir_expr *expr)
{
	size_t i;
	size_t kv_count;
	bool emitted;
	bool visited;

	assert(expr != NULL);
	assert(expr->type == HIR_EXPR_NEW);

	/* Emits the runtime constructor call and opens the initializer alist. */
	emitted = elback_put("(noct-new %s \'(", expr->val.new_.cls);
	if (!emitted)
		return false;

	/* Emits each field initializer pair when an initializer dictionary is present. */
	if (expr->val.new_.init != NULL) {
		kv_count = expr->val.new_.init->val.dict.kv_count;
		for (i = 0; i < kv_count; i++) {
			emitted = elback_put("(%s . ", expr->val.new_.init->val.dict.key[i]);
			if (!emitted)
				return false;

			visited = elback_visit_expr(expr->val.new_.init->val.dict.value[i]);
			if (!visited)
				return false;

			emitted = elback_put(")");
			if (!emitted)
				return false;

			if (i != kv_count - 1) {
				emitted = elback_put(" ");
				if (!emitted)
					return false;
			}
		}
	}

	/* Closes the initializer alist. */
	emitted = elback_put(")");
	if (!emitted)
		return false;

	/* Succeeded: the instantiation expression was translated. */
	return true;
}

/* Visit an atomic HIR term. */
static bool
elback_visit_term(
	struct hir_term *term)
{
	const char *sp;
	bool emitted;

	assert(term != NULL);

	/* Emits the Lisp literal or symbol corresponding to the term kind. */
	switch (term->type) {
	case HIR_TERM_SYMBOL:
		elback_put_symbol(term->val.symbol);
		break;
	case HIR_TERM_INT:
		emitted = elback_put("%d", term->val.i);
		if (!emitted)
			return false;
		break;
	case HIR_TERM_FLOAT:
		emitted = elback_put("%f", term->val.f);
		if (!emitted)
			return false;
		break;
	case HIR_TERM_STRING:
		/*
		 * Emacs Lisp reads backslash escapes inside string
		 * literals, so backslashes and quotes must be escaped
		 * or patterns like \( would turn into a bare paren.
		 */
		sp = term->val.s;
		elback_put("\"");
		while (*sp != '\0') {
			if (*sp == '\\' || *sp == '\"')
				elback_put("\\%c", *sp);
			else
				elback_put("%c", *sp);
			sp++;
		}
		elback_put("\"");
		break;
	case HIR_TERM_EMPTY_ARRAY:
		emitted = elback_put("'()");
		if (!emitted)
			return false;
		break;
	case HIR_TERM_EMPTY_DICT:
		emitted = elback_put("'()");
		if (!emitted)
			return false;
		break;
	default:
		assert(NEVER_COME_HERE);
		break;
	}

	/* Succeeded: the term was translated. */
	return true;
}

/* Write formatted text to the active Emacs Lisp output stream. */
static bool
elback_put(
	const char *format,
	...)
{
	va_list ap;

	/* Formats and writes the text to the output stream. */
	va_start(ap, format);
	vfprintf(fp, format, ap);
	va_end(ap);

	/* Succeeded: the formatted text was written. */
	return true;

#if 0
	char buf[8192];
	va_list ap;
	size_t add_len, rem_len;

	va_start(ap, format);
	vsnprintf(buf, sizeof(buf), format, ap);
	va_end(ap);

	add_len = strlen(buf);
	rem_len = body_alloc_size - body_len - 1;
	if (add_len > rem_len) {
		body = realloc(buf, body_alloc_size + ALLOC_SIZE);
		if (body == NULL) {
			elback_out_of_memory();
			return false;
		}
		body_alloc_size += ALLOC_SIZE;
	}

	strcat(body, buf);
	body_len += add_len;

	return true;
#endif
}

/* Print a symbol, sanitizing generated anonymous function names. */
static void
elback_put_symbol(
	const char *name)
{
	char c;

	/* Emits ordinary symbols unchanged. */
	if (name[0] != '$') {
		elback_put("%s", name);
		return;
	}

	/*
	 * Anonymous functions are named "$anon.<path>.<n>" internally; the
	 * path makes the output machine-dependent and the characters are
	 * awkward in a defun name, so they become "noct--anon-..." forms.
	 */
	elback_put("noct--");
	name++;
	while (*name != '\0') {
		c = *name;
		if ((c >= 'a' && c <= 'z') ||
		    (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9')) {
			elback_put("%c", c);
		} else {
			elback_put("-");
		}

		name++;
	}
}

/* Look up a "Base.member" callee in the loaded namespace map. */
static const char *
elback_ns_lookup(
	struct hir_expr *callee)
{
	char key[128];
	struct hir_expr *obj;
	int i;
	int matched;

	/* Rejects callees that are not simple "Symbol.member" dot expressions. */
	if (callee->type != HIR_EXPR_DOT)
		return NULL;

	obj = callee->val.dot.obj;
	if (obj->type != HIR_EXPR_TERM)
		return NULL;
	if (obj->val.term.term->type != HIR_TERM_SYMBOL)
		return NULL;

	/* Formats the "Base.member" lookup key and scans the loaded table. */
	snprintf(key, sizeof(key), "%s.%s", obj->val.term.term->val.symbol, callee->val.dot.symbol);
	for (i = 0; i < elback_ns_count; i++) {
		matched = strcmp(elback_ns_from[i], key);
		if (matched == 0)
			return elback_ns_to[i];
	}

	/* No matching namespace mapping was found. */
	return NULL;
}

/* Emit two-space indentation for the current S-expression nesting depth. */
static bool
elback_put_indent(
	void)
{
	int i;

	/* Writes two spaces for each active indentation level. */
	for (i = 0; i < indent; i++)
		fprintf(fp, "  ");

	/* Succeeded: the indentation prefix was written. */
	return true;
}

/* Format and store a fatal backend error message. */
static void
elback_fatal(
	const char *msg,
	...)
{
	va_list ap;

	/* Formats the diagnostic into the static error message buffer. */
	va_start(ap, msg);
	vsnprintf(elback_error_message,
		  sizeof(elback_error_message),
		  msg,
		  ap);
	va_end(ap);
}

/* Report an out-of-memory condition to standard output. */
static void
elback_out_of_memory(
	void)
{
	/* Prints the translated out-of-memory diagnostic. */
	printf(N_TR("Out of memory.\n"));
}
