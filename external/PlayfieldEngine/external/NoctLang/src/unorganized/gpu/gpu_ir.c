/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

#include <noct/noct.h>
#include "gpu_ir.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool gpu_ir_error(char *error, size_t error_size, const char *message);

/*
 * Initializes a GPU IR kernel descriptor to an empty, versioned state.
 *
 * Marks all parameter bindings and types as unset.
 */
void
gpu_ir_kernel_init(
	struct gpu_ir_kernel *ir)
{
	uint32_t i;

	/* Reset the descriptor and stamp the current IR version. */
	memset(ir, 0, sizeof(*ir));
	ir->version = GPU_IR_VERSION;

	/* Mark every parameter slot as unbound. */
	for (i = 0; i < NOCT_ARG_MAX; i++) {
		ir->param[i].scalar_type = -1;
		ir->param[i].element_type = -1;
		ir->param[i].binding = -1;
	}
}

/*
 * Releases heap storage owned by a GPU IR kernel descriptor.
 *
 * Resets the descriptor back to its initial empty state.
 */
void
gpu_ir_kernel_free(
	struct gpu_ir_kernel *ir)
{
	/* Ignore a null descriptor pointer. */
	if (ir == NULL)
		return;

	/* Free the owned structured source buffer and reinitialize. */
	noct_free(ir->structured_source);
	gpu_ir_kernel_init(ir);
}

/*
 * Builds and validates a backend-neutral GPU IR kernel descriptor.
 *
 * Copies the structured GLSL source and populates parameter transport metadata.
 */
bool
gpu_ir_kernel_build(
	struct gpu_ir_kernel *ir,
	const struct accel_kernel *kernel,
	const char *source,
	size_t source_size,
	char *error,
	size_t error_size)
{
	struct gpu_ir_param *param;
	uint32_t i;
	const void *nul_byte;
	bool valid;

	/* Reject missing required arguments. */
	if (ir == NULL || kernel == NULL || source == NULL)
		return gpu_ir_error(error, error_size, "Invalid GPU IR build argument.");

	/* Reset the destination descriptor before populating fields. */
	gpu_ir_kernel_init(ir);

	/* Enforce the fixed parameter limit. */
	if (kernel->param_count > NOCT_ARG_MAX)
		return gpu_ir_error(error, error_size, "GPU IR parameter limit exceeded.");

	/* Validate the source buffer length and reject embedded NUL bytes. */
	if (source_size == 0 || source_size > GPU_IR_SOURCE_MAX)
		return gpu_ir_error(error, error_size, "GPU IR source stream has an invalid size.");

	nul_byte = memchr(source, '\0', source_size);
	if (nul_byte != NULL)
		return gpu_ir_error(error, error_size, "GPU IR source stream has an invalid size.");

	/* Allocate and copy the null-terminated structured source stream. */
	ir->structured_source = noct_malloc(source_size + 1);
	if (ir->structured_source == NULL)
		return gpu_ir_error(error, error_size, "Out of memory building GPU IR.");

	memcpy(ir->structured_source, source, source_size);
	ir->structured_source[source_size] = '\0';
	ir->structured_source_size = source_size;

	/* Record kernel dispatch and feature metadata. */
	ir->param_count = kernel->param_count;
	ir->local_size_x = 1;
	ir->local_size_specialized = strstr(source, "__NOCT_LOCAL_SIZE_X__") == NULL;
	ir->uses_shared = strstr(source, "shared ") != NULL;
	ir->uses_barrier = strstr(source, "barrier()") != NULL;

	/* Populate deterministic parameter bindings from the kernel contract. */
	for (i = 0; i < kernel->param_count; i++) {
		param = &ir->param[i];
		param->binding = (int)i;
		param->effect = kernel->param_effect[i];
		if (kernel->param_transport[i] == ACCEL_TRANSPORT_SCALAR) {
			param->kind = GPU_IR_PARAM_SCALAR;
			param->scalar_type = kernel->param_type[i];
		} else {
			param->kind = GPU_IR_PARAM_BUFFER;
			param->element_type = kernel->param_packed_type[i];
		}
	}

	/* Validate the completed descriptor before returning it. */
	valid = gpu_ir_kernel_validate(ir, error, error_size);
	if (!valid) {
		gpu_ir_kernel_free(ir);
		return false;
	}

	/* Succeeded: IR descriptor is valid and ready for emission. */
	return true;
}

