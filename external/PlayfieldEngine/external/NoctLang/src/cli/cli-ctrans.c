/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * CLI: C Translation Mode
 */

#include "cli-main.h"
#include "../backend/backend.h"

/* Bytecode file magic header. */
#define BYTECODE_HEADER		"Noct Bytecode"

/* i18n.c */
#if defined(NOCT_USE_TRANSLATION)
void noct_init_locale(void);
#endif

static bool do_transpile_c(const char *out_file, int in_file_count, const char *in_file[]);
static bool add_file_hook_c(const char *fname);

/*
 * Translates Noct source files into ANSI C.
 *
 * Parses optional optimization and SIMD diagnostic flags before reading
 * the output file path and one or more input paths.
 */
int
command_transpile_c(
	int argc,
	char *argv[])
{
	int first;
	int optimize_level;
	int match;
	bool lineinfo;
	bool ok;
	enum cli_optimize_level_result optimize_result;

	/* Parses optional compiler flags before the output file. */
	first = 2;
	while (first < argc) {
		optimize_result = parse_optimize_level_option(argv[first], &optimize_level, &lineinfo);
		if (optimize_result == CLI_OPTIMIZE_LEVEL_VALID) {
			noct_cback_set_optimize_level(optimize_level);
			noct_cback_set_lineinfo(lineinfo);
			first++;
			continue;
		}
		if (optimize_result == CLI_OPTIMIZE_LEVEL_INVALID) {
			printf(N_TR("Invalid optimize-level option %s.\n"), argv[first]);
			return 1;
		}

		match = strcmp(argv[first], "--simd-info");
		if (match == 0) {
			noct_cback_set_simd_info(true);
			first++;
			continue;
		}
		break;
	}

	/* Requires an output file and at least one input path. */
	if (argc < first + 2) {
		show_usage();
		return 1;
	}

	/* Runs the C translation pipeline over all inputs. */
	ok = do_transpile_c(argv[first], argc - first - 1, (const char **)&argv[first + 1]);
	if (!ok)
		return 1;

	/* Succeeded: all inputs were translated to C. */
	return 0;
}

/* Translate all input files into a single C output file. */
static bool
do_transpile_c(
	const char *out_file,
	int in_file_count,
	const char *in_file[])
{
	int i;
	bool ok;

	/* Initializes the C backend for output. */
	ok = noct_cback_start(out_file);
	if (!ok)
		return false;

	/* Translates each input file or directory recursively. */
	for (i = 0; i < in_file_count; i++) {
		ok = add_file(in_file[i], add_file_hook_c);
		if (!ok)
			return false;
	}

	/* Emits the C epilogue and closes the output. */
	ok = noct_cback_finalize();
	if (!ok)
		return false;

	/* Succeeded: the C output is complete. */
	return true;
}

/* Load and translate one discovered source file to C. */
static bool
add_file_hook_c(
	const char *fname)
{
	char *data;
	size_t len;
	bool ok;

	/* Loads the source file contents into memory. */
	ok = load_file_content(fname, &data, &len);
	if (!ok)
		return false;

	/* Translates the loaded source file into C. */
	ok = noct_cback_translate(fname, data);
	if (!ok) {
		free(data);
		return false;
	}

	/* Releases the temporary source buffer. */
	free(data);

	/* Succeeded: the file was translated to C. */
	return true;
}
