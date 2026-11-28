/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * CLI: REPL Mode
 */

#include <noct/noct.h>
#include "cli-main.h"
#include "repl.h"

#include <errno.h>
#include <signal.h>

#define REPL_SOURCE_SIZE	32768
#define REPL_LINE_SIZE		(REPL_SOURCE_SIZE + 2)

/*
 * Classification of one line read attempt from standard input.
 */
enum repl_read_result {
	REPL_READ_LINE,
	REPL_READ_EOF,
	REPL_READ_INTERRUPT,
	REPL_READ_TOO_LONG,
};

/*
 * Set to 1 by the SIGINT handler when the user interrupts the REPL prompt.
 * Cleared when the handler is installed or restored.
 */
static volatile sig_atomic_t repl_interrupted;

/*
 * Previous SIGINT disposition saved when installing the REPL handler so
 * it can be restored when the REPL exits.
 */
#if defined(NOCT_TARGET_POSIX)
static struct sigaction repl_old_action;
#else
static void (*repl_old_handler)(int);
#endif

/*
 * True while the REPL SIGINT handler is installed and needs restoration
 * on cleanup.
 */
static bool repl_handler_installed;

static bool run_repl(void);
static bool register_repl_libraries(NoctEnv *env);
static void print_repl_error(NoctEnv *env);
static enum repl_read_result read_repl_line(char *line, size_t size);
static bool install_repl_interrupt_handler(void);
static void restore_repl_interrupt_handler(void);
static void repl_interrupt_handler(int signal_number);

/*
 * Runs the interactive REPL mode.
 *
 * Returns 0 on normal exit and 1 if initialization or VM teardown failed.
 */
int
command_repl(
	void)
{
	bool ok;

	/* Executes the interactive REPL session. */
	ok = run_repl();
	if (!ok)
		return 1;

	/* Succeeded: the REPL session exited cleanly. */
	return 0;
}

