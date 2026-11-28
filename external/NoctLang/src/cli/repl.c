/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * Host-independent REPL session engine.
 */

#include "repl.h"

#include <stdlib.h>
#include <string.h>

#define REPL_SOURCE_NAME	"REPL"
#define REPL_FUNC_NAME		"__noct_repl_eval"
#define REPL_MAX_NESTING	256
#define REPL_WORD_SIZE		16

/*
 * Accumulation buffer and VM binding for one interactive REPL session.
 *
 * Lives from noct_repl_create() until noct_repl_destroy() and holds partial
 * multi-line input until delimiters balance and the input is evaluated.
 */
struct noct_repl_session {
	NoctEnv *env;
	char *source;
	size_t capacity;
	size_t length;
};

/*
 * Lexical summary of accumulated REPL source used to classify statements
 * and detect incomplete multi-line blocks or strings.
 */
struct repl_scan {
	char first_word[REPL_WORD_SIZE];
	size_t first_word_length;
	bool saw_token;
	bool saw_open_brace;
	bool in_string;
	bool invalid;
	char stack[REPL_MAX_NESTING];
	size_t depth;
};

static void repl_reset(NoctReplSession *session);
static void repl_scan_source(const char *source, struct repl_scan *scan);
static bool repl_is_ident_start(char c);
static bool repl_is_ident_char(char c);
static bool repl_is_space(char c);
static bool repl_word_is(const struct repl_scan *scan, const char *word);
static bool repl_is_block_statement(const struct repl_scan *scan);
static bool repl_needs_more(const struct repl_scan *scan);
static bool repl_append(NoctReplSession *session, const char *line);
static bool repl_prepare_statement(NoctReplSession *session, const struct repl_scan *scan);
static bool repl_clear_synthetic_function(NoctEnv *env);

/*
 * Creates a REPL session bound to the given Noct environment.
 *
 * Allocates the session struct and an input buffer of max_source_size bytes.
 */
NOCT_DLL
NoctReplSession *
noct_repl_create(
	NoctEnv *env,
	size_t max_source_size)
{
	NoctReplSession *session;

	/* Rejects invalid environment pointers or degenerate buffer sizes. */
	if (env == NULL || max_source_size == 0 || max_source_size == (size_t)-1)
		return NULL;

	/* Allocates the session descriptor. */
	session = noct_malloc(sizeof(*session));
	if (session == NULL) {
		noct_out_of_memory(env);
		return NULL;
	}
	memset(session, 0, sizeof(*session));

	/* Allocates the line accumulation buffer with room for NUL. */
	session->source = noct_malloc(max_source_size + 1);
	if (session->source == NULL) {
		noct_free(session);
		noct_out_of_memory(env);
		return NULL;
	}

	/* Initializes the session state and clears the buffer. */
	session->env = env;
	session->capacity = max_source_size;
	repl_reset(session);

	/* Succeeded: the caller owns the new REPL session. */
	return session;
}

/*
 * Destroys a REPL session and releases its accumulation buffer.
 */
NOCT_DLL
void
noct_repl_destroy(
	NoctReplSession *session)
{
	/* Ignores a NULL session pointer. */
	if (session == NULL)
		return;

	/* Scrubs and frees the source accumulation buffer if allocated. */
	if (session->source != NULL) {
		memset(session->source, 0, session->capacity + 1);
		noct_free(session->source);
	}

	/* Scrubs and frees the session struct itself. */
	memset(session, 0, sizeof(*session));
	noct_free(session);
}

/*
 * Discards any buffered multi-line input and resets the session state.
 */
NOCT_DLL
enum NoctReplResult
noct_repl_cancel(
	NoctReplSession *session)
{
	/* Rejects a NULL session pointer. */
	if (session == NULL)
		return NOCT_REPL_ERROR;

	/* Clears the accumulated source buffer. */
	repl_reset(session);

	/* Succeeded: the session is ready for a fresh line. */
	return NOCT_REPL_READY;
}

