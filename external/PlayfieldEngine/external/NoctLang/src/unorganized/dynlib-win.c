/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

#include "dynlib-os.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static wchar_t *dynlib_utf8_to_wide(const char *text);
static char *dynlib_wide_to_utf8(const wchar_t *wide);
static void dynlib_windows_error(char *error, size_t error_size);

/*
 * Resolves a dynamic library path to its canonical UTF-8 form on Windows.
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
	wchar_t *wide;
	wchar_t full[4096];
	DWORD attr;
	DWORD count;
	DWORD code;

	/* Initialize output before attempting resolution. */
	*canonical = NULL;

	/* Convert the input UTF-8 path to UTF-16 for Win32 APIs. */
	wide = dynlib_utf8_to_wide(path);
	if (wide == NULL) {
		snprintf(error, error_size, "invalid UTF-8 path or out of memory");
		return -1;
	}

	/* Probe whether the path exists on disk. */
	attr = GetFileAttributesW(wide);
	if (attr == INVALID_FILE_ATTRIBUTES) {
		code = GetLastError();
		free(wide);

		if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
			return 0;

		SetLastError(code);
		dynlib_windows_error(error, error_size);
		return -1;
	}

	/* Expand the path into a full Win32 pathname. */
	count = GetFullPathNameW(wide, (DWORD)(sizeof(full) / sizeof(full[0])), full, NULL);
	free(wide);
	if (count == 0 || count >= (DWORD)(sizeof(full) / sizeof(full[0]))) {
		dynlib_windows_error(error, error_size);
		return -1;
	}

	/* Convert the resolved full path back to UTF-8. */
	*canonical = dynlib_wide_to_utf8(full);
	if (*canonical == NULL) {
		snprintf(error, error_size, "out of memory");
		return -1;
	}

	/* Succeeded: canonical path is stored in *canonical. */
	return 1;
}

/*
 * Opens a dynamic library using LoadLibraryW.
 *
 * Reports any Win32 loader error into the caller-provided buffer.
 */
bool
dynlib_os_open(
	const char *path,
	void **handle,
	char *error,
	size_t error_size)
{
	wchar_t *wide;
	HMODULE module;

	/* Convert the library path to UTF-16 for LoadLibraryW. */
	wide = dynlib_utf8_to_wide(path);
	if (wide == NULL) {
		snprintf(error, error_size, "invalid UTF-8 path or out of memory");
		return false;
	}

	/* Load the DLL and release the temporary wide string. */
	module = LoadLibraryW(wide);
	free(wide);
	if (module == NULL) {
		dynlib_windows_error(error, error_size);
		return false;
	}

	*handle = (void *)module;

	/* Succeeded: module handle is stored in *handle. */
	return true;
}

/*
 * Looks up a symbol in an opened Windows DLL module.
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
	FARPROC symbol;

	/* Resolve the exported procedure address from the module. */
	symbol = GetProcAddress((HMODULE)handle, name);
	if (symbol == NULL) {
		dynlib_windows_error(error, error_size);
		return NULL;
	}

	/* Succeeded: return the resolved symbol pointer. */
	return (void *)symbol;
}

/* Converts a UTF-8 string to a newly allocated UTF-16 string. */
static wchar_t *
dynlib_utf8_to_wide(
	const char *text)
{
	int count;
	int written;
	wchar_t *wide;

	/* Measure the required UTF-16 buffer length. */
	count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, NULL, 0);
	if (count <= 0)
		return NULL;

	/* Allocate the destination UTF-16 buffer. */
	wide = malloc(sizeof(*wide) * (size_t)count);
	if (wide == NULL)
		return NULL;

	/* Perform the UTF-8 to UTF-16 conversion. */
	written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, wide, count);
	if (written != count) {
		free(wide);
		return NULL;
	}

	/* Succeeded: return the allocated UTF-16 string. */
	return wide;
}

/* Converts a UTF-16 string to a newly allocated UTF-8 string. */
static char *
dynlib_wide_to_utf8(
	const wchar_t *wide)
{
	int count;
	int written;
	char *text;

	/* Measure the required UTF-8 buffer length. */
	count = WideCharToMultiByte(CP_UTF8, 0, wide, -1, NULL, 0, NULL, NULL);
	if (count <= 0)
		return NULL;

	/* Allocate the destination UTF-8 buffer. */
	text = malloc((size_t)count);
	if (text == NULL)
		return NULL;

	/* Perform the UTF-16 to UTF-8 conversion. */
	written = WideCharToMultiByte(CP_UTF8, 0, wide, -1, text, count, NULL, NULL);
	if (written != count) {
		free(text);
		return NULL;
	}

	/* Succeeded: return the allocated UTF-8 string. */
	return text;
}

/* Formats the current Win32 GetLastError() code into error. */
static void
dynlib_windows_error(
	char *error,
	size_t error_size)
{
	/* Format the Win32 error code into the caller's buffer. */
	snprintf(error, error_size, "Windows error %lu", (unsigned long)GetLastError());
}
