/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * CLI: Main
 */

#include "cli-main.h"

#include <errno.h>
#include <limits.h>

#if defined(NOCT_TARGET_WINDOWS)
#include <windows.h>
#elif defined(NOCT_TARGET_POSIX) || defined(NOCT_TARGET_MACOS)
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#elif defined(NOCT_TARGET_DOS)
#include <dos.h>
#include <sys/stat.h>
#endif

#if defined(NOCT_TARGET_WINDOWS)
#define BUF_SIZE	1024
#endif

#if defined(NOCT_TARGET_DOS) && !defined(_A_SUBDIR)
#define _A_SUBDIR	0x10
#endif

/* i18n.c */
#if defined(NOCT_USE_TRANSLATION)
void noct_init_locale(void);
#endif

#if defined(NOCT_TARGET_WINDOWS)
/*
 * Scratch UTF-16 buffer for Win32 wide file APIs.
 * Overwritten on each win32_utf8_to_utf16() call; single-threaded CLI use only.
 */
static wchar_t wszMessage[BUF_SIZE];

/*
 * Scratch UTF-8 buffer for Win32 directory traversal.
 * Overwritten on each win32_utf16_to_utf8() call; single-threaded CLI use only.
 */
static char szMessage[BUF_SIZE];

static const wchar_t *win32_utf8_to_utf16(const char *utf8_message);
static const char *win32_utf16_to_utf8(const wchar_t *utf16_message);
#endif

/*
 * Dispatches the Noct CLI to REPL, compiler, transpiler, or run mode.
 *
 * Inspects the leading command-line argument and delegates to the matching
 * subcommand handler, defaulting to program execution.
 */
int
main(
	int argc,
	char *argv[])
{
	int match;
	int status;

#if defined(NOCT_USE_TRANSLATION)
	noct_init_locale();
#endif

	/* Enters REPL mode or prints usage when no arguments are given. */
	if (argc <= 1) {
#if defined(NOCT_USE_REPL)
		status = command_repl();
		if (status != 0)
			return status;

		/* Succeeded: the REPL session exited cleanly. */
		return 0;
#else
		show_usage();
		return 1;
#endif
	}

	/* Prints the version string when --version is requested. */
	match = strcmp(argv[1], "--version");
	if (match == 0) {
		wide_printf("Noct " NOCT_VERSION "\n");

		/* Succeeded: printed the CLI version. */
		return 0;
	}

	/* Prints CLI usage information when --help is requested. */
	match = strcmp(argv[1], "--help");
	if (match == 0) {
		show_usage();
		return 1;
	}

#if defined(NOCT_USE_BCBACKEND)
	/* Runs bytecode or standalone application compilation mode. */
	match = strcmp(argv[1], "--compile");
	if (match == 0) {
		status = command_compile(argc, argv);
		if (status != 0)
			return status;

		/* Succeeded: compilation completed. */
		return 0;
	}
#endif

#if defined(NOCT_USE_CBACKEND)
	/* Runs ANSI C transpilation mode. */
	match = strcmp(argv[1], "--ansic");
	if (match == 0) {
		status = command_transpile_c(argc, argv);
		if (status != 0)
			return status;

		/* Succeeded: C transpilation completed. */
		return 0;
	}
#endif

#if defined(NOCT_USE_ELBACKEND)
	/* Runs Emacs Lisp transpilation mode. */
	match = strcmp(argv[1], "--elisp");
	if (match == 0) {
		status = command_transpile_elisp(argc, argv);
		if (status != 0)
			return status;

		/* Succeeded: Emacs Lisp transpilation completed. */
		return 0;
	}
#endif

#if defined(NOCT_USE_SCMBACKEND)
	/* Runs Scheme transpilation mode. */
	match = strcmp(argv[1], "--scheme");
	if (match == 0) {
		status = command_transpile_scheme(argc, argv);
		if (status != 0)
			return status;

		/* Succeeded: Scheme transpilation completed. */
		return 0;
	}
#endif

	/* Runs a Noct source, bytecode, or application program. */
	status = command_run(argc, argv);
	if (status != 0)
		return status;

	/* Succeeded: program execution completed cleanly. */
	return 0;
}

/*
 * Prints the CLI usage banner and supported options.
 */