/* Initialize the VM and run the interactive REPL loop until exit. */
static bool
run_repl(
	void)
{
	NoctVM *vm;
	NoctEnv *env;
	NoctReplSession *session;
	char line[REPL_LINE_SIZE];
	enum repl_read_result read_result;
	enum NoctReplResult result;
	bool continuation;
	bool success;
	bool ok;

	vm = NULL;
	env = NULL;
	session = NULL;
	continuation = false;
	success = false;

	/* Displays the interactive REPL banner. */
	wide_printf(N_TR("Noct Programming Language\n"));
	wide_printf(N_TR("Entering REPL mode.\n"));
#if defined(NOCT_USE_JIT) &&                                                   \
    (defined(NOCT_ARCH_X86) || defined(NOCT_ARCH_X86_64) ||                    \
     defined(NOCT_ARCH_ARM32) || defined(NOCT_ARCH_ARM64) ||                   \
     defined(NOCT_ARCH_MIPS32) || defined(NOCT_ARCH_MIPS64) ||                 \
     defined(NOCT_ARCH_PPC32) || defined(NOCT_ARCH_PPC64) ||                   \
     defined(NOCT_ARCH_RISCV32) || defined(NOCT_ARCH_RISCV64))
	wide_printf(N_TR("JIT compilation is enabled. Starting the fast VM...\n"));
#endif
	wide_printf("\n");

	/* Creates the VM instance for interactive evaluation. */
	ok = noct_create_vm(&vm, &env, NULL);
	if (!ok) {
		wide_printf(N_TR("Out of memory.\n"));
		goto cleanup;
	}

	/* Registers standard and CLI native libraries in the REPL VM. */
	ok = register_repl_libraries(env);
	if (!ok) {
		wide_printf(N_TR("Out of memory.\n"));
		goto cleanup;
	}

	/* Creates the host-independent REPL accumulation session. */
	session = noct_repl_create(env, REPL_SOURCE_SIZE);
	if (session == NULL) {
		wide_printf(N_TR("Out of memory.\n"));
		goto cleanup;
	}

	/* Installs the SIGINT handler to abort cleanly on Ctrl-C. */
	ok = install_repl_interrupt_handler();
	if (!ok) {
		wide_printf(N_TR("Cannot install the REPL interrupt handler.\n"));
		goto cleanup;
	}

	/* Prompts, reads, and evaluates lines until EOF, interrupt, or exit. */
	for (;;) {
		/* Exits immediately if SIGINT arrived before the prompt. */
		if (repl_interrupted) {
			wide_printf("\n");
			noct_repl_submit(session, NULL);
			break;
		}

		/* Prints the primary or continuation prompt and reads one line. */
		if (continuation)
			wide_printf(". ");
		else
			wide_printf("> ");
		fflush(stdout);
		read_result = read_repl_line(line, sizeof(line));

		/* Handles interrupt, EOF, or oversized input lines. */
		if (read_result == REPL_READ_INTERRUPT) {
			wide_printf("\n");
			noct_repl_submit(session, NULL);
			break;
		}
		if (read_result == REPL_READ_EOF) {
			noct_repl_submit(session, NULL);
			break;
		}
		if (read_result == REPL_READ_TOO_LONG) {
			wide_printf(N_TR("Input line is too long.\n"));
			noct_repl_cancel(session);
			continuation = false;
			continue;
		}

		/* Submits the line to the REPL session and updates prompt state. */
		result = noct_repl_submit(session, line);
		switch (result) {
		case NOCT_REPL_READY:
		case NOCT_REPL_EXECUTED:
			continuation = false;
			break;
		case NOCT_REPL_NEED_MORE:
			continuation = true;
			break;
		case NOCT_REPL_ERROR:
			print_repl_error(env);
			continuation = false;
			break;
		case NOCT_REPL_EXIT:
			goto done;
		default:
			wide_printf(N_TR("Invalid REPL state.\n"));
			goto cleanup;
		}
	}

done:
	success = true;

cleanup:
	restore_repl_interrupt_handler();
	noct_repl_destroy(session);
	if (vm != NULL) {
		ok = noct_destroy_vm(vm);
		if (!ok)
			success = false;
	}

	/* Reports whether the REPL session completed without fatal error. */
	if (!success)
		return false;

	/* Succeeded: the REPL session finished cleanly. */
	return true;
}

/* Register all standard and CLI native APIs into the REPL environment. */
static bool
register_repl_libraries(
	NoctEnv *env)
{
	bool ok;

	/* Registers the core system API. */
	ok = noct_register_api_system(env);
	if (!ok)
		return false;

	/* Registers the console API. */
	ok = noct_register_api_console(env);
	if (!ok)
		return false;

	/* Registers the file I/O API. */
	ok = noct_register_api_file(env);
	if (!ok)
		return false;

	/* Registers the regular expression API. */
	ok = noct_register_api_regex(env);
	if (!ok)
		return false;

#if defined(NOCT_USE_MULTITHREAD)
	/* Registers the multithreading API. */
	ok = noct_register_api_thread(env);
	if (!ok)
		return false;
#endif

#if defined(NOCT_USE_HTTPSERVER)
	/* Registers the HTTP server API. */
	ok = noct_register_api_httpserver(env);
	if (!ok)
		return false;
#endif

#if defined(NOCT_USE_TERM)
	/* Registers the terminal API. */
	ok = noct_register_api_term(env);
	if (!ok) {
		wide_printf(N_TR("Out of memory.\n"));
		return false;
	}
#endif

#if defined(NOCT_USE_BEUI)
	/* Registers the BEUI API. */
	ok = noct_register_api_beui(env);
	if (!ok) {
		wide_printf(N_TR("Out of memory.\n"));
		return false;
	}
#endif

	/* Registers CLI-specific native functions such as print(). */
	ok = register_cli_cfunc(env);
	if (!ok)
		return false;

	/* Succeeded: all REPL libraries are registered. */
	return true;
}

