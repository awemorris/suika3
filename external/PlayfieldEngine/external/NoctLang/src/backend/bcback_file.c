/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * Transactional bytecode backend output.
 */

#include "bcback_file.h"

#include <noct/noct.h>

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#if defined(NOCT_TARGET_WINDOWS)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <windows.h>
#elif defined(NOCT_TARGET_POSIX) || defined(NOCT_TARGET_MACOS)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define BCBACK_TEMPORARY_ATTEMPTS	1024

/*
 * Monotonic serial counter used to generate distinct sibling temporary
 * filenames across repeated open attempts in the same process.
 */
static unsigned long bcback_temporary_serial;

static void bcback_output_reset(struct bcback_output *output);
static bool bcback_output_make_temporary_path(const char *final_path, unsigned long serial, char **temporary_path);
static FILE *bcback_output_create_exclusive(const char *path);
#if defined(NOCT_TARGET_WINDOWS)
static bool bcback_output_acp_to_wide(const char *path, wchar_t **wide_path);
#endif
static bool bcback_output_replace(const char *temporary_path, const char *final_path);

/*
 * Opens a unique sibling output without changing the destination file.
 */
bool
bcback_output_open(
	struct bcback_output *output,
	const char *final_path)
{
	unsigned long serial;
	unsigned int attempt;
	bool path_built;

	assert(output != NULL);

	/* Reject handles that are already open or still hold leftover paths. */
	if (output->stream != NULL ||
	    output->final_path != NULL ||
	    output->temporary_path != NULL) {
		return false;
	}

	/* Reject missing or empty destination paths. */
	if (final_path == NULL || final_path[0] == '\0')
		return false;

	/* Duplicate the destination path so commit can replace it later. */
	output->final_path = noct_strdup(final_path);
	if (output->final_path == NULL)
		return false;

	/* Try distinct sibling names until one exclusive creation succeeds. */
	for (attempt = 0; attempt < BCBACK_TEMPORARY_ATTEMPTS; attempt++) {
		serial = bcback_temporary_serial;
		bcback_temporary_serial++;

		/* Format the candidate temporary path for this attempt. */
		path_built = bcback_output_make_temporary_path(final_path, serial, &output->temporary_path);
		if (!path_built) {
			bcback_output_abort(output);
			return false;
		}

		/* Create the temporary file exclusively so existing files are untouched. */
		output->stream = bcback_output_create_exclusive(output->temporary_path);
		if (output->stream != NULL)
			return true;

		/* Release the colliding path and abort on non-existence errors. */
		noct_free(output->temporary_path);
		output->temporary_path = NULL;
		if (errno != EEXIST) {
			bcback_output_abort(output);
			return false;
		}
	}

	/* Exhausted all temporary filename attempts. */
	bcback_output_abort(output);

	/* Reports that no exclusive temporary file could be opened. */
	return false;
}

/*
 * Returns the borrowed stream owned by one open transaction.
 */
FILE *
bcback_output_get_stream(
	struct bcback_output *output)
{
	assert(output != NULL);

	/* Reports the active output stream for the open transaction. */
	return output->stream;
}

/*
 * Flushes and atomically replaces the destination with one complete output.
 */
bool
bcback_output_commit(
	struct bcback_output *output)
{
	bool succeeded;
	int flush_rc;
	int err_rc;
	int close_rc;

	assert(output != NULL);

	/* Refuse commits on incomplete or uninitialized output handles. */
	if (output->stream == NULL ||
	    output->final_path == NULL ||
	    output->temporary_path == NULL) {
		bcback_output_abort(output);
		return false;
	}

	/* Flush, check for stream errors, and close the temporary stream. */
	succeeded = true;
	flush_rc = fflush(output->stream);
	if (flush_rc != 0)
		succeeded = false;
	err_rc = ferror(output->stream);
	if (err_rc != 0)
		succeeded = false;
	close_rc = fclose(output->stream);
	if (close_rc != 0)
		succeeded = false;
	output->stream = NULL;

	/* Atomically move the completed temporary file into place. */
	if (succeeded)
		succeeded = bcback_output_replace(output->temporary_path, output->final_path);

	/* Remove the temporary file and report failure if any step failed. */
	if (!succeeded) {
		remove(output->temporary_path);
		bcback_output_reset(output);
		return false;
	}

	/* Release the transaction state after committing the destination file. */
	bcback_output_reset(output);

	/* Succeeded: the destination file now holds the committed output. */
	return true;
}

/*
 * Aborts an output transaction and removes its temporary file.
 */
void
bcback_output_abort(
	struct bcback_output *output)
{
	/* Ignore null handles for cleanup convenience. */
	if (output == NULL)
		return;

	/* Close any still-open temporary stream before unlinking. */
	if (output->stream != NULL) {
		fclose(output->stream);
		output->stream = NULL;
	}

	/* Remove the temporary sibling file if one was created. */
	if (output->temporary_path != NULL)
		remove(output->temporary_path);

	/* Release all owned strings and zero the handle. */
	bcback_output_reset(output);
}

/* Release all owned paths and restore the zero state. */
static void
bcback_output_reset(
	struct bcback_output *output)
{
	/* Free owned path buffers and clear the handle fields. */
	noct_free(output->temporary_path);
	noct_free(output->final_path);
	memset(output, 0, sizeof(*output));
}

