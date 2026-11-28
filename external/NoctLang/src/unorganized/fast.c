/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * Noct __fast function contracts.
 */

#include "fast.h"
#include "accel.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool fast_primitive_type(int type);
static bool fast_primitive_spelling(const char *name, int type);
static int fast_find_param(uint32_t count, const char *const *name, const char *start, size_t len);
static bool fast_parse_shape(struct fast_param_contract *contract, uint32_t param_count, const char *const *param_name, const int *param_type, const char *annotation, char *error, size_t error_size);

/*
 * Initializes a __fast function signature contract to default unset values.
 *
 * Clears all parameter and dimension extent slots.
 */
void
fast_signature_init(
	struct fast_signature *sig)
{
	uint32_t i;
	int j;

	/* Zero the signature and stamp the contract version. */
	memset(sig, 0, sizeof(*sig));
	sig->version = NOCT_FAST_SIGNATURE_VERSION;
	sig->return_type = -1;

	/* Initialize every parameter and shape extent to unset. */
	for (i = 0; i < NOCT_ARG_MAX; i++) {
		sig->param[i].value_type = -1;
		sig->param[i].packed_type = -1;
		for (j = 0; j < NOCT_FAST_RANK_MAX; j++) {
			sig->param[i].extent[j].kind = FAST_EXTENT_NONE;
			sig->param[i].extent[j].constant = 0;
			sig->param[i].extent[j].param_index = -1;
		}
	}
}

/*
 * Extracts the base type spelling before an optional shape suffix.
 *
 * Sets *has_shape when a parenthesized shape suffix is present.
 */
bool
fast_annotation_base(
	const char *annotation,
	char *base,
	size_t base_size,
	bool *has_shape)
{
	const char *open;
	size_t len;
	size_t total;

	/* Reject missing annotation or output buffer. */
	if (annotation == NULL || base == NULL || base_size == 0)
		return false;

	/* Locate any opening parenthesis that starts a shape suffix. */
	open = strchr(annotation, '(');
	if (open != NULL)
		len = (size_t)(open - annotation);
	else
		len = strlen(annotation);

	/* Ensure the base name is non-empty and fits in base_size. */
	if (len == 0 || len >= base_size)
		return false;

	/* Copy the base type spelling and record whether a shape is present. */
	memcpy(base, annotation, len);
	base[len] = '\0';
	*has_shape = open != NULL;

	/* Verify that a shape suffix ends with a closing parenthesis. */
	if (open != NULL) {
		total = strlen(annotation);
		if (total < 3 || annotation[total - 1] != ')')
			return false;
	}

	/* Succeeded: base spelling and shape flag are populated. */
	return true;
}

/*
 * Builds and validates a complete __fast function signature contract.
 *
 * Checks return type, parameter annotations, and packed shape extents.
 */