/*
 * Submits one input line (or NULL on EOF) to the REPL session.
 *
 * Accumulates incomplete multi-line constructs, wraps statements in a
 * synthetic function when complete, and executes them in the VM.
 */
NOCT_DLL
enum NoctReplResult
noct_repl_submit(
	NoctReplSession *session,
	const char *line)
{
	struct repl_scan scan;
	NoctValue ret;
	bool is_function;
	bool needs_more;
	bool ok;

	/* Rejects a NULL session pointer. */
	if (session == NULL)
		return NOCT_REPL_ERROR;

	/* Resets the buffer and exits when EOF (NULL line) is submitted. */
	if (line == NULL) {
		repl_reset(session);
		return NOCT_REPL_EXIT;
	}

	/* Appends the new line to the accumulated source buffer. */
	ok = repl_append(session, line);
	if (!ok) {
		noct_error(session->env, N_TR("REPL input is too large."));
		repl_reset(session);
		return NOCT_REPL_ERROR;
	}

	/* Scans the accumulated buffer for tokens and delimiter balance. */
	repl_scan_source(session->source, &scan);
	if (scan.invalid) {
		noct_error(session->env, N_TR("REPL input has unmatched delimiters."));
		repl_reset(session);
		return NOCT_REPL_ERROR;
	}
	if (!scan.saw_token) {
		repl_reset(session);
		return NOCT_REPL_READY;
	}

	/* Requests more lines when delimiters or block headers are incomplete. */
	needs_more = repl_needs_more(&scan);
	if (needs_more)
		return NOCT_REPL_NEED_MORE;

	/* Wraps non-function input in a synthetic evaluation function. */
	is_function = repl_word_is(&scan, "func");
	if (!is_function) {
		ok = repl_prepare_statement(session, &scan);
		if (!ok) {
			noct_error(session->env, N_TR("REPL input is too large."));
			repl_reset(session);
			return NOCT_REPL_ERROR;
		}
	}

	/* Compiles and registers the REPL source into the VM. */
	ok = noct_register_source(session->env, REPL_SOURCE_NAME, session->source);
	if (!ok) {
		if (!is_function)
			repl_clear_synthetic_function(session->env);
		repl_reset(session);
		return NOCT_REPL_ERROR;
	}

	/* Invokes the synthetic wrapper for statements and clears it afterward. */
	if (!is_function) {
		memset(&ret, 0, sizeof(ret));
		ok = noct_enter_vm(session->env, REPL_FUNC_NAME, 0, NULL, &ret);
		if (!repl_clear_synthetic_function(session->env))
			ok = false;
	}

	/* Resets the input buffer before reporting the outcome. */
	repl_reset(session);

	/* Reports whether compilation and execution succeeded. */
	if (!ok)
		return NOCT_REPL_ERROR;

	/* Succeeded: the REPL input was compiled and executed. */
	return NOCT_REPL_EXECUTED;
}

/* Clear the accumulated REPL source buffer. */
static void
repl_reset(
	NoctReplSession *session)
{
	session->length = 0;
	session->source[0] = '\0';
}

/* Test whether c can start an identifier. */
static bool
repl_is_ident_start(
	char c)
{
	/* Accepts ASCII letters and underscore. */
	if (c >= 'A' && c <= 'Z')
		return true;
	if (c >= 'a' && c <= 'z')
		return true;
	if (c == '_')
		return true;

	/* Not an identifier-start character. */
	return false;
}

/* Test whether c can appear inside an identifier. */
static bool
repl_is_ident_char(
	char c)
{
	bool is_start;

	/* Accepts identifier-start characters and ASCII digits. */
	is_start = repl_is_ident_start(c);
	if (is_start)
		return true;
	if (c >= '0' && c <= '9')
		return true;

	/* Not an identifier character. */
	return false;
}

/* Test whether c is ASCII whitespace. */
static bool
repl_is_space(
	char c)
{
	/* Accepts standard ASCII whitespace characters. */
	if (c == ' ' || c == '\t')
		return true;
	if (c == '\r' || c == '\n')
		return true;
	if (c == '\f' || c == '\v')
		return true;

	/* Not a whitespace character. */
	return false;
}

