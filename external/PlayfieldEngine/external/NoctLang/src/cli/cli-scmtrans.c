/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * CLI: Scheme Translation Mode
 */

#include "cli-main.h"
#include "../backend/backend.h"

static bool do_transpile_scheme(const char *out_file, int in_file_count, const char *in_file[]);
static bool add_file_hook_scheme(const char *fname);

/*
 * Translates Noct source files into Scheme.
 *
 * Expects the output file path at argv[2] followed by one or more input
 * files or directories.
 */
int
command_transpile_scheme(
	int argc,
	char *argv[])
{
	bool ok;

	/* Requires an output file and at least one input path. */
	if (argc < 4) {
		show_usage();
		return 1;
	}

	/* Runs the Scheme translation pipeline over all inputs. */
	ok = do_transpile_scheme(argv[2], argc - 3, (const char **)&argv[3]);
	if (!ok)
		return 1;

	/* Succeeded: all inputs were translated to Scheme. */
	return 0;
}

/* Translate all input files into a single Scheme output file. */
static bool
do_transpile_scheme(
	const char *out_file,
	int in_file_count,
	const char *in_file[])
{
	int i;
	bool ok;

	/* Initializes the Scheme backend for output. */
	ok = noct_scmback_start(out_file);
	if (!ok)
		return false;

	/* Translates each input file or directory recursively. */
	for (i = 0; i < in_file_count; i++) {
		ok = add_file(in_file[i], add_file_hook_scheme);
		if (!ok)
			return false;
	}

	/* Emits the Scheme epilogue and closes the output. */
	ok = noct_scmback_finalize();
	if (!ok)
		return false;

	/* Succeeded: the Scheme output is complete. */
	return true;
}

/* Load and translate one discovered source file to Scheme. */
static bool
add_file_hook_scheme(
	const char *fname)
{
	char *data;
	size_t len;
	bool ok;

	/* Loads the source file contents into memory. */
	ok = load_file_content(fname, &data, &len);
	if (!ok)
		return false;

	/* Translates the loaded source file into Scheme. */
	ok = noct_scmback_translate(fname, data);
	if (!ok) {
		free(data);
		return false;
	}

	/* Releases the temporary source buffer. */
	free(data);

	/* Succeeded: the file was translated to Scheme. */
	return true;
}
