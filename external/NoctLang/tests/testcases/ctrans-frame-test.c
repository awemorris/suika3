/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * Checks the frame size reserved by functions translated to C.
 *
 * Linked with the C source generated from ctrans-frame.noct.
 */

#include <noct/noct.h>
#include <noct/executor.h>
#include <stdio.h>
#include <string.h>

/* Slots available in one frame. */
#define FRAME_SLOTS	128

/* Slots reserved by the native caller of a translated function. */
#define GUARD_SLOTS	40

/* Number of frame checks which failed. */
static int failures;

/* Compares the size of the current frame with the expected one. */
static void
check_size(
	NoctEnv *env,
	const char *where,
	uint32_t expected)
{
	uint32_t size;

	size = 0;
	if (!noct_get_tmpvar_size(env, &size) || size != expected) {
		printf("%s: %u slots, expected %u\n", where, (unsigned int)size, (unsigned int)expected);
		failures++;
	}
}

/*
 * guard(f, n): calls f(n) and returns 1 when it succeeded, or 0.
 *
 * The frame of this function must be the same before and after the call.
 */
static bool
cfunc_guard(
	NoctEnv *env)
{
	NoctValue func_value;
	NoctValue arg;
	NoctValue ret;
	NoctValue slot;
	NoctFunc *func;
	uint32_t i;
	bool ok;

	memset(&func_value, 0, sizeof(func_value));
	memset(&arg, 0, sizeof(arg));
	memset(&ret, 0, sizeof(ret));
	if (!noct_pin_local(env, 3, &func_value, &arg, &ret))
		return false;

	/* A native function starts with its parameters and one more slot. */
	check_size(env, "guard entry", 3);
	if (!noct_get_arg_check_func(env, 0, &func_value, &func))
		return false;
	if (!noct_get_arg(env, 1, &arg))
		return false;

	/* The added slots are cleared, whatever an earlier call left there. */
	if (!noct_ex_reserve_tmpvar_helper(env, GUARD_SLOTS))
		return false;
	check_size(env, "guard grown", GUARD_SLOTS);
	for (i = 3; i < GUARD_SLOTS; i++) {
		if (!noct_get_arg(env, i, &slot))
			return false;
		if (slot.type != 0 || slot.val.l != 0) {
			printf("slot %u is not clear\n", (unsigned int)i);
			failures++;
		}
	}

	/* A smaller request keeps the frame, and an excessive one fails. */
	if (!noct_ex_reserve_tmpvar_helper(env, 1))
		return false;
	check_size(env, "guard not shrunk", GUARD_SLOTS);
	if (noct_ex_reserve_tmpvar_helper(env, FRAME_SLOTS + 1)) {
		printf("an excessive frame was accepted\n");
		failures++;
	}
	check_size(env, "guard after rejection", GUARD_SLOTS);

	/* Calls the translated function, which may fail or return early. */
	ok = noct_call(env, func, 1, &arg, &ret);
	check_size(env, "guard after call", GUARD_SLOTS);

	if (!noct_set_return_make_int(env, &ret, ok ? 1 : 0))
		return false;

	noct_unpin_local(env, 3, &func_value, &arg, &ret);
	return true;
}

int
main(void)
{
	NoctVM *vm;
	NoctEnv *env;
	NoctConfig config;
	NoctValue arg;
	NoctValue ret;
	const char *param[] = {"f", "n"};
	const char *s;

	noct_set_default_config(&config);
	if (!noct_create_vm(&vm, &env, &config))
		return 1;
	if (!noct_register_cfunc(env, "guard", 2, param, cfunc_guard, NULL))
		return 1;
	if (!init_aot_code(env))
		return 1;

	/* A failure directly below the outermost frame. */
	if (!noct_make_int(env, &arg, 10))
		return 1;
	if (noct_enter_vm(env, "fail", 1, &arg, &ret)) {
		printf("fail() succeeded\n");
		failures++;
	}
	check_size(env, "outermost after failure", FRAME_SLOTS);

	/* Failures and early returns below native and translated frames. */
	if (!noct_enter_vm(env, "main", 0, NULL, &ret)) {
		if (noct_get_error_message(env, &s))
			printf("Error: %s\n", s);
		return 1;
	}
	check_size(env, "outermost after success", FRAME_SLOTS);
	if (!noct_get_string(env, &ret, &s))
		return 1;
	if (strcmp(s, "n10ested") != 0) {
		printf("main() returned %s\n", s);
		failures++;
	}

	if (!noct_destroy_vm(vm))
		return 1;

	return failures == 0 ? 0 : 1;
}