/* Scan accumulated source for leading keyword, strings, and delimiter balance. */
static void
repl_scan_source(
	const char *source,
	struct repl_scan *scan)
{
	const char *s;
	char c;
	char expected;
	size_t length;
	bool escaped;
	bool line_comment;
	bool is_ident_start;
	bool is_ident_char;
	bool is_space;

	memset(scan, 0, sizeof(*scan));
	escaped = false;
	line_comment = false;

	/* Scans character by character while tracking comments, strings, and nesting. */
	for (s = source; *s != '\0'; s++) {
		c = *s;

		/* Skips characters until the end of a line comment. */
		if (line_comment) {
			if (c == '\n')
				line_comment = false;
			continue;
		}

		/* Tracks escape sequences and closing quotes inside string literals. */
		if (scan->in_string) {
			if (escaped) {
				escaped = false;
				continue;
			}
			if (c == '\\') {
				escaped = true;
				continue;
			}
			if (c == '"') {
				scan->in_string = false;
				continue;
			}
			if (c == '\n') {
				scan->invalid = true;
				return;
			}
			continue;
		}

		/* Enters line-comment mode on '//'. */
		if (c == '/' && s[1] == '/') {
			line_comment = true;
			s++;
			continue;
		}

		/* Enters string-literal mode on '"'. */
		if (c == '"') {
			scan->in_string = true;
			scan->saw_token = true;
			continue;
		}

		/* Captures the first identifier token to classify func/if/for/while. */
		if (!scan->saw_token) {
			is_ident_start = repl_is_ident_start(c);
			if (is_ident_start) {
				length = 0;
				for (;;) {
					is_ident_char = repl_is_ident_char(s[length]);
					if (!is_ident_char)
						break;
					if (length + 1 < sizeof(scan->first_word))
						scan->first_word[length] = s[length];
					length++;
				}
				scan->first_word_length = length;
				if (length >= sizeof(scan->first_word)) {
					scan->first_word[0] = '\0';
				} else {
					scan->first_word[length] = '\0';
				}
				scan->saw_token = true;
				s += length - 1;
				continue;
			}

			is_space = repl_is_space(c);
			if (!is_space)
				scan->saw_token = true;
		}

		/* Pushes opening delimiters and pops matching closing delimiters. */
		if (c == '(' || c == '[' || c == '{') {
			if (scan->depth >= REPL_MAX_NESTING) {
				scan->invalid = true;
				return;
			}
			scan->stack[scan->depth++] = c;
			if (c == '{')
				scan->saw_open_brace = true;
		} else if (c == ')' || c == ']' || c == '}') {
			if (c == ')')
				expected = '(';
			else if (c == ']')
				expected = '[';
			else
				expected = '{';

			if (scan->depth == 0 || scan->stack[scan->depth - 1] != expected) {
				scan->invalid = true;
				return;
			}
			scan->depth--;
		}
	}

	/* Keeps string mode open if the input ended with a trailing backslash. */
	if (escaped)
		scan->in_string = true;
}

/* Test whether the scanned leading keyword equals word. */
static bool
repl_word_is(
	const struct repl_scan *scan,
	const char *word)
{
	size_t length;
	int match;

	/* Rejects a mismatch in token length before comparing bytes. */
	length = strlen(word);
	if (scan->first_word_length != length)
		return false;

	/* Compares the captured first word against word. */
	match = strcmp(scan->first_word, word);
	if (match != 0)
		return false;

	/* Succeeded: the leading keyword matches word. */
	return true;
}

/* Test whether the leading keyword introduces a block statement. */
static bool
repl_is_block_statement(
	const struct repl_scan *scan)
{
	bool is_word;

	/* Checks for if, for, and while statements. */
	is_word = repl_word_is(scan, "if");
	if (is_word)
		return true;

	is_word = repl_word_is(scan, "for");
	if (is_word)
		return true;

	is_word = repl_word_is(scan, "while");
	if (is_word)
		return true;

	/* Not a block statement keyword. */
	return false;
}