void
show_usage(
	void)
{
	wide_printf(N_TR("Noct Programming Language\n"));
	wide_printf(N_TR("Version %s\n"), NOCT_VERSION);
	wide_printf("\n");
	wide_printf(N_TR("Usage\n"));
	wide_printf(N_TR("  noct <vm-options> <files>           ... run a program\n"));
#if defined(NOCT_USE_BCBACKEND)
	wide_printf(N_TR("  noct --compile <in-files>           ... convert to bytecode files\n"));
#endif
#if defined(NOCT_USE_CBACKEND)
	wide_printf(N_TR("  noct --ansic <out-file> <in-files>  ... convert to a C source file\n"));
#endif
#if defined(NOCT_USE_ELBACKEND)
	wide_printf(N_TR("  noct --elisp <out-file> <in-files>  ... convert to an Emacs Lisp source file\n"));
#endif
#if defined(NOCT_USE_SCMBACKEND)
	wide_printf(N_TR("  noct --scheme <out-file> <in-files> ... convert to an Scheme source file\n"));
#endif
	wide_printf("\n");
	wide_printf(N_TR("vm-options:\n"));
	wide_printf(N_TR("  -j, -j0              ... eager JIT (default), or interpreter only\n"));
	wide_printf(N_TR("  -O, -O0..-O3, -O9    ... optimization preset\n"));
	wide_printf(N_TR("  --simd-info          ... report successfully vectorized loops\n"));
	wide_printf(N_TR("  --path=DIR1:DIR2     ... append source-module search paths\n"));
	wide_printf(N_TR("  --gpu[=SELECTOR]     ... use GPU acceleration for source execution\n"));
	wide_printf(N_TR("  --gpu-list           ... list suitable GPU device selectors\n"));
	wide_printf(N_TR("  --gc-nursery-size=N  ... first GC space size in bytes\n"));
	wide_printf(N_TR("  --gc-graduate-size=N ... second GC space size in bytes\n"));
	wide_printf(N_TR("  --gc-tenure-size=N   ... final GC space size in bytes\n"));
	wide_printf(N_TR("  --gc-lop-threshold=N ... move objects larger than N-bytes to final GC space\n"));
	wide_printf("\n");
}

/*
 * Parses an optimization-level command-line option.
 *
 * Accepts -O, -O0 through -O3, and -O9, rejecting malformed -O* or
 * --optimize-level* flags.
 */
enum cli_optimize_level_result
parse_optimize_level_option(
	const char *arg,
	int *level,
	bool *lineinfo)
{
	int match;

	assert(arg != NULL);
	assert(level != NULL);
	assert(lineinfo != NULL);

	/* Parses short -O presets. */
	if (arg[0] == '-' && arg[1] == 'O') {
		if (arg[2] == '\0') {
			*level = 1;
			*lineinfo = true;
			return CLI_OPTIMIZE_LEVEL_VALID;
		}
		if (((arg[2] >= '0' && arg[2] <= '3') || arg[2] == '9') && arg[3] == '\0') {
			*level = arg[2] - '0';
			if (arg[2] == '0') {
				*lineinfo = true;
			} else {
				*lineinfo = false;
			}
			return CLI_OPTIMIZE_LEVEL_VALID;
		}
		return CLI_OPTIMIZE_LEVEL_INVALID;
	}

	/* Rejects the unsupported long --optimize-level spelling. */
	match = strncmp(arg, "--optimize-level", 16);
	if (match == 0)
		return CLI_OPTIMIZE_LEVEL_INVALID;

	/* Not an optimization-level option. */
	return CLI_OPTIMIZE_LEVEL_NOT_MATCHED;
}

/*
 * Loads an entire file into a NUL-terminated heap buffer.
 *
 * Sets *data and *size on success; the caller owns *data.
 */