/*
 * Validates a GPU IR kernel descriptor and its entry-point contract.
 *
 * Clears the caller error buffer on success.
 */
bool
gpu_ir_kernel_validate(
	const struct gpu_ir_kernel *ir,
	char *error,
	size_t error_size)
{
	const struct gpu_ir_param *param;
	uint32_t i;
	int version_cmp;
	const char *has_local_size;
	const char *has_push_constant;
	const char *has_main;

	/* Verify basic descriptor invariants and source bounds. */
	if (ir == NULL ||
	    ir->version != GPU_IR_VERSION ||
	    ir->param_count > NOCT_ARG_MAX ||
	    ir->structured_source == NULL ||
	    ir->structured_source_size == 0 ||
	    ir->structured_source_size > GPU_IR_SOURCE_MAX)
		return gpu_ir_error(error, error_size, "Invalid GPU IR kernel descriptor.");

	/* Verify the required GLSL compute entry contract markers. */
	version_cmp = strncmp(ir->structured_source, "#version 450", 12);
	has_local_size = strstr(ir->structured_source, "local_size_x");
	has_push_constant = strstr(ir->structured_source, "layout(push_constant)");
	has_main = strstr(ir->structured_source, "void main()");
	if (version_cmp != 0 ||
	    has_local_size == NULL ||
	    has_push_constant == NULL ||
	    has_main == NULL)
		return gpu_ir_error(error, error_size, "GPU IR kernel is missing a required entry contract.");

	/* Validate each parameter binding and supported scalar or buffer type. */
	for (i = 0; i < ir->param_count; i++) {
		param = &ir->param[i];
		if (param->binding != (int)i)
			return gpu_ir_error(error, error_size, "GPU IR parameter binding is not deterministic.");

		if (param->kind == GPU_IR_PARAM_SCALAR) {
			if (param->scalar_type != NOCT_VALUE_INT &&
			    param->scalar_type != NOCT_VALUE_FLOAT)
				return gpu_ir_error(error, error_size, "GPU IR has an unsupported scalar type.");
		} else if (param->kind == GPU_IR_PARAM_BUFFER) {
			if (param->element_type != NOCT_PACKED_INT32 &&
			    param->element_type != NOCT_PACKED_UINT32 &&
			    param->element_type != NOCT_PACKED_FLOAT32)
				return gpu_ir_error(error, error_size, "GPU IR has an unsupported buffer type.");
		} else {
			return gpu_ir_error(error, error_size, "GPU IR has an invalid parameter kind.");
		}
	}

	/* Clear any stale error message on success. */
	if (error != NULL && error_size != 0)
		error[0] = '\0';

	/* Succeeded: GPU IR descriptor passed all checks. */
	return true;
}

/*
 * Finalizes a GPU kernel by validating its IR and emitting GLSL source.
 *
 * Replaces any existing GLSL buffer owned by the kernel.
 */
bool
gpu_ir_finalize_kernel(
	struct accel_kernel *kernel,
	const char *source,
	size_t source_size,
	char *error,
	size_t error_size)
{
	struct gpu_ir_kernel ir;
	char *glsl;
	size_t glsl_size;
	uint32_t content_hash;
	bool ok;

	/* Build and validate the backend-neutral GPU IR descriptor. */
	ok = gpu_ir_kernel_build(&ir, kernel, source, source_size, error, error_size);
	if (!ok)
		return false;

	/* Emit the validated GLSL source and compute its content hash. */
	glsl = NULL;
	ok = gpu_glsl_emit(&ir, &glsl, &glsl_size, &content_hash, error, error_size);
	if (!ok) {
		gpu_ir_kernel_free(&ir);
		return false;
	}

	/* Release temporary IR and install the emitted GLSL onto the kernel. */
	gpu_ir_kernel_free(&ir);
	noct_free(kernel->glsl);
	kernel->glsl = glsl;
	kernel->glsl_size = glsl_size;
	kernel->content_hash = content_hash;

	/* Succeeded: kernel holds finalized GLSL source and hash. */
	return true;
}

/* Copies an error message into the caller buffer and returns false. */
static bool
gpu_ir_error(
	char *error,
	size_t error_size,
	const char *message)
{
	/* Populate the error buffer when provided by the caller. */
	if (error != NULL && error_size != 0) {
		strncpy(error, message, error_size - 1);
		error[error_size - 1] = '\0';
	}

	/* Always signal failure to the caller. */
	return false;
}