/* Test whether the scanned input is incomplete and needs more lines. */
static bool
repl_needs_more(
	const struct repl_scan *scan)
{
	bool is_func;
	bool is_block;

	/* Requires more input when delimiters or a string literal remain open. */
	if (scan->depth != 0)
		return true;
	if (scan->in_string)
		return true;

	/* Requires more input when a block construct has not opened its brace yet. */
	is_func = repl_word_is(scan, "func");
	is_block = repl_is_block_statement(scan);
	if ((is_func || is_block) && !scan->saw_open_brace)
		return true;

	/* Input is complete and ready for compilation. */
	return false;
}

/* Append one input line to the session buffer, ensuring a trailing newline. */
static bool
repl_append(
	NoctReplSession *session,
	const char *line)
{
	size_t length;
	bool add_newline;

	/* Checks whether a trailing newline must be synthesized. */
	length = strlen(line);
	add_newline = false;
	if (length == 0 || line[length - 1] != '\n')
		add_newline = true;

	/* Rejects lines that would overflow the session buffer capacity. */
	if (length > session->capacity - session->length)
		return false;
	if (add_newline && session->length + length == session->capacity)
		return false;

	/* Copies the line and appends the terminating newline and NUL. */
	memcpy(session->source + session->length, line, length);
	session->length += length;
	if (add_newline)
		session->source[session->length++] = '\n';
	session->source[session->length] = '\0';

	/* Succeeded: the line was appended to the session buffer. */
	return true;
}

/* Wrap a statement or expression in a synthetic function for VM evaluation. */
static bool
repl_prepare_statement(
	NoctReplSession *session,
	const struct repl_scan *scan)
{
	static const char prefix[] = "func __noct_repl_eval() {\n";
	static const char block_suffix[] = "\n}\n";
	static const char statement_suffix[] = ";\n}\n";
	const char *suffix;
	size_t prefix_length;
	size_t suffix_length;
	size_t end;
	bool is_space;
	bool is_block;
	bool has_semicolon;

	/* Finds the last non-whitespace byte to see if a semicolon is present. */
	end = session->length;
	for (;;) {
		if (end == 0)
			break;
		is_space = repl_is_space(session->source[end - 1]);
		if (!is_space)
			break;
		end--;
	}

	has_semicolon = false;
	if (end > 0 && session->source[end - 1] == ';')
		has_semicolon = true;

	/* Chooses a suffix with or without a trailing semicolon. */
	is_block = repl_is_block_statement(scan);
	if (is_block || has_semicolon) {
		suffix = block_suffix;
	} else {
		suffix = statement_suffix;
	}

	/* Verifies that the wrapper prefix and suffix fit in the buffer. */
	prefix_length = sizeof(prefix) - 1;
	suffix_length = strlen(suffix);
	if (prefix_length > session->capacity - session->length)
		return false;
	if (suffix_length > session->capacity - session->length - prefix_length)
		return false;

	/* Shifts the body right and writes the wrapper prefix and suffix. */
	memmove(session->source + prefix_length, session->source, session->length + 1);
	memcpy(session->source, prefix, prefix_length);
	memcpy(session->source + prefix_length + session->length, suffix, suffix_length + 1);
	session->length += prefix_length + suffix_length;

	/* Succeeded: the statement is wrapped in __noct_repl_eval(). */
	return true;
}

/* Overwrite the synthetic evaluation function global with 0 after execution. */
static bool
repl_clear_synthetic_function(
	NoctEnv *env)
{
	NoctValue zero;
	bool ok;

	/* Builds an integer 0 value to replace the synthetic function binding. */
	memset(&zero, 0, sizeof(zero));
	ok = noct_make_int(env, &zero, 0);
	if (!ok)
		return false;

	/* Clears the global symbol so it cannot be invoked again. */
	ok = noct_set_global(env, REPL_FUNC_NAME, &zero);
	if (!ok)
		return false;

	/* Succeeded: the synthetic function binding was cleared. */
	return true;
}