bool
load_file_content(
	const char *fname,
	char **data,
	size_t *size)
{
	FILE *fp;
	size_t read_bytes;

	/* Opens the file in binary mode. */
	fp = fopen(fname, "rb");
	if (fp == NULL) {
		wide_printf(N_TR("Cannot open file %s.\n"), fname);
		return false;
	}

	/* Measures the file size by seeking to the end. */
	fseek(fp, 0, SEEK_END);
	*size = (size_t)ftell(fp);
	fseek(fp, 0, SEEK_SET);

	/* Allocates the output buffer with room for a NUL terminator. */
	*data = malloc(*size + 1);
	if (*data == NULL) {
		wide_printf(N_TR("Out of memory.\n"));
		return false;
	}

	/* Reads the entire file payload into memory. */
	read_bytes = fread(*data, 1, *size, fp);
	if (read_bytes != *size) {
		wide_printf(N_TR("Cannot read file %s.\n"), fname);
		return false;
	}

	/* NUL-terminates the buffer and closes the file stream. */
	(*data)[*size] = '\0';
	fclose(fp);

	/* Succeeded: the caller owns the loaded file buffer. */
	return true;
}

/*
 * Prints formatted UTF-8 text to standard output.
 *
 * Uses WriteConsoleW on Windows so CJK output renders properly.
 */
int
wide_printf(
	const char *format,
	...)
{
	static char buf[4096];
#if defined(_WIN32)
	static wchar_t wbuf[4096];
	DWORD dwWritten;
#endif
	va_list ap;
	int size;

	/* Formats the message into the static UTF-8 buffer. */
	va_start(ap, format);
	size = vsnprintf(buf, sizeof(buf), format, ap);
	va_end(ap);

#if !defined(_WIN32)
	printf("%s", buf);

	/* Succeeded: returns the formatted character count. */
	return size;
#else
	/* Converts UTF-8 to UTF-16 and writes directly to the Windows console. */
	memset(wbuf, 0, sizeof(wbuf));
	MultiByteToWideChar(CP_UTF8, 0, buf, -1, wbuf, sizeof(wbuf) / sizeof(wchar_t));
	WriteConsoleW(GetStdHandle(STD_OUTPUT_HANDLE), wbuf, lstrlenW(wbuf), &dwWritten, NULL);

	/* Succeeded: returns the formatted character count. */
	return size;
#endif
}

#if defined(NOCT_TARGET_POSIX) || defined(NOCT_TARGET_MACOS)

/*
 * Recursively walks a file or directory and invokes add_file_hook on files.
 */
bool
add_file(
	const char *fname,
	bool (*add_file_hook)(const char *))
{
	struct stat st;
	struct dirent **names;
	char next_path[256 + 1];
	int rc;
	int count;
	int i;
	int match;
	bool ok;

	/* Stats the path to distinguish files from directories. */
	rc = stat(fname, &st);
	if (rc != 0) {
		printf(N_TR("Cannot find %s.\n"), fname);
		return false;
	}

	/* Recurses into directory entries or dispatches a regular file. */
	if (S_ISDIR(st.st_mode)) {
		printf(N_TR("Searching directory %s.\n"), fname);

		/* Reads and sorts all directory entries. */
		count = scandir(fname, &names, NULL, alphasort);
		if (count < 0) {
			wide_printf(N_TR("Skipping empty directory %s.\n"), fname);
			return false;
		}

		/* Visits each child entry except "." and "..". */
		for (i = 0; i < count; i++) {
			match = strcmp(names[i]->d_name, ".");
			if (match == 0)
				continue;
			match = strcmp(names[i]->d_name, "..");
			if (match == 0)
				continue;

			snprintf(next_path, sizeof(next_path), "%s/%s", fname, names[i]->d_name);
			ok = add_file(next_path, add_file_hook);
			if (!ok)
				return false;
		}
	} else if (S_ISREG(st.st_mode)) {
		wide_printf(N_TR("Adding file %s.\n"), fname);
		ok = add_file_hook(fname);
		if (!ok)
			return false;
	}

	/* Succeeded: all discovered files were processed. */
	return true;
}

#endif

#if defined(NOCT_TARGET_WINDOWS)

/*
 * Recursively walks a file or directory and invokes add_file_hook on files.
 */
