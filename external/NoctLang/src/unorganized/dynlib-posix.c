/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

#include "dynlib-os.h"

#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/*
 * Resolves a dynamic library path to its canonical form on POSIX systems.
 *
 * Returns 1 if resolved, 0 if absent, or -1 on error.
 */
int
dynlib_os_resolve(
	const char *path,
	char **canonical,
	char *error,
	size_t error_size)
{
	struct stat st;
	char resolved[4096];
	size_t len;
	int status;

	/* Initialize output before attempting resolution. */
	*canonical = NULL;

	/* Check whether the target path exists on disk. */
	status = stat(path, &st);
	if (status != 0) {
		if (errno == ENOENT || errno == ENOTDIR)
			return 0;

		snprintf(error, error_size, "%s", strerror(errno));
		return -1;
	}

	/* Resolve symlinks and relative segments into a canonical path. */
	if (realpath(path, resolved) == NULL) {
		snprintf(error, error_size, "%s", strerror(errno));
		return -1;
	}

	/* Allocate a heap copy of the canonical path for the caller. */
	len = strlen(resolved) + 1;
	*canonical = malloc(len);
	if (*canonical == NULL) {
		snprintf(error, error_size, "out of memory");
		return -1;
	}

	memcpy(*canonical, resolved, len);

	/* Succeeded: canonical path is stored in *canonical. */
	return 1;
}

/*
 * Opens a shared library handle using dlopen.
 *
 * Reports any loader error into the caller-provided buffer.
 */
bool
dynlib_os_open(
	const char *path,
	void **handle,
	char *error,
	size_t error_size)
{
	const char *message;

	/* Clear any stale dlerror before opening the library. */
	dlerror();

	/* Load the shared library with immediate symbol binding. */
	*handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (*handle != NULL)
		return true;

	/* Record the loader failure message. */
	message = dlerror();
	snprintf(error, error_size, "%s", message != NULL ? message : "dlopen failed");

	/* Library load failed. */
	return false;
}

/*
 * Looks up a symbol in an opened shared library handle.
 *
 * Returns NULL and populates error when lookup fails.
 */
void *
dynlib_os_symbol(
	void *handle,
	const char *name,
	char *error,
	size_t error_size)
{
	void *symbol;
	const char *message;

	/* Clear any stale dlerror before symbol resolution. */
	dlerror();

	/* Resolve the symbol and check dlerror because NULL can be valid. */
	symbol = dlsym(handle, name);
	message = dlerror();
	if (message == NULL)
		return symbol;

	/* Record the symbol resolution error. */
	snprintf(error, error_size, "%s", message);

	/* Symbol lookup failed. */
	return NULL;
}
