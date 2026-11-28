/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * CLI: Native API Routines
 */

#include "cli-main.h"

static bool cfunc_print(NoctEnv *env);

/*
 * Mapping from a built-in CLI native function name to its C implementation.
 */
struct napi_item {
	const char *name;
	uint32_t param_count;
	const char *param[NOCT_ARG_MAX];
	bool (*cfunc)(NoctEnv *env);
};

/*
 * Table of CLI-provided native functions registered into every VM instance.
 */
static struct napi_item napi_items[] = {
	{"print", 1, {"msg"}, cfunc_print},
};

static bool serialize_printer(NoctEnv *env, char *buf, size_t size, NoctValue *value, bool is_inside_obj);
static void printer_append(char *buf, size_t size, const char *text);

/*
 * Registers CLI-provided native functions into the Noct environment.
 *
 * Iterates through the static NAPI table and binds each entry so scripts
 * can call built-in CLI routines such as print().
 */
bool
register_cli_cfunc(
	NoctEnv *env)
{
	int i;
	int count;
	bool ok;

	/* Registers each built-in NAPI entry in table order. */
	count = (int)(sizeof(napi_items) / sizeof(struct napi_item));
	for (i = 0; i < count; i++) {
		ok = noct_register_cfunc(env,
					 napi_items[i].name,
					 napi_items[i].param_count,
					 napi_items[i].param,
					 napi_items[i].cfunc,
					 NULL);
		if (!ok)
			return false;
	}

	/* Succeeded: all CLI native functions are registered. */
	return true;
}

/* Implement the built-in print() native function. */
static bool
cfunc_print(
	NoctEnv *env)
{
	char buf[8192];
	NoctValue arg_val;
	int type;
	const char *text;
	bool ok;

	/* Pins one local slot to receive the message argument safely. */
	ok = noct_pin_local(env, 1, &arg_val);
	if (!ok)
		return false;

	/* Fetches the first argument passed to print(). */
	ok = noct_get_arg(env, 0, &arg_val);
	if (!ok) {
		noct_unpin_local(env, 1, &arg_val);
		return false;
	}

	/* Queries the runtime type of the argument. */
	ok = noct_get_value_type(env, &arg_val, &type);
	if (!ok) {
		noct_unpin_local(env, 1, &arg_val);
		return false;
	}

	/* Prints top-level strings directly without using the 8 KiB buffer. */
	if (type == NOCT_VALUE_STRING) {
		ok = noct_get_string(env, &arg_val, &text);
		if (!ok) {
			noct_unpin_local(env, 1, &arg_val);
			return false;
		}
#if defined(_WIN32)
		wide_printf("%s\n", text);
#else
		printf("%s\n", text);
#endif
		noct_unpin_local(env, 1, &arg_val);

		/* Succeeded: printed the top-level string argument. */
		return true;
	}

	/* Formats non-string values into the diagnostic output buffer. */
	memset(buf, 0, sizeof(buf));
	serialize_printer(env, buf, sizeof(buf), &arg_val, false);
	wide_printf("%s\n", buf);

	/* Releases the pinned local slot before returning. */
	noct_unpin_local(env, 1, &arg_val);

	/* Succeeded: printed the formatted value. */
	return true;
}

/* Append text to the bounded print output buffer. */
static void
printer_append(
	char *buf,
	size_t size,
	const char *text)
{
	size_t used;

	/* Ignores appends when the buffer has no capacity. */
	if (size == 0)
		return;

	/* Stops appending once the buffer is already full. */
	used = strlen(buf);
	if (used >= size - 1)
		return;

	/* Copies as much of text as fits before the NUL terminator. */
	strncat(buf, text, size - used - 1);
}

/* Serialize any NoctValue into a human-readable string in buf. */
static bool
serialize_printer(
	NoctEnv *env,
	char *buf,
	size_t size,
	NoctValue *value,
	bool is_inside_obj)
{
	int type;
	int ival;
	int64_t lval;
	float fval;
	double lfval;
	const char *sval;
	size_t items;
	size_t i;
	NoctValue elem;
	NoctValue key;
	NoctValue val;
	char digits[1024];
	bool ok;

	/* Inspects the value tag to select the formatting branch. */
	ok = noct_get_value_type(env, value, &type);
	if (!ok)
		return false;

	/* Formats the value according to its Noct runtime type. */
	switch (type) {
	case NOCT_VALUE_INT:
		ok = noct_get_int(env, value, &ival);
		if (!ok)
			return false;
		snprintf(digits, sizeof(digits), "%d", ival);
		printer_append(buf, size, digits);
		break;
	case NOCT_VALUE_LONG:
		ok = noct_get_long(env, value, &lval);
		if (!ok)
			return false;
		snprintf(digits, sizeof(digits), "%" PRId64, lval);
		printer_append(buf, size, digits);
		break;
	case NOCT_VALUE_FLOAT:
		ok = noct_get_float(env, value, &fval);
		if (!ok)
			return false;
		snprintf(digits, sizeof(digits), "%.7g", fval);
		printer_append(buf, size, digits);
		break;
	case NOCT_VALUE_DOUBLE:
		ok = noct_get_double(env, value, &lfval);
		if (!ok)
			return false;
		snprintf(digits, sizeof(digits), "%.15g", lfval);
		printer_append(buf, size, digits);
		break;
	case NOCT_VALUE_STRING:
		ok = noct_get_string(env, value, &sval);
		if (!ok)
			return false;
		if (is_inside_obj)
			printer_append(buf, size, "\"");
		printer_append(buf, size, sval);
		if (is_inside_obj)
			printer_append(buf, size, "\"");
		break;
	case NOCT_VALUE_ARRAY:
		ok = noct_get_array_size(env, value, &items);
		if (!ok)
			return false;
		printer_append(buf, size, "[");
		for (i = 0; i < items; i++) {
			ok = noct_get_array_elem(env, value, i, &elem);
			if (!ok)
				return false;
			ok = serialize_printer(env, buf, size, &elem, true);
			if (!ok)
				return false;
			if (i != items - 1)
				printer_append(buf, size, ", ");
		}
		printer_append(buf, size, "]");
		break;
	case NOCT_VALUE_DICT:
		ok = noct_get_dict_size(env, value, &items);
		if (!ok)
			return false;
		printer_append(buf, size, "{");
		for (i = 0; i < items; i++) {
			ok = noct_get_dict_by_index(env, value, i, &key, &val);
			if (!ok)
				return false;
			ok = noct_get_string(env, &key, &sval);
			if (!ok)
				return false;
			printer_append(buf, size, sval);
			printer_append(buf, size, ": ");
			serialize_printer(env, buf, size, &val, true);
			if (i != items - 1)
				printer_append(buf, size, ", ");
		}
		printer_append(buf, size, "}");
		break;
	case NOCT_VALUE_FUNC:
		printer_append(buf, size, "<func>");
		break;
	default:
		assert(0);
		break;
	}

	/* Succeeded: appended the serialized representation to buf. */
	return true;
}
