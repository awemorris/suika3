/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * CLI: Emacs Lisp Translation Mode
 */

#include "cli-main.h"
#include "../backend/backend.h"

static bool do_transpile_elisp(const char *out_file, int in_file_count, const char *in_file[]);
static bool add_file_hook_elisp(const char *fname);

/*
 * Translates Noct source files into Emacs Lisp.
 *
 * Expects the output file path at argv[2] followed by one or more input
 * files, directories, or --ns-map=FILE options.
 */
int
command_transpile_elisp(
	int argc,
	char *argv[])
{
	bool ok;

	/* Requires an output file and at least one input path. */
	if (argc < 4) {
		show_usage();
		return 1;
	}

	/* Runs the Emacs Lisp translation pipeline over all inputs. */
	ok = do_transpile_elisp(argv[2], argc - 3, (const char **)&argv[3]);
	if (!ok)
		return 1;

	/* Succeeded: all inputs were translated to Emacs Lisp. */
	return 0;
}

/* Translate all input files into a single Emacs Lisp output file. */
static bool
do_transpile_elisp(
	const char *out_file,
	int in_file_count,
	const char *in_file[])
{
	int i;
	int match;
	bool ok;

	/* Initializes the Emacs Lisp backend for output. */
	ok = noct_elback_start(out_file);
	if (!ok)
		return false;

	/* Processes each namespace map option, file, or directory. */
	for (i = 0; i < in_file_count; i++) {
		/* Loads a namespace map when given --ns-map=FILE. */
		match = strncmp(in_file[i], "--ns-map=", 9);
		if (match == 0) {
			ok = noct_elback_load_ns_map(in_file[i] + 9);
			if (!ok)
				return false;
			continue;
		}

		/* Translates the input file or directory recursively. */
		ok = add_file(in_file[i], add_file_hook_elisp);
		if (!ok)
			return false;
	}

	/* Emits the Emacs Lisp epilogue and closes the output. */
	ok = noct_elback_finalize();
	if (!ok)
		return false;

	/* Succeeded: the Emacs Lisp output is complete. */
	return true;
}

/* Load and translate one discovered source file to Emacs Lisp. */
static bool
add_file_hook_elisp(
	const char *fname)
{
	char *data;
	size_t len;
	bool ok;

	/* Loads the source file contents into memory. */
	ok = load_file_content(fname, &data, &len);
	if (!ok)
		return false;

	/* Translates the loaded source file into Emacs Lisp. */
	ok = noct_elback_translate(fname, data);
	if (!ok) {
		free(data);
		return false;
	}

	/* Releases the temporary source buffer. */
	free(data);

	/* Succeeded: the file was translated to Emacs Lisp. */
	return true;
}