bool
fast_signature_build(
	struct fast_signature *sig,
	int func_kind,
	uint32_t param_count,
	const char *const *param_name,
	const char *const *param_annotation,
	const int *param_type,
	const int *param_packed_type,
	const bool *param_restricted,
	const char *return_annotation,
	int return_type,
	char *error,
	size_t error_size)
{
	uint32_t i;
	struct fast_param_contract *contract;
	bool has_shape;
	char base[64];
	const char *has_paren;
	bool valid_return;
	bool ok;
	bool is_prim;

	/* Initialize the signature before validating annotations. */
	fast_signature_init(sig);

	/* Reject any shape suffix on a function return type. */
	if (return_annotation != NULL) {
		has_paren = strchr(return_annotation, '(');
		if (has_paren != NULL) {
			snprintf(error, error_size, "A function return type cannot have a shape.");
			return false;
		}
	}

	/* Non-__fast functions cannot use shaped parameter annotations. */
	if (func_kind != NOCT_FUNC_FAST) {
		for (i = 0; i < param_count; i++) {
			if (param_annotation[i] != NULL) {
				has_paren = strchr(param_annotation[i], '(');
				if (has_paren != NULL) {
					snprintf(error, error_size, "Shaped parameter types are valid only on __fast func.");
					return false;
				}
			}
		}

		/* Succeeded: non-__fast function has no shaped parameters. */
		return true;
	}

	/* Enforce the maximum parameter count for __fast functions. */
	if (param_count > NOCT_ARG_MAX) {
		snprintf(error, error_size, "Too many __fast parameters.");
		return false;
	}

	/* Require an explicit return type annotation on __fast functions. */
	if (return_annotation == NULL) {
		snprintf(error, error_size, "A __fast func must declare its return type.");
		return false;
	}

	/* Verify that the return type is void or a supported primitive type. */
	valid_return = false;
	if (return_type == NOCT_FAST_RETURN_VOID && strcmp(return_annotation, "void") == 0)
		valid_return = true;
	else if (fast_primitive_spelling(return_annotation, return_type))
		valid_return = true;

	if (!valid_return) {
		snprintf(error, error_size, "A __fast func return type must be void, int, long, float, or double.");
		return false;
	}

	/* Record the validated signature header fields. */
	sig->valid = true;
	sig->param_count = param_count;
	sig->return_type = return_type;

	/* Validate and record each parameter contract in declaration order. */
	for (i = 0; i < param_count; i++) {
		if (param_annotation[i] == NULL) {
			snprintf(error, error_size, "Every __fast func parameter requires a type annotation.");
			return false;
		}

		ok = fast_annotation_base(param_annotation[i], base, sizeof(base), &has_shape);
		if (!ok) {
			snprintf(error, error_size, "Invalid __fast parameter type.");
			return false;
		}

		contract = &sig->param[i];
		contract->value_type = param_type[i];
		contract->packed_type = param_packed_type[i];
		contract->restricted = param_restricted[i];

		is_prim = fast_primitive_type(param_type[i]);
		if (is_prim && param_packed_type[i] < 0) {
			ok = fast_primitive_spelling(base, param_type[i]);
			if (!ok) {
				snprintf(error, error_size, "A primitive __fast parameter must use int, long, float, or double exactly.");
				return false;
			}

			if (has_shape) {
				snprintf(error, error_size, "A primitive __fast parameter cannot have a shape.");
				return false;
			}

			continue;
		}

		if (param_type[i] != NOCT_VALUE_PACKED ||
		    param_packed_type[i] < 0 ||
		    !param_restricted[i]) {
			snprintf(error, error_size, "A __fast func parameter must be primitive or shaped rpacked.");
			return false;
		}

		ok = fast_parse_shape(contract,
				      param_count,
				      param_name,
				      param_type,
				      param_annotation[i],
				      error,
				      error_size);
		if (!ok)
			return false;
	}

	/* Succeeded: all __fast parameters and return contract are valid. */
	return true;
}

/*
 * Compares two __fast function signature contracts for exact equality.
 *
 * Returns true when both signatures have identical layout and fields.
 */
bool
fast_signature_equal(
	const struct fast_signature *a,
	const struct fast_signature *b)
{
	int cmp;

	/* Compare the full fixed-size signature structures bytewise. */
	cmp = memcmp(a, b, sizeof(*a));
	if (cmp == 0)
		return true;

	/* Signatures differ. */
	return false;
}

/* Returns true when type is one of the __fast scalar primitive types. */
static bool
fast_primitive_type(
	int type)
{
	/* Check each supported primitive value type individually. */
	if (type == NOCT_VALUE_INT)
		return true;
	if (type == NOCT_VALUE_LONG)
		return true;
	if (type == NOCT_VALUE_FLOAT)
		return true;
	if (type == NOCT_VALUE_DOUBLE)
		return true;

	/* Not a supported __fast primitive type. */
	return false;
}

