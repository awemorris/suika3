/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

#include <noct/noct.h>
#include "gpu_ir.h"

#include <stdlib.h>
#include <string.h>

static uint32_t gpu_glsl_hash(const char *source, size_t source_size);

/*
 * Emits validated GLSL compute shader source and its FNV-1a content hash.
 *
 * Allocates a null-terminated copy of the structured source for the caller.
 */
bool
gpu_glsl_emit(
	const struct gpu_ir_kernel *ir,
	char **source,
	size_t *source_size,
	uint32_t *content_hash,
	char *error,
	size_t error_size)
{
	char *output;
	bool valid;

	/* Reject missing output pointers. */
	if (source == NULL || source_size == NULL || content_hash == NULL)
		return false;

	/* Validate the GPU IR contract before emitting GLSL. */
	valid = gpu_ir_kernel_validate(ir, error, error_size);
	if (!valid)
		return false;

	/* Allocate the output GLSL buffer. */
	output = noct_malloc(ir->structured_source_size + 1);
	if (output == NULL) {
		if (error != NULL && error_size != 0) {
			strncpy(error, "Out of memory emitting GLSL.", error_size - 1);
			error[error_size - 1] = '\0';
		}
		return false;
	}

	/* Copy the validated source and compute its content hash. */
	memcpy(output, ir->structured_source, ir->structured_source_size + 1);
	*source = output;
	*source_size = ir->structured_source_size;
	*content_hash = gpu_glsl_hash(output, *source_size);

	/* Succeeded: emitted GLSL source and hash are populated. */
	return true;
}

/* Computes an FNV-1a 32-bit hash over the GLSL source bytes. */
static uint32_t
gpu_glsl_hash(
	const char *source,
	size_t source_size)
{
	uint32_t hash;
	size_t i;

	/* Fold each byte of the shader source into the FNV-1a accumulator. */
	hash = 2166136261u;
	for (i = 0; i < source_size; i++) {
		hash ^= (unsigned char)source[i];
		hash *= 16777619u;
	}

	/* Succeeded: return the computed 32-bit hash. */
	return hash;
}