/* Build one checked sibling temporary path. */
static bool
bcback_output_make_temporary_path(
	const char *final_path,
	unsigned long serial,
	char **temporary_path)
{
	char suffix[64];
	int suffix_size;
	size_t final_size;
	size_t total_size;

	assert(final_path != NULL);
	assert(temporary_path != NULL);

	/* Format the serial suffix and verify it fits in the stack buffer. */
	suffix_size = snprintf(suffix, sizeof(suffix), ".tmp.%lu", serial);
	if (suffix_size < 0 || (size_t)suffix_size >= sizeof(suffix))
		return false;

	/* Compute the combined path length without overflowing size_t. */
	final_size = strlen(final_path);
	if (final_size > SIZE_MAX - (size_t)suffix_size - 1)
		return false;
	total_size = final_size + (size_t)suffix_size + 1;

	/* Allocate the temporary path buffer. */
	*temporary_path = noct_malloc(total_size);
	if (*temporary_path == NULL)
		return false;

	/* Copy the base path and append the temporary suffix. */
	memcpy(*temporary_path, final_path, final_size);
	memcpy(*temporary_path + final_size, suffix, (size_t)suffix_size + 1);

	/* Succeeded: temporary_path holds the formatted sibling path. */
	return true;
}

/* Create one binary stream without replacing an existing temporary file. */
static FILE *
bcback_output_create_exclusive(
	const char *path)
{
#if defined(NOCT_TARGET_WINDOWS)
	int descriptor;
	FILE *stream;

	/* Open a new binary file exclusively via the CRT descriptor API. */
	descriptor = _open(path,
			   _O_RDWR | _O_CREAT | _O_EXCL | _O_BINARY,
			   _S_IREAD | _S_IWRITE);
	if (descriptor < 0)
		return NULL;

	/* Wrap the descriptor in a stdio stream for buffered writing. */
	stream = _fdopen(descriptor, "w+b");
	if (stream == NULL)
		_close(descriptor);

	/* Reports the opened stream, or NULL if wrapping failed. */
	return stream;
#elif defined(NOCT_TARGET_POSIX) || defined(NOCT_TARGET_MACOS)
	int descriptor;
	FILE *stream;

	/* Open a new file exclusively with owner-only permissions. */
	descriptor = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
	if (descriptor < 0)
		return NULL;

	/* Wrap the file descriptor in a binary stdio stream. */
	stream = fdopen(descriptor, "w+b");
	if (stream == NULL)
		close(descriptor);

	/* Reports the opened stream, or NULL if wrapping failed. */
	return stream;
#else
	FILE *probe;
	FILE *stream;

	/* Reject existing files when no atomic exclusive open is available. */
	probe = fopen(path, "rb");
	if (probe != NULL) {
		fclose(probe);
		errno = EEXIST;
		return NULL;
	}

	/* Open the new temporary file for binary writing. */
	stream = fopen(path, "w+b");

	/* Reports the opened stream, or NULL on failure. */
	return stream;
#endif
}

#if defined(NOCT_TARGET_WINDOWS)
/* Convert one current-ACP narrow path to a newly allocated wide path. */
static bool
bcback_output_acp_to_wide(
	const char *path,
	wchar_t **wide_path)
{
	int length;
	int converted;

	/* Query the required UTF-16 code unit count. */
	length = MultiByteToWideChar(CP_ACP, 0, path, -1, NULL, 0);
	if (length <= 0)
		return false;

	/* Guard the wide-character buffer allocation against overflow. */
	if ((size_t)length > SIZE_MAX / sizeof(**wide_path))
		return false;

	/* Allocate the destination wide-string buffer. */
	*wide_path = noct_malloc((size_t)length * sizeof(**wide_path));
	if (*wide_path == NULL)
		return false;

	/* Convert the ACP path into the allocated wide buffer. */
	converted = MultiByteToWideChar(CP_ACP, 0, path, -1, *wide_path, length);
	if (converted == 0) {
		noct_free(*wide_path);
		*wide_path = NULL;
		return false;
	}

	/* Succeeded: wide_path holds the converted UTF-16 path. */
	return true;
}
#endif

/* Atomically replace one destination using the platform path contract. */
static bool
bcback_output_replace(
	const char *temporary_path,
	const char *final_path)
{
#if defined(NOCT_TARGET_WINDOWS)
	wchar_t *wide_temporary;
	wchar_t *wide_final;
	BOOL moved;
	bool succeeded;

	wide_temporary = NULL;
	wide_final = NULL;
	succeeded = false;

	/* Convert both paths to UTF-16 for MoveFileExW. */
	if (!bcback_output_acp_to_wide(temporary_path, &wide_temporary))
		goto cleanup;
	if (!bcback_output_acp_to_wide(final_path, &wide_final))
		goto cleanup;

	/* Replace the destination file atomically and flush metadata. */
	moved = MoveFileExW(wide_temporary,
			    wide_final,
			    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
	if (moved == 0)
		goto cleanup;

	succeeded = true;

cleanup:
	/* Release both converted wide path buffers. */
	noct_free(wide_final);
	noct_free(wide_temporary);

	/* Reports whether the replacement succeeded. */
	return succeeded;
#else
	int rc;

	/* Atomically rename the temporary sibling onto the destination path. */
	rc = rename(temporary_path, final_path);
	if (rc != 0)
		return false;

	/* Succeeded: the destination path now refers to the new file. */
	return true;
#endif
}