/* Print the current Noct error location and message to the console. */
static void
print_repl_error(
	NoctEnv *env)
{
	const char *file;
	const char *message;
	int line;

	/* Queries the error file, line number, and message from env. */
	file = NULL;
	message = NULL;
	line = 0;
	noct_get_error_file(env, &file);
	noct_get_error_line(env, &line);
	noct_get_error_message(env, &message);

	/* Substitutes a fallback message if none was recorded. */
	if (message == NULL || message[0] == '\0')
		message = N_TR("Unknown error.");

	/* Prints the error with source location when available. */
	if (file != NULL && file[0] != '\0') {
		wide_printf(N_TR("%s:%d: Error: %s\n"), file, line, message);
	} else {
		wide_printf(N_TR("Error: %s\n"), message);
	}
}

/* Read one input line from stdin and classify truncation, EOF, or interrupt. */
static enum repl_read_result
read_repl_line(
	char *line,
	size_t size)
{
	char *read_ptr;
	char *newline;
	int is_eof;
	int c;

	/* Reads up to size - 1 bytes from standard input. */
	errno = 0;
	read_ptr = fgets(line, (int)size, stdin);
	if (read_ptr != NULL) {
		/* Returns the line if a newline or EOF was reached within size. */
		newline = strchr(line, '\n');
		is_eof = feof(stdin);
		if (newline != NULL || is_eof != 0)
			return REPL_READ_LINE;

		/* Discards the rest rather than executing a partial source line. */
		do {
			c = fgetc(stdin);
		} while (c != '\n' && c != EOF && !repl_interrupted);

		/* Reports an interrupt if SIGINT fired while draining. */
		if (repl_interrupted || errno == EINTR) {
			clearerr(stdin);
			return REPL_READ_INTERRUPT;
		}

		/* Reports that the line exceeded the REPL input buffer. */
		return REPL_READ_TOO_LONG;
	}

	/* Reports an interrupt when fgets() was aborted by SIGINT. */
	if (repl_interrupted || errno == EINTR) {
		clearerr(stdin);
		return REPL_READ_INTERRUPT;
	}

	/* Succeeded in detecting end-of-file on standard input. */
	return REPL_READ_EOF;
}

/* Install the SIGINT handler used to interrupt the REPL prompt. */
static bool
install_repl_interrupt_handler(
	void)
{
#if defined(NOCT_TARGET_POSIX) || defined(NOCT_TARGET_MACOS)
	struct sigaction action;
	int rc;
#endif

	repl_interrupted = 0;

#if defined(NOCT_TARGET_POSIX) || defined(NOCT_TARGET_MACOS)
	/* Installs the POSIX sigaction handler without SA_RESTART. */
	memset(&action, 0, sizeof(action));
	action.sa_handler = repl_interrupt_handler;
	sigemptyset(&action.sa_mask);
	rc = sigaction(SIGINT, &action, &repl_old_action);
	if (rc != 0)
		return false;
#else
	/* Installs the C standard signal handler. */
	repl_old_handler = signal(SIGINT, repl_interrupt_handler);
	if (repl_old_handler == SIG_ERR)
		return false;
#endif

	repl_handler_installed = true;

	/* Succeeded: the REPL interrupt handler is active. */
	return true;
}

/* Restore the previous SIGINT handler if one was installed. */
static void
restore_repl_interrupt_handler(
	void)
{
	/* Nothing to restore if installation did not succeed. */
	if (!repl_handler_installed)
		return;

#if defined(NOCT_TARGET_POSIX) || defined(NOCT_TARGET_MACOS)
	sigaction(SIGINT, &repl_old_action, NULL);
#else
	signal(SIGINT, repl_old_handler);
#endif
	repl_handler_installed = false;
	repl_interrupted = 0;
}

/* Record that SIGINT was delivered to the REPL process. */
static void
repl_interrupt_handler(
	int signal_number)
{
	UNUSED_PARAMETER(signal_number);

	repl_interrupted = 1;
}