/* Returns true when the annotation spelling matches the primitive type. */
static bool
fast_primitive_spelling(
	const char *name,
	int type)
{
	/* Match each primitive value type against its exact keyword. */
	if (type == NOCT_VALUE_INT && strcmp(name, "int") == 0)
		return true;
	if (type == NOCT_VALUE_LONG && strcmp(name, "long") == 0)
		return true;
	if (type == NOCT_VALUE_FLOAT && strcmp(name, "float") == 0)
		return true;
	if (type == NOCT_VALUE_DOUBLE && strcmp(name, "double") == 0)
		return true;

	/* Spelling does not match the primitive type. */
	return false;
}

/* Finds the index of a parameter whose name matches [start, start + len). */
static int
fast_find_param(
	uint32_t count,
	const char *const *name,
	const char *start,
	size_t len)
{
	uint32_t i;

	/* Scan parameter names for an exact length and content match. */
	for (i = 0; i < count; i++) {
		if (strlen(name[i]) == len && strncmp(name[i], start, len) == 0)
			return (int)i;
	}

	/* No parameter matched the extent identifier. */
	return -1;
}

/* Parses a parenthesized shape list into a __fast parameter contract. */
static bool
fast_parse_shape(
	struct fast_param_contract *contract,
	uint32_t param_count,
	const char *const *param_name,
	const int *param_type,
	const char *annotation,
	char *error,
	size_t error_size)
{
	const char *p;
	const char *end;
	int rank;
	const char *item;
	size_t len;
	struct fast_extent *extent;
	char number[32];
	char *tail;
	long long value;
	int index;
	size_t k;

	/* Locate the opening parenthesis of the shape specification. */
	p = strchr(annotation, '(');
	if (p == NULL) {
		snprintf(error, error_size, "A restricted packed __fast parameter requires an exact shape.");
		return false;
	}

	/* Locate the closing parenthesis at the end of the annotation. */
	p++;
	end = strrchr(p, ')');
	if (end == NULL || end[1] != '\0' || p == end) {
		snprintf(error, error_size, "Invalid __fast parameter shape.");
		return false;
	}

	/* Parse each comma-separated dimension extent in order. */
	rank = 0;
	while (p < end) {
		if (rank >= NOCT_FAST_RANK_MAX) {
			snprintf(error, error_size, "A __fast parameter shape has more than 8 dimensions.");
			return false;
		}

		item = p;
		while (p < end && *p != ',')
			p++;

		len = (size_t)(p - item);
		if (len == 0) {
			snprintf(error, error_size, "Invalid empty __fast shape extent.");
			return false;
		}

		extent = &contract->extent[rank];
		if (isdigit((unsigned char)item[0])) {
			if (len >= sizeof(number)) {
				snprintf(error, error_size, "__fast shape extent is too large.");
				return false;
			}

			memcpy(number, item, len);
			number[len] = '\0';
			value = strtoll(number, &tail, 10);
			if (*tail != '\0' || value <= 0) {
				snprintf(error, error_size, "A __fast shape extent must be positive.");
				return false;
			}

			extent->kind = FAST_EXTENT_CONST;
			extent->constant = (int64_t)value;
		} else {
			if (!(isalpha((unsigned char)item[0]) || item[0] == '_')) {
				snprintf(error, error_size, "Invalid __fast shape extent.");
				return false;
			}

			for (k = 1; k < len; k++) {
				if (!(isalnum((unsigned char)item[k]) || item[k] == '_')) {
					snprintf(error, error_size, "Invalid __fast shape extent.");
					return false;
				}
			}

			index = fast_find_param(param_count, param_name, item, len);
			if (index < 0 ||
			    (param_type[index] != NOCT_VALUE_INT &&
			     param_type[index] != NOCT_VALUE_LONG)) {
				snprintf(error, error_size, "A dynamic __fast shape extent must name an int or long parameter.");
				return false;
			}

			extent->kind = FAST_EXTENT_PARAM;
			extent->param_index = index;
		}

		rank++;
		if (p < end)
			p++;
	}

	contract->rank = rank;

	/* Succeeded: all shape dimensions are parsed and validated. */
	return true;
}
