/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/* Stable compiler-only raw-GPU operation registry. */

#include "accel_ops.h"

#include <string.h>

/* Table of registered raw-GPU math operations. */
static const struct accel_op_desc math_ops[] = {
#define ACCEL_MATH_OP(symbol, id, source, arity, scalar_types, capabilities, lowering, exceptional_policy, absolute_tolerance, relative_tolerance) \
	{ ACCEL_MATH, id, source, arity, scalar_types, capabilities, lowering, \
	  exceptional_policy, absolute_tolerance, relative_tolerance },
#include "accel_ops.def"
#undef ACCEL_MATH_OP
};

/*
 * Looks up a registered math operation by its full source spelling.
 *
 * Returns NULL when no registered operation matches the spelling.
 */
const struct accel_op_desc *
accel_math_lookup_source(
	const char *source)
{
	size_t i;

	/* Reject a missing source spelling. */
	if (source == NULL)
		return NULL;

	/* Search the static table for an exact source spelling match. */
	for (i = 0; i < sizeof(math_ops) / sizeof(math_ops[0]); i++) {
		if (strcmp(math_ops[i].source_spelling, source) == 0)
			return &math_ops[i];
	}

	/* No registered operation matched the source spelling. */
	return NULL;
}

/*
 * Looks up a registered math operation by its member name under Accel.
 *
 * Returns NULL when no registered Accel member matches.
 */
const struct accel_op_desc *
accel_math_lookup_member(
	const char *member)
{
	size_t i;
	const char *source;

	/* Reject a missing member name. */
	if (member == NULL)
		return NULL;

	/* Search entries prefixed with Accel. for a matching member name. */
	for (i = 0; i < sizeof(math_ops) / sizeof(math_ops[0]); i++) {
		source = math_ops[i].source_spelling;
		if (strncmp(source, "Accel.", 6) == 0 && strcmp(source + 6, member) == 0)
			return &math_ops[i];
	}

	/* No registered Accel member matched. */
	return NULL;
}

/*
 * Looks up a registered math operation by its numeric function identifier.
 *
 * Returns NULL when no registered operation has the given identifier.
 */
const struct accel_op_desc *
accel_math_lookup_id(
	int function_id)
{
	size_t i;

	/* Search the static table for the matching function identifier. */
	for (i = 0; i < sizeof(math_ops) / sizeof(math_ops[0]); i++) {
		if (math_ops[i].function_id == function_id)
			return &math_ops[i];
	}

	/* No registered operation has that identifier. */
	return NULL;
}

/*
 * Returns the GLSL function name used to lower the given operation.
 *
 * Returns NULL when the operation has no GLSL lowering.
 */
const char *
accel_op_glsl_function(
	const struct accel_op_desc *op)
{
	/* Reject a missing operation descriptor. */
	if (op == NULL)
		return NULL;

	/* Map the lowering strategy to the target GLSL function name. */
	switch (op->lowering) {
	case ACCEL_LOWER_SIGMOID:
		return "noct_math_sigmoid";
	case ACCEL_LOWER_RELU:
		return "noct_math_relu";
	case ACCEL_LOWER_EXP:
		return "exp";
	case ACCEL_LOWER_LOG:
		return "log";
	case ACCEL_LOWER_SQRT:
		return "sqrt";
	default:
		return NULL;
	}
}

/*
 * Returns the GLSL helper definition required by the given operation.
 *
 * Returns NULL when the operation uses a built-in GLSL function.
 */
const char *
accel_op_glsl_helper(
	const struct accel_op_desc *op)
{
	/* Reject a missing operation descriptor. */
	if (op == NULL)
		return NULL;

	/* Emit helper source only for operations without a GLSL built-in. */
	switch (op->lowering) {
	case ACCEL_LOWER_SIGMOID:
		return
			"float noct_math_sigmoid(float x) {\n"
			"    if (isnan(x)) return x;\n"
			"    if (x >= 0.0) return 1.0 / (1.0 + exp(-x));\n"
			"    float z = exp(x);\n"
			"    return z / (1.0 + z);\n"
			"}\n";
	case ACCEL_LOWER_RELU:
		return
			"float noct_math_relu(float x) {\n"
			"    if (isnan(x)) return x;\n"
			"    return x > 0.0 ? x : 0.0;\n"
			"}\n";
	default:
		return NULL;
	}
}