bool
add_file(
	const char *fname,
	bool (*add_file_hook)(const char *))
{
	WIN32_FIND_DATAW wfd;
	HANDLE hFind;
	DWORD dwAttr;
	wchar_t wszFindPath[BUF_SIZE];
	wchar_t wszNextPath[BUF_SIZE];
	int match;
	BOOL has_next;
	bool ok;

	/* Queries Windows file attributes for the UTF-8 path. */
	dwAttr = GetFileAttributesW(win32_utf8_to_utf16(fname));
	if (dwAttr == INVALID_FILE_ATTRIBUTES)
		return false;

	/* Recurses into directory entries or dispatches a regular file. */
	if (dwAttr & FILE_ATTRIBUTE_DIRECTORY) {
		_snwprintf(wszFindPath, BUF_SIZE, L"%s\\*.*", win32_utf8_to_utf16(fname));

		/* Opens the directory search handle. */
		hFind = FindFirstFileW(wszFindPath, &wfd);
		if (hFind == INVALID_HANDLE_VALUE)
			return false;

		/* Visits each child entry except "." and "..". */
		for (;;) {
			match = wcscmp(wfd.cFileName, L".");
			if (match != 0) {
				match = wcscmp(wfd.cFileName, L"..");
				if (match != 0) {
					_snwprintf(wszNextPath, BUF_SIZE, L"%s\\%s", win32_utf8_to_utf16(fname), wfd.cFileName);
					ok = add_file(win32_utf16_to_utf8(wszNextPath), add_file_hook);
					if (!ok)
						return false;
				}
			}

			has_next = FindNextFileW(hFind, &wfd);
			if (!has_next)
				break;
		}
	} else {
		wide_printf(N_TR("Adding file %s.\n"), fname);
		ok = add_file_hook(fname);
		if (!ok)
			return false;
	}

	/* Succeeded: all discovered files were processed. */
	return true;
}

/* Convert a UTF-8 string into the static UTF-16 scratch buffer. */
static const wchar_t *
win32_utf8_to_utf16(
	const char *utf8_message)
{
	assert(utf8_message != NULL);

	MultiByteToWideChar(CP_UTF8, 0, utf8_message, -1, wszMessage, BUF_SIZE - 1);

	/* Succeeded: returns the static UTF-16 buffer. */
	return wszMessage;
}

/* Convert a UTF-16 string into the static UTF-8 scratch buffer. */
static const char *
win32_utf16_to_utf8(
	const wchar_t *utf16_message)
{
	assert(utf16_message != NULL);

	WideCharToMultiByte(CP_UTF8, 0, utf16_message, -1, szMessage, BUF_SIZE - 1, NULL, NULL);

	/* Succeeded: returns the static UTF-8 buffer. */
	return szMessage;
}

#endif

#if defined(NOCT_TARGET_DOS)

/*
 * Recursively walks a file or directory and invokes add_file_hook on files.
 */
bool
add_file(
	const char *fname,
	bool (*add_file_hook)(const char *))
{
	struct stat st;
	struct find_t find;
	char pattern[256 + 1];
	char next_path[256 + 1];
	unsigned rc;
	int stat_rc;
	int match;
	bool ok;

	/* Stats the path to distinguish files from directories. */
	stat_rc = stat(fname, &st);
	if (stat_rc != 0) {
		printf(N_TR("Cannot find %s.\n"), fname);
		return false;
	}

	/* Recurses into directory entries or dispatches a regular file. */
	if (st.st_mode & S_IFDIR) {
		printf(N_TR("Searching directory %s.\n"), fname);

		/* Starts DOS directory enumeration with wildcard pattern. */
		snprintf(pattern, sizeof(pattern), "%s\\*.*", fname);
		rc = _dos_findfirst(pattern, _A_NORMAL | _A_RDONLY | _A_HIDDEN | _A_SYSTEM | _A_SUBDIR | _A_ARCH, &find);
		if (rc != 0) {
			wide_printf(N_TR("Skipping empty directory %s.\n"), fname);
			return false;
		}

		/* Visits each child entry except "." and "..". */
		for (;;) {
			match = strcmp(find.name, ".");
			if (match != 0) {
				match = strcmp(find.name, "..");
				if (match != 0) {
					snprintf(next_path, sizeof(next_path), "%s\\%s", fname, find.name);
					ok = add_file(next_path, add_file_hook);
					if (!ok)
						return false;
				}
			}

			rc = _dos_findnext(&find);
			if (rc != 0)
				break;
		}
	} else if (st.st_mode & S_IFREG) {
		wide_printf(N_TR("Adding file %s.\n"), fname);
		ok = add_file_hook(fname);
		if (!ok)
			return false;
	}

	/* Succeeded: all discovered files were processed. */
	return true;
}

#endif
