/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (C) 2025, 2026 Awe Morris
 *
 * SPDX-License-Identifier: Zlib
 */

/*
 * A call in bytecode with more arguments than NOCT_ARG_MAX.
 *
 * The compiler rejects such a call, so the functions are built by hand and
 * registered as bytecode.  The interpreter and the JIT have to reject the call
 * as broken bytecode, and to run it with up to NOCT_ARG_MAX arguments.
 *
 *   bytecode-arg-count-test call|thiscall interpreter|jit COUNT
 *
 * The exit status is 0 when the call did what it has to.
 */

#include <noct/noct.h>
#include "runtime.h"
#include "bytecode.h"
#include "lir.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define COUNT_MAX	255
#define SEVEN		7
#define CODE_MAX	(8 + 2 * COUNT_MAX)

static void make_callee(struct lir_func *lir, int count);
static uint32_t make_caller(uint8_t *code, bool thiscall, int count);
static int run_call(bool thiscall, bool jit, int count);

int
main(
	int argc,
	char *argv[])
{
	bool thiscall;
	bool jit;
	int count;
	int status;

	/* Takes the case from the command line. */
	if (argc != 4) {
		fprintf(stderr, "usage: %s call|thiscall interpreter|jit COUNT\n", argv[0]);
		return 2;
	}
	thiscall = strcmp(argv[1], "thiscall") == 0;
	jit = strcmp(argv[2], "jit") == 0;
	count = atoi(argv[3]);
	if (count < 0 || count > COUNT_MAX) {
		fprintf(stderr, "COUNT must be 0 to %d\n", COUNT_MAX);
		return 2;
	}

	/* Runs the call of the case. */
	status = run_call(thiscall, jit, count);

	/* Reports the outcome of the case. */
	return status;
}

/*
 * Make the function that is called: it has as many parameters as the call
 * gives, up to NOCT_ARG_MAX, and returns the first one.
 */
static void
make_callee(
	struct lir_func *lir,
	int count)
{
	static char names[NOCT_ARG_MAX][8];
	int params;
	int i;

	params = count < NOCT_ARG_MAX ? count : NOCT_ARG_MAX;

	/* Names every parameter, as registration requires. */
	for (i = 0; i < NOCT_ARG_MAX; i++) {
		snprintf(names[i], sizeof(names[i]), "p%d", i);
		lir->param_name[i] = names[i];
	}

	lir->file_name = "arg-count";
	lir->func_name = "callee";
	lir->param_count = (uint32_t)params;
	lir->tmpvar_size = (uint32_t)params + 1;
}

/*
 * Make the bytecode of one call.  Every argument is temporary 1, which holds
 * the number that the caller was given; the result goes to temporary 0.
 */
static uint32_t
make_caller(
	uint8_t *code,
	bool thiscall,
	int count)
{
	uint32_t size;
	int i;

	size = 0;

	/* Starts with the operator, the destination and what is called. */
	code[size++] = thiscall ? OP_THISCALL : OP_CALL;
	code[size++] = 0;
	code[size++] = 0;
	if (thiscall) {
		code[size++] = 0;
		code[size++] = 1;
	}
	code[size++] = 0;
	code[size++] = 0;

	/* Appends the number of arguments and the arguments. */
	code[size++] = (uint8_t)count;
	for (i = 0; i < count; i++) {
		code[size++] = 0;
		code[size++] = 1;
	}

	/* The size of the bytecode. */
	return size;
}

/* Register the two functions and call them in a new VM. */
static int
run_call(
	bool thiscall,
	bool jit,
	int count)
{
	static uint8_t code[CODE_MAX];
	static struct lir_func lir[2];
	NoctConfig config;
	NoctVM *vm;
	NoctEnv *env;
	NoctValue callee;
	NoctValue caller;
	NoctValue arg[2];
	NoctValue ret;
	const char *message;
	const char *mode;
	char *param_names[2];
	bool compiled;
	bool ok;
	int value;

	mode = jit ? "jit" : "interpreter";

	noct_set_default_config(&config);
	config.jit_enable = jit;
	if (!noct_create_vm(&vm, &env, &config)) {
		fprintf(stderr, "cannot create a VM\n");
		return 1;
	}

	/* Builds the called function, then the calling one. */
	make_callee(&lir[0], count);
	param_names[0] = "f";
	param_names[1] = "x";
	lir[1].file_name = "arg-count";
	lir[1].func_name = "caller";
	lir[1].param_count = 2;
	lir[1].param_name[0] = param_names[0];
	lir[1].param_name[1] = param_names[1];
	lir[1].tmpvar_size = 3;
	lir[1].bytecode = code;
	lir[1].bytecode_size = make_caller(code, thiscall, count);

	/* Registers both of them. */
	if (!noct_register_bytecode(env, (uint8_t *)lir, (uint32_t)sizeof(lir))) {
		noct_get_error_message(env, &message);
		fprintf(stderr, "cannot register: %s\n", message);
		return 1;
	}

	/* Takes the functions to see how the call is run. */
	if (!noct_get_global(env, "callee", &callee) ||
	    !noct_get_global(env, "caller", &caller) ||
	    !noct_make_int(env, &arg[1], SEVEN)) {
		fprintf(stderr, "cannot prepare the call\n");
		return 1;
	}
	arg[0] = callee;

	compiled = false;
#if defined(NOCT_USE_JIT)
	compiled = caller.val.func->jit_code != NULL;
#endif

	/* A call that the JIT can compile must not fall back. */
	if (jit && count <= NOCT_ARG_MAX && !compiled) {
		fprintf(stderr, "%s %s %d: not compiled\n",
			thiscall ? "thiscall" : "call", mode, count);
		return 1;
	}
	if (jit && count > NOCT_ARG_MAX && compiled) {
		fprintf(stderr, "%s %s %d: compiled\n",
			thiscall ? "thiscall" : "call", mode, count);
		return 1;
	}

	ok = noct_enter_vm(env, "caller", 2, arg, &ret);
	message = "";
	if (!ok)
		noct_get_error_message(env, &message);
	printf("%s %s %d: %s\n",
	       thiscall ? "thiscall" : "call", mode, count, ok ? "ran" : message);

	/* A call with too many arguments is broken bytecode. */
	if (count > NOCT_ARG_MAX) {
		if (ok || strcmp(message, "Broken bytecode.") != 0)
			return 1;
		noct_destroy_vm(vm);
		return 0;
	}

	/* A call with up to NOCT_ARG_MAX arguments returns the first one. */
	if (!ok)
		return 1;
	if (count > 0 &&
	    (!noct_get_int(env, &ret, &value) || value != SEVEN))
		return 1;
	noct_destroy_vm(vm);

	/* The call did what it has to. */
	return 0;
}
