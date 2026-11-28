/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * NoctVM Public Interface
 */

#include <noct/noct.h>
#include "runtime.h"
#include "jit.h"
#include "objectmodel.h"

#include <stdio.h>
#include <stdarg.h>
#include <limits.h>
#include <assert.h>

/*
 * The largest string noct_make_string_format() will format. A guard against
 * a vsnprintf that reports failure the old way (a negative return) for a
 * reason other than truncation, which would otherwise grow the buffer forever.
 */
#define MAKE_STRING_FORMAT_MAX		(64 * 1024 * 1024)

/*
 * Initializes a NoctConfig structure with default VM settings.
 */
NOCT_DLL
void
noct_set_default_config(
	NoctConfig *config)
{
	/* Clears all fields before applying default settings. */
	memset(config, 0, sizeof(NoctConfig));

	/* Sets default execution, optimization, and debug-info options. */
	config->jit_enable             = true;
	config->optimize_level         = 1;
	config->line_info              = true;
	config->simd_info              = false;

	/* Sets the default JIT code buffer size when JIT is enabled. */
#if defined(NOCT_USE_JIT)
	config->jit_code_size          = JIT_CODE_MAX;
#else
	config->jit_code_size          = 0;
#endif

	/* Sets default generational GC thresholds and heap sizes. */
	config->gc_nursery_size        = RT_GC_DEFAULT_NURSERY_SIZE;
	config->gc_graduate_size       = RT_GC_DEFAULT_GRADUATE_SIZE;
	config->gc_tenure_size         = RT_GC_DEFAULT_TENURE_SIZE;
	config->gc_lop_threshold       = RT_GC_DEFAULT_LOP_THRESHOLD;
	config->gc_promotion_threshold = RT_GC_DEFAULT_PROMOTION_THRESHOLD;
}

/*
 * Creates a Noct VM instance and its default execution environment.
 */
NOCT_DLL
bool
noct_create_vm(
	NoctVM **vm,
	NoctEnv **default_env,
	NoctConfig *config)
{
	bool ok;

	assert(vm != NULL);
	assert(default_env != NULL);

	/* Creates the underlying runtime VM and default environment. */
	ok = rt_create_vm(vm, default_env, config);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Destroys a Noct VM instance and releases its resources.
 */
NOCT_DLL
bool
noct_destroy_vm(
	NoctVM *vm)
{
	bool ok;

	assert(vm != NULL);

	/* Tears down the underlying runtime VM. */
	ok = rt_destroy_vm(vm);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Compiles and registers Noct source code in the VM.
 */
NOCT_DLL
bool
noct_register_source(
	NoctEnv *env,
	const char *file_name,
	const char *source_text)
{
	bool ok;

	assert(env != NULL);
	assert(file_name != NULL);
	assert(source_text != NULL);

	/* Registers and compiles the source text through the runtime. */
	ok = rt_register_source(env, file_name, source_text);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Loads and registers compiled Noct bytecode in the VM.
 */
NOCT_DLL
bool
noct_register_bytecode(
	NoctEnv *env,
	uint8_t *data,
	uint32_t size)
{
	bool ok;

	assert(env != NULL);
	assert(size > 0);
	assert(data != NULL);

	/* Registers the bytecode buffer through the runtime. */
	ok = rt_register_bytecode(env, size, data);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Registers a native C function with the Noct VM.
 */
NOCT_DLL
bool
noct_register_cfunc(
	NoctEnv *env,
	const char *name,
	size_t param_count,
	const char *param_name[],
	bool (*cfunc)(NoctEnv *env),
	NoctFunc **ret_func)
{
	bool ok;

	assert(env != NULL);
	assert(name != NULL);
	assert(cfunc != NULL);

	/* Registers the C function binding in the runtime. */
	ok = rt_register_cfunc(env, name, param_count, param_name, cfunc, ret_func);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

#if defined(NOCT_USE_MULTITHREAD)
/*
 * Creates a new thread-local execution environment linked to an existing one.
 */
NOCT_DLL
bool
noct_create_thread_env(
	NoctEnv *prev_env,
	NoctEnv **new_env)
{
	bool ok;

	assert(prev_env != NULL);
	assert(new_env != NULL);

	/* Allocates and initializes a new thread environment. */
	ok = rt_create_thread_env(prev_env, new_env);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Attaches the current OS thread to a Noct execution environment.
 */
NOCT_DLL
void
noct_attach_thread_env(
	NoctEnv *env)
{
	assert(env != NULL);

	/* Attaches the thread environment in the runtime. */
	rt_attach_thread_env(env);
}

/*
 * Releases a thread-local Noct execution environment.
 */
NOCT_DLL
void
noct_release_thread_env(
	NoctEnv *env)
{
	assert(env != NULL);

	/* Releases the thread environment in the runtime. */
	rt_release_thread_env(env);
}

/*
 * Detaches the current OS thread from a Noct execution environment.
 */
NOCT_DLL
void
noct_detach_thread_env(
	NoctEnv *env)
{
	assert(env != NULL);

	/* Detaches the thread environment in the runtime. */
	rt_detach_thread_env(env);
}
#endif

/*
 * Marks entry into a blocking native region for GC safepoint coordination.
 */
NOCT_DLL
void
noct_enter_blocking(
	NoctEnv *env)
{
	assert(env != NULL);

	/* Notifies the object model that this thread is entering a blocking call. */
	om_enter_blocking(env);
}

/*
 * Marks exit from a blocking native region for GC safepoint coordination.
 */
NOCT_DLL
void
noct_leave_blocking(
	NoctEnv *env)
{
	assert(env != NULL);

	/* Notifies the object model that this thread has left the blocking call. */
	om_leave_blocking(env);
}

/*
 * Calls a named Noct function from C.
 */
NOCT_DLL
bool
noct_enter_vm(
	NoctEnv *env,
	const char *func_name,
	uint32_t arg_count,
	NoctValue *arg,
	NoctValue *ret)
{
	bool ok;

	assert(env != NULL);
	assert(func_name != NULL);

	/* Invokes the named function through the runtime. */
	ok = rt_call_with_name(env, func_name, arg_count, arg, ret);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Retrieves the source file name associated with the last VM error.
 */
NOCT_DLL
bool
noct_get_error_file(
	NoctEnv *env,
	const char **msg)
{
	assert(env != NULL);
	assert(msg != NULL);

	/* Reads the recorded error file name from the runtime. */
	*msg = rt_get_error_file(env);

	/* Succeeded. */
	return true;
}

/*
 * Retrieves the source line number associated with the last VM error.
 */
NOCT_DLL
bool
noct_get_error_line(
	NoctEnv *env,
	int *line)
{
	assert(env != NULL);
	assert(line != NULL);

	/* Reads the recorded error line number from the runtime. */
	*line = rt_get_error_line(env);

	/* Succeeded. */
	return true;
}

/*
 * Retrieves the error message string associated with the last VM error.
 */
NOCT_DLL
bool
noct_get_error_message(
	NoctEnv *env,
	const char **msg)
{
	assert(env != NULL);
	assert(msg != NULL);

	/* Reads the recorded error message from the runtime. */
	*msg = rt_get_error_message(env);

	/* Succeeded. */
	return true;
}

/*
 * Calls a Noct function handle from C.
 */
NOCT_DLL
bool
noct_call(
	NoctEnv *env,
	NoctFunc *func,
	uint32_t arg_count,
	NoctValue *arg,
	NoctValue *ret)
{
	bool ok;

	assert(env != NULL);
	assert(func != NULL);

	/* Invokes the function handle through the runtime. */
	ok = rt_call(env, func, arg_count, arg, ret);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Stores a 32-bit signed integer into a NoctValue.
 */
NOCT_DLL
bool
noct_make_int(
	NoctEnv *env,
	NoctValue *val,
	int i)
{
	UNUSED_PARAMETER(env);

	assert(env != NULL);
	assert(val != NULL);

	/* Sets the value tag and 32-bit integer payload. */
	val->type = NOCT_VALUE_INT;
	val->val.i = i;

	/* Succeeded. */
	return true;
}

/*
 * Stores a 64-bit signed integer into a NoctValue.
 */
NOCT_DLL
bool
noct_make_long(
	NoctEnv *env,
	NoctValue *val,
	int64_t l)
{
	UNUSED_PARAMETER(env);

	assert(env != NULL);
	assert(val != NULL);

	/* Sets the value tag and 64-bit integer payload. */
	val->type = NOCT_VALUE_LONG;
	val->val.l = l;

	/* Succeeded. */
	return true;
}

/*
 * Stores a size_t into a NoctValue as int when it fits, or long otherwise.
 */
NOCT_DLL
bool
noct_make_int_long(
	NoctEnv *env,
	NoctValue *val,
	size_t i)
{
	UNUSED_PARAMETER(env);

	assert(env != NULL);
	assert(val != NULL);

	/* Chooses int or long representation depending on INT_MAX range. */
	if (i > INT_MAX) {
		val->type = NOCT_VALUE_LONG;
		val->val.l = (int64_t)(uint64_t)i;
	} else {
		val->type = NOCT_VALUE_INT;
		val->val.i = (int32_t)(uint32_t)i;
	}

	/* Succeeded. */
	return true;
}

/*
 * Stores a 32-bit floating-point number into a NoctValue.
 */
NOCT_DLL
bool
noct_make_float(
	NoctEnv *env,
	NoctValue *val,
	float f)
{
	UNUSED_PARAMETER(env);

	assert(env != NULL);
	assert(val != NULL);

	/* Sets the value tag and float payload. */
	val->type = NOCT_VALUE_FLOAT;
	val->val.f = f;

	/* Succeeded. */
	return true;
}

/*
 * Stores a 64-bit floating-point number into a NoctValue.
 */
NOCT_DLL
bool
noct_make_double(
	NoctEnv *env,
	NoctValue *val,
	double lf)
{
	UNUSED_PARAMETER(env);

	assert(env != NULL);
	assert(val != NULL);

	/* Sets the value tag and double payload. */
	val->type = NOCT_VALUE_DOUBLE;
	val->val.lf = lf;

	/* Succeeded. */
	return true;
}

/*
 * Creates a Noct string value from a C string.
 */
NOCT_DLL
bool
noct_make_string(
	NoctEnv *env,
	NoctValue *val,
	const char *data)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);
	assert(data != NULL);

	/* Allocates and initializes the string in the runtime. */
	ok = rt_make_string(env, val, data);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Computes the hash of a C string using the VM string hash function.
 */
NOCT_DLL
uint32_t
noct_string_hash(
	const char *s)
{
	uint32_t hash;

	/* Computes the hash using the runtime string hash helper. */
	hash = rt_string_hash(s);

	/* Succeeded: returns the computed string hash. */
	return hash;
}

/*
 * Creates an empty Noct array value.
 */
NOCT_DLL
bool
noct_make_empty_array(
	NoctEnv *env,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);

	/* Allocates an empty array through the runtime. */
	ok = rt_make_empty_array(env, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Creates an empty Noct dictionary value.
 */
NOCT_DLL
bool
noct_make_empty_dict(
	NoctEnv *env,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);

	/* Allocates an empty dictionary through the runtime. */
	ok = rt_make_empty_dict(env, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Creates a Noct packed buffer value.
 */
NOCT_DLL
bool
noct_make_packed(
	NoctEnv *env,
	NoctValue *val,
	int type,
	size_t size,
	size_t elem_size,
	void *preallocated,
	void *native_pointer,
	void (*native_finalizer)(void *native_pointer))
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);
	assert(size > 0);
	assert(elem_size > 0);

	/* Allocates and initializes the packed object through the runtime. */
	ok = rt_make_packed(env,
			    val,
			    type,
			    size,
			    elem_size,
			    preallocated,
			    native_pointer,
			    native_finalizer);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Retrieves the native pointer and finalizer attached to a packed value.
 */
NOCT_DLL
bool
noct_get_packed_native_pointer(
	NoctEnv *env,
	NoctValue *packed,
	void **native_pointer,
	void (**native_finalizer)(void *native_pointer))
{
	bool ok;

	assert(env != NULL);
	assert(packed != NULL);
	assert(native_pointer != NULL);
	assert(native_finalizer != NULL);

	/* Rejects non-packed values. */
	if (packed->type != NOCT_VALUE_PACKED) {
		rt_error(env, N_TR("Not a packed."));
		return false;
	}

	/* Queries the packed object's native pointer and finalizer. */
	ok = rt_get_packed_native_pointer(env,
					  packed,
					  native_pointer,
					  native_finalizer);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Runs the finalizer of a packed value and releases its native resource.
 */
NOCT_DLL
bool
noct_finalize_packed(
	NoctEnv *env,
	NoctValue *packed)
{
	bool ok;

	assert(env != NULL);
	assert(packed != NULL);

	/* Rejects non-packed values. */
	if (packed->type != NOCT_VALUE_PACKED) {
		rt_error(env, N_TR("Not a packed."));
		return false;
	}

	/* Finalizes the packed object through the runtime. */
	ok = rt_finalize_packed(env, packed);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Retrieves the type tag of a NoctValue.
 */
NOCT_DLL
bool
noct_get_value_type(
	NoctEnv *env,
	NoctValue *val,
	int *type)
{
	UNUSED_PARAMETER(env);

	assert(env != NULL);
	assert(val != NULL);
	assert(type != NULL);

	/* Stores the value's type tag. */
	*type = val->type;

	/* Succeeded. */
	return true;
}

/*
 * Extracts a 32-bit signed integer from a NoctValue.
 */
NOCT_DLL
bool
noct_get_int(
	NoctEnv *env,
	NoctValue *val,
	int *i)
{
	assert(env != NULL);
	assert(val != NULL);
	assert(i != NULL);

	/* Rejects values that are not 32-bit integers. */
	if (val->type != NOCT_VALUE_INT) {
		rt_error(env, N_TR("Value is not an int."));
		return false;
	}

	/* Stores the integer payload. */
	*i = val->val.i;

	/* Succeeded. */
	return true;
}

/*
 * Extracts a 64-bit signed integer from a NoctValue.
 */
NOCT_DLL
bool
noct_get_long(
	NoctEnv *env,
	NoctValue *val,
	int64_t *l)
{
	assert(env != NULL);
	assert(val != NULL);
	assert(l != NULL);

	/* Rejects values that are not 64-bit integers. */
	if (val->type != NOCT_VALUE_LONG) {
		rt_error(env, N_TR("Value is not a long."));
		return false;
	}

	/* Stores the long payload. */
	*l = val->val.l;

	/* Succeeded. */
	return true;
}

/*
 * Extracts an integer NoctValue as a size_t.
 */
NOCT_DLL
bool
noct_get_size_t(
	NoctEnv *env,
	NoctValue *val,
	size_t *s)
{
	/* Converts int or long payloads to size_t, or reports an error. */
	if (val->type == NOCT_VALUE_INT) {
		*s = (size_t)(uint32_t)val->val.i;
	} else if (val->type == NOCT_VALUE_LONG) {
		*s = (size_t)(uint64_t)val->val.l;
	} else {
		rt_error(env, N_TR("Value is not an integer."));
	}

	/* Succeeded. */
	return true;
}

/*
 * Extracts a 32-bit floating-point number from a NoctValue.
 */
NOCT_DLL
bool
noct_get_float(
	NoctEnv *env,
	NoctValue *val,
	float *f)
{
	assert(env != NULL);
	assert(val != NULL);
	assert(f != NULL);

	/* Rejects values that are not 32-bit floats. */
	if (val->type != NOCT_VALUE_FLOAT) {
		rt_error(env, N_TR("Value is not a float."));
		return false;
	}

	/* Stores the float payload. */
	*f = val->val.f;

	/* Succeeded. */
	return true;
}

/*
 * Extracts a 64-bit floating-point number from a NoctValue.
 */
NOCT_DLL
bool
noct_get_double(
	NoctEnv *env,
	NoctValue *val,
	double *lf)
{
	assert(env != NULL);
	assert(val != NULL);
	assert(lf != NULL);

	/* Rejects values that are not 64-bit doubles. */
	if (val->type != NOCT_VALUE_DOUBLE) {
		rt_error(env, N_TR("Value is not a float."));
		return false;
	}

	/* Stores the double payload. */
	*lf = val->val.lf;

	/* Succeeded. */
	return true;
}

/*
 * Retrieves the byte length of a string NoctValue.
 */
NOCT_DLL
bool
noct_get_string_len(
	NoctEnv *env,
	NoctValue *val,
	size_t *len)
{
	assert(env != NULL);
	assert(val != NULL);
	assert(len != NULL);

	/* Rejects non-string values. */
	if (val->type != NOCT_VALUE_STRING) {
		rt_error(env, N_TR("Value is not a string."));
		return false;
	}

	/* Stores the string length. */
	*len = val->val.str->len;

	/* Succeeded. */
	return true;
}

/*
 * Retrieves the C string pointer of a string NoctValue.
 */
NOCT_DLL
bool
noct_get_string(
	NoctEnv *env,
	NoctValue *val,
	const char **s)
{
	assert(env != NULL);
	assert(val != NULL);

	/* Rejects non-string values. */
	if (val->type != NOCT_VALUE_STRING) {
		rt_error(env, N_TR("Value is not a string."));
		return false;
	}

	/* Stores the string data pointer. */
	*s = val->val.str->data;

	/* Succeeded. */
	return true;
}

/*
 * Extracts a function handle from a NoctValue.
 */
NOCT_DLL
bool
noct_get_func(
	NoctEnv *env,
	NoctValue *val,
	NoctFunc **f)
{
	assert(env != NULL);
	assert(val != NULL);
	assert(f != NULL);

	/* Rejects non-function values. */
	if (val->type != NOCT_VALUE_FUNC) {
		rt_error(env, N_TR("Value is not a function."));
		return false;
	}

	/* Stores the function pointer. */
	*f = val->val.func;

	/* Succeeded. */
	return true;
}

/*
 * Retrieves the number of elements in an array NoctValue.
 */
NOCT_DLL
bool
noct_get_array_size(
	NoctEnv *env,
	NoctValue *val,
	size_t *size)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);
	assert(size != NULL);

	/* Rejects non-array values. */
	if (val->type != NOCT_VALUE_ARRAY) {
		rt_error(env, N_TR("Value is not an array."));
		return false;
	}

	/* Queries the array length through the runtime. */
	ok = rt_get_array_size(env, val, size);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Reads an element from an array NoctValue by index.
 */
NOCT_DLL
bool
noct_get_array_elem(
	NoctEnv *env,
	NoctValue *array,
	size_t index,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(array != NULL);
	assert(val != NULL);

	/* Rejects non-array values. */
	if (array->type != NOCT_VALUE_ARRAY) {
		rt_error(env, N_TR("Value is not an array."));
		return false;
	}

	/* Reads the array element through the runtime. */
	ok = rt_get_array_elem(env, array, index, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Writes an element into an array NoctValue at the given index.
 */
NOCT_DLL
bool
noct_set_array_elem(
	NoctEnv *env,
	NoctValue *array,
	size_t index,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(array != NULL);
	assert(val != NULL);

	/* Rejects non-array values. */
	if (array->type != NOCT_VALUE_ARRAY) {
		rt_error(env, N_TR("Not an array."));
		return false;
	}

	/* Writes the array element through the runtime. */
	ok = rt_set_array_elem(env, array, index, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Resizes an array NoctValue to the specified element count.
 */
NOCT_DLL
bool
noct_resize_array(
	NoctEnv *env,
	NoctValue *array,
	size_t size)
{
	bool ok;

	assert(env != NULL);
	assert(array != NULL);

	/* Rejects non-array values. */
	if (array->type != NOCT_VALUE_ARRAY) {
		rt_error(env, N_TR("Not an array."));
		return false;
	}

	/* Resizes the array through the runtime. */
	ok = rt_resize_array(env, array, size);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Creates a shallow copy of an array NoctValue.
 */
NOCT_DLL
bool
noct_make_array_copy(
	NoctEnv *env,
	NoctValue *dst,
	NoctValue *src)
{
	bool ok;

	assert(env != NULL);
	assert(dst != NULL);
	assert(src != NULL);

	/* Rejects non-array source values. */
	if (src->type != NOCT_VALUE_ARRAY) {
		rt_error(env, N_TR("Not an array."));
		return false;
	}

	/* Copies the source array and invalidates dst if copying fails. */
	dst->type = NOCT_VALUE_ARRAY;
	ok = rt_make_array_copy(env, dst, src);
	if (!ok) {
		dst->type = NOCT_VALUE_INT;
		return false;
	}

	/* Succeeded. */
	return true;
}

/*
 * Retrieves the number of active entries in a dictionary NoctValue.
 */
NOCT_DLL
bool
noct_get_dict_size(
	NoctEnv *env,
	NoctValue *dict,
	size_t *size)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(size != NULL);

	/* Rejects non-dictionary values. */
	if (dict->type != NOCT_VALUE_DICT) {
		rt_error(env, N_TR("Not a dictionary."));
		return false;
	}

	/* Queries the dictionary entry count through the runtime. */
	ok = rt_get_dict_size(env, dict, size);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Reads a dictionary key-value pair by traversal index.
 */
NOCT_DLL
bool
noct_get_dict_by_index(
	NoctEnv *env,
	NoctValue *dict,
	size_t index,
	NoctValue *key,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);

	/* Rejects non-dictionary values. */
	if (dict->type != NOCT_VALUE_DICT) {
		rt_error(env, N_TR("Not a dictionary."));
		return false;
	}

	/* Loads the key and value at the traversal index. */
	ok = rt_get_dict_by_index(env, dict, index, key, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Checks whether a key exists in a dictionary NoctValue.
 */
NOCT_DLL
bool
noct_check_dict_key(
	NoctEnv *env,
	NoctValue *dict,
	NoctValue *key,
	bool *ret)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(ret != NULL);

	/* Rejects non-dictionary values. */
	if (dict->type != NOCT_VALUE_DICT) {
		rt_error(env, N_TR("Not a dictionary."));
		return false;
	}

	/* Searches for the key in the dictionary. */
	ok = rt_check_dict_key(env, dict, key, ret);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Checks whether a C-string key exists in a dictionary NoctValue.
 */
NOCT_DLL
bool
noct_check_dict_key_cstr(
	NoctEnv *env,
	NoctValue *dict,
	const char *key,
	bool *ret)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(ret != NULL);

	/* Rejects non-dictionary values. */
	if (dict->type != NOCT_VALUE_DICT) {
		rt_error(env, N_TR("Not a dictionary."));
		return false;
	}

	/* Searches for the C-string key in the dictionary. */
	ok = rt_check_dict_key_cstr(env, dict, key, ret);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Reads a value from a dictionary NoctValue by NoctValue key.
 */
NOCT_DLL
bool
noct_get_dict_elem(
	NoctEnv *env,
	NoctValue *dict,
	NoctValue *key,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(val != NULL);

	/* Rejects non-dictionary values. */
	if (dict->type != NOCT_VALUE_DICT) {
		rt_error(env, N_TR("Not a dictionary."));
		return false;
	}

	/* Reads the dictionary entry through the runtime. */
	ok = rt_get_dict_elem(env, dict, key, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Reads a value from a dictionary NoctValue by C-string key.
 */
NOCT_DLL
bool
noct_get_dict_elem_cstr(
	NoctEnv *env,
	NoctValue *dict,
	const char *key,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(val != NULL);

	/* Rejects non-dictionary values. */
	if (dict->type != NOCT_VALUE_DICT) {
		rt_error(env, N_TR("Not a dictionary."));
		return false;
	}

	/* Reads the dictionary entry through the runtime. */
	ok = rt_get_dict_elem_cstr(env, dict, key, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Writes a key-value pair into a dictionary NoctValue.
 */
NOCT_DLL
bool
noct_set_dict_elem(
	NoctEnv *env,
	NoctValue *dict,
	NoctValue *key,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(val != NULL);

	/* Rejects non-dictionary values. */
	if (dict->type != NOCT_VALUE_DICT) {
		rt_error(env, N_TR("Not a dictionary."));
		return false;
	}

	/* Writes the dictionary entry through the runtime. */
	ok = rt_set_dict_elem(env, dict, key, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Writes a key-value pair into a dictionary NoctValue using a C-string key.
 */
NOCT_DLL
bool
noct_set_dict_elem_cstr(
	NoctEnv *env,
	NoctValue *dict,
	const char *key,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(val != NULL);

	/* Rejects non-dictionary values. */
	if (dict->type != NOCT_VALUE_DICT) {
		rt_error(env, N_TR("Not a dictionary."));
		return false;
	}

	/* Writes the dictionary entry through the runtime. */
	ok = rt_set_dict_elem_cstr(env, dict, key, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Removes an entry from a dictionary NoctValue by NoctValue key.
 */
NOCT_DLL
bool
noct_remove_dict_elem(
	NoctEnv *env,
	NoctValue *dict,
	NoctValue *key)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);

	/* Rejects non-dictionary values. */
	if (dict->type != NOCT_VALUE_DICT) {
		rt_error(env, N_TR("Not a dictionary."));
		return false;
	}

	/* Erases the dictionary entry through the runtime. */
	ok = rt_remove_dict_elem(env, dict, key);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Removes an entry from a dictionary NoctValue by C-string key.
 */
NOCT_DLL
bool
noct_remove_dict_elem_cstr(
	NoctEnv *env,
	NoctValue *dict,
	const char *key)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);

	/* Rejects non-dictionary values. */
	if (dict->type != NOCT_VALUE_DICT) {
		rt_error(env, N_TR("Not a dictionary."));
		return false;
	}

	/* Erases the dictionary entry through the runtime. */
	ok = rt_remove_dict_elem_cstr(env, dict, key);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Creates a shallow copy of a dictionary NoctValue.
 */
NOCT_DLL
bool
noct_make_dict_copy(
	NoctEnv *env,
	NoctValue *dst,
	NoctValue *src)
{
	bool ok;

	assert(env != NULL);
	assert(dst != NULL);
	assert(src != NULL);

	/* Rejects non-dictionary source values. */
	if (src->type != NOCT_VALUE_DICT) {
		rt_error(env, N_TR("Not a dictionary."));
		return false;
	}

	/* Copies the source dictionary and invalidates dst if copying fails. */
	dst->type = NOCT_VALUE_DICT;
	ok = rt_make_dict_copy(env, dst, src);
	if (!ok) {
		dst->type = NOCT_VALUE_INT;
		return false;
	}

	/* Succeeded. */
	return true;
}

/*
 * Merges two dictionaries into a destination NoctValue.
 */
NOCT_DLL
bool
noct_merge_dict(
	NoctEnv *env,
	NoctValue *dst,
	NoctValue *src1,
	NoctValue *src2)
{
	bool ok;

	assert(env != NULL);
	assert(dst != NULL);
	assert(src1 != NULL);
	assert(src2 != NULL);

	/* Rejects inputs unless both sources are dictionaries. */
	if (src1->type != NOCT_VALUE_DICT ||
	    src2->type != NOCT_VALUE_DICT) {
		rt_error(env, N_TR("Not a dictionary."));
		return false;
	}

	/* Merges the two dictionaries through the runtime. */
	ok = rt_merge_dict(env, dst, src1, src2);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Attaches a native pointer and optional finalizer to a dictionary NoctValue.
 */
NOCT_DLL
bool
noct_set_dict_native_pointer(
	NoctEnv *env,
	NoctValue *dict,
	void *native_pointer,
	void (*native_finalizer)(void *native_pointer))
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);

	/* Rejects non-dictionary values. */
	if (dict->type != NOCT_VALUE_DICT) {
		rt_error(env, N_TR("Not a dictionary."));
		return false;
	}

	/* Associates the native pointer and finalizer with the dictionary. */
	ok = rt_set_dict_native_pointer(env, dict, native_pointer, native_finalizer);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Retrieves the native pointer and finalizer attached to a dictionary NoctValue.
 */
NOCT_DLL
bool
noct_get_dict_native_pointer(
	NoctEnv *env,
	NoctValue *dict,
	void **native_pointer,
	void (**native_finalizer)(void *native_pointer))
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);

	/* Rejects non-dictionary values. */
	if (dict->type != NOCT_VALUE_DICT) {
		rt_error(env, N_TR("Not a dictionary."));
		return false;
	}

	/* Queries the dictionary's native pointer and finalizer. */
	ok = rt_get_dict_native_pointer(env, dict, native_pointer, native_finalizer);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Retrieves the element type of a packed NoctValue.
 */
NOCT_DLL
bool
noct_get_packed_type(
	NoctEnv *env,
	NoctValue *packed,
	int *type)
{
	bool ok;

	assert(env != NULL);
	assert(packed != NULL);
	assert(type != NULL);

	/* Rejects non-packed values. */
	if (packed->type != NOCT_VALUE_PACKED) {
		rt_error(env, N_TR("Not a packed."));
		return false;
	}

	/* Queries the packed element type through the runtime. */
	ok = rt_get_packed_type(env, packed, type);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Retrieves the element count of a packed NoctValue.
 */
NOCT_DLL
bool
noct_get_packed_size(
	NoctEnv *env,
	NoctValue *packed,
	size_t *size)
{
	bool ok;

	assert(env != NULL);
	assert(packed != NULL);
	assert(size != NULL);

	/* Rejects non-packed values. */
	if (packed->type != NOCT_VALUE_PACKED) {
		rt_error(env, N_TR("Not a packed."));
		return false;
	}

	/* Queries the packed element count through the runtime. */
	ok = rt_get_packed_size(env, packed, size);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Retrieves the raw buffer pointer of a mapped packed NoctValue.
 */
NOCT_DLL
bool
noct_get_packed_pointer(
	NoctEnv *env,
	NoctValue *packed,
	void **data)
{
	assert(env != NULL);
	assert(packed != NULL);
	assert(data != NULL);

	/* Rejects non-packed values. */
	if (packed->type != NOCT_VALUE_PACKED) {
		rt_error(env, N_TR("Not a packed."));
		return false;
	}

	/* Rejects packed values whose buffer has been unmapped or finalized. */
	if (packed->val.packed->packed_buffer == NULL) {
		rt_error(env, N_TR("Packed is unmapped."));
		return false;
	}

	/* Stores the backing buffer pointer. */
	*data = packed->val.packed->packed_buffer;

	/* Succeeded. */
	return true;
}

/*
 * Retrieves the parameter count of a NoctFunc.
 */
NOCT_DLL
bool
noct_get_func_param_count(
	NoctEnv *env,
	NoctFunc *f,
	size_t *size)
{
	assert(env != NULL);
	assert(f != NULL);
	assert(size != NULL);

	/* Stores the declared parameter count. */
	*size = f->param_count;

	/* Succeeded. */
	return true;
}

/*
 * Retrieves the temporary variable slot count of the current call frame.
 */
NOCT_DLL
bool
noct_get_tmpvar_size(
	NoctEnv *env,
	uint32_t *size)
{
	assert(env != NULL);

	/* Reports zero when the frame has no temporary slots. */
	if (env->frame->tmpvar_size == 0)
		*size = 0;
	else
		*size = env->frame->tmpvar_size;

	/* Succeeded. */
	return true;
}

/*
 * Copies multiple call arguments from the current frame into caller-provided pointers.
 */
NOCT_DLL
bool
noct_get_args(
	NoctEnv *env,
	uint32_t count,
	...)
{
	va_list ap;
	struct rt_value *val;
	uint32_t i;

	assert(env != NULL);
	assert(count <= env->frame->tmpvar_size);

	/* Reads each argument slot into the corresponding NoctValue pointer. */
	va_start(ap, count);
	for (i = 0; i < count; i++) {
		val = va_arg(ap, struct rt_value *);
		*val = env->frame->tmpvar[i];
	}
	va_end(ap);

	/* Succeeded. */
	return true;
}

/*
 * Copies a single call argument from the current frame by index.
 */
NOCT_DLL
bool
noct_get_arg(
	NoctEnv *env,
	uint32_t index,
	NoctValue *val)
{
	assert(env != NULL);
	assert(val != NULL);
	assert(index < env->frame->tmpvar_size);

	/* Copies the argument value from the frame's tmpvar array. */
	*val = env->frame->tmpvar[index];

	/* Succeeded. */
	return true;
}

/*
 * Stores the return value in the current call frame.
 */
NOCT_DLL
bool
noct_set_return(
	NoctEnv *env,
	NoctValue *val)
{
	assert(env != NULL);
	assert(val != NULL);

	/* Writes the return value into tmpvar[0] as required by the calling convention. */
	env->frame->tmpvar[0] = *val;

	/* Succeeded. */
	return true;
}

/*
 * Checks whether a global variable is defined in the VM.
 */
NOCT_DLL
bool
noct_check_global(
	NoctEnv *env,
	const char *name,
	bool *has_var)
{
	assert(env != NULL);
	assert(name != NULL);

	/* Queries the runtime global symbol table. */
	*has_var = rt_check_global(env, name);

	/* Succeeded. */
	return true;
}

/*
 * Reads a global variable from the VM.
 */
NOCT_DLL
bool
noct_get_global(
	NoctEnv *env,
	const char *name,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(name != NULL);
	assert(val != NULL);

	/* Reads the global variable through the runtime. */
	ok = rt_get_global(env, name, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Writes a global variable in the VM.
 */
NOCT_DLL
bool
noct_set_global(
	NoctEnv *env,
	const char *name,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(name != NULL);
	assert(val != NULL);

	/* Writes the global variable through the runtime. */
	ok = rt_set_global(env, name, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Pins a NoctValue as a global GC root.
 */
NOCT_DLL
bool
noct_pin_global(
	NoctEnv *env,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);

	/* Registers the value as a global root in the runtime. */
	ok = rt_pin_global(env, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Unpins a NoctValue from the global GC roots.
 */
NOCT_DLL
bool
noct_unpin_global(
	NoctEnv *env,
	struct rt_value *val)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);

	/* Removes the value from the global roots in the runtime. */
	ok = rt_unpin_global(env, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Pins one or more NoctValue pointers as local GC roots.
 */
NOCT_DLL
bool
noct_pin_local(
	NoctEnv *env,
	uint32_t count,
	...)
{
	va_list ap;
	uint32_t i;
	struct rt_value *val;
	bool ok;

	assert(env != NULL);
	assert(count > 0);

	/* Pins each caller-supplied local value pointer. */
	va_start(ap, count);
	for (i = 0; i < count; i++) {
		val = va_arg(ap, struct rt_value *);
		ok = rt_pin_local(env, val);
		if (!ok) {
			va_end(ap);
			return false;
		}
	}
	va_end(ap);

	/* Succeeded. */
	return true;
}

/*
 * Unpins one or more NoctValue pointers from the local GC roots.
 */
NOCT_DLL
bool
noct_unpin_local(
	NoctEnv *env,
	uint32_t count,
	...)
{
	va_list ap;
	uint32_t i;
	struct rt_value *val;
	bool ok;

	assert(env != NULL);
	assert(count > 0);

	/* Unpins each caller-supplied local value pointer. */
	va_start(ap, count);
	for (i = 0; i < count; i++) {
		val = va_arg(ap, struct rt_value *);
		ok = rt_unpin_local(env, val);
		if (!ok) {
			va_end(ap);
			return false;
		}
	}
	va_end(ap);

	/* Succeeded. */
	return true;
}

/*
 * Triggers a level-1 (fast nursery) garbage collection.
 */
NOCT_DLL
void
noct_fast_gc(
	NoctEnv *env)
{
	/* Runs a fast nursery collection. */
	rt_gc_level1_gc(env);
}

/*
 * Triggers a level-2 (full) garbage collection.
 */
NOCT_DLL
void
noct_full_gc(
	NoctEnv *env)
{
	/* Runs a full collection. */
	rt_gc_level2_gc(env);
}

/*
 * Triggers a level-3 (compacting) garbage collection.
 */
NOCT_DLL
void
noct_compact_gc(
	NoctEnv *env)
{
	/* Runs a compacting collection. */
	rt_gc_level3_gc(env);
}

/*
 * Retrieves the current heap usage in bytes.
 */
NOCT_DLL
bool
noct_get_heap_usage(
	NoctEnv *env,
	size_t *ret)
{
	UNUSED_PARAMETER(env);

	/* TODO: Report actual heap usage once tracked. */
	*ret = 0;

	/* Succeeded. */
	return true;
}

/*
 * Formats and records a VM runtime error message.
 */
NOCT_DLL
void
noct_error(
	NoctEnv *env,
	const char *msg,
	...)
{
	va_list ap;
	char tmp[1024];

	/* Formats the error message into a stack buffer. */
	va_start(ap, msg);
	vsnprintf(tmp, sizeof(tmp), msg, ap);
	va_end(ap);

	/* Reports the formatted message through the runtime. */
	rt_error(env, N_TR("%s"), tmp);
}

/*
 * Records an out-of-memory error in the VM.
 */
NOCT_DLL
void
noct_out_of_memory(
	NoctEnv *env)
{
	/* Reports the standard out-of-memory error. */
	noct_error(env, N_TR("Out-of-memory."));
}

/*
 * Convenience Functions
 */

/*
 * String
 */

/*
 * Formats a printf-style string and stores it as a Noct string value.
 */
NOCT_DLL
bool
noct_make_string_format(
	NoctEnv *env,
	NoctValue *val,
	const char *s,
	...)
{
	va_list ap;
	char stack_buf[1024];
	char *buf;
	size_t size;
	int len;
	bool ok;

	assert(env != NULL);
	assert(val != NULL);
	assert(s != NULL);

	/*
	 * Format into a buffer that grows until the result fits.
	 *
	 * This used to be a fixed 1KB buffer whose overflow was dropped in
	 * silence. Every string concatenation in the language arrives here
	 * (execution.c routes each "a" + "b" through this function), so a
	 * program building a string longer than 1023 bytes lost the tail
	 * with no error to say so.
	 *
	 * va_start is repeated per attempt rather than va_copy'd: va_copy
	 * is C99, and this VM is built for compilers older than that.
	 */
	buf = stack_buf;
	size = sizeof(stack_buf);
	for (;;) {
		/* Attempts formatting into the current buffer. */
		va_start(ap, s);
		len = vsnprintf(buf, size, s, ap);
		va_end(ap);

		/* Fits: len characters were written, plus a terminator. */
		if (len >= 0 && (size_t)len < size)
			break;

		/*
		 * Did not fit. A C99 vsnprintf returns the length it would
		 * have needed; an older one returns a negative value, so
		 * grow geometrically when there is no length to go on.
		 */
		if (len >= 0)
			size = (size_t)len + 1;
		else
			size *= 2;

		/* Frees any previous heap buffer before allocating a larger one. */
		if (buf != stack_buf)
			noct_free(buf);

		/* Rejects strings that exceed the formatting safety limit. */
		if (size > MAKE_STRING_FORMAT_MAX) {
			noct_error(env, N_TR("String is too long."));
			return false;
		}

		/* Allocates the larger formatting buffer. */
		buf = noct_malloc(size);
		if (buf == NULL) {
			noct_out_of_memory(env);
			return false;
		}
	}

	/* Creates the Noct string object from the formatted buffer. */
	ok = rt_make_string(env, val, buf);

	/* Releases the heap formatting buffer if one was allocated. */
	if (buf != stack_buf)
		noct_free(buf);

	/* Propagates string allocation failure. */
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Array Getters
 */

/*
 * Reads an array element and verifies that it is a 32-bit integer.
 */
NOCT_DLL
bool
noct_get_array_elem_check_int(
	NoctEnv *env,
	NoctValue *array,
	size_t index,
	NoctValue *val,
	int *i)
{
	int type;
	bool ok;

	assert(env != NULL);
	assert(array != NULL);
	assert(i != NULL);

	/* Reads the array element at the requested index. */
	ok = noct_get_array_elem(env, array, index, val);
	if (!ok)
		return false;

	/* Verifies that the element has int type. */
	ok = noct_get_value_type(env, val, &type);
	if (!ok)
		return false;
	if (type != NOCT_VALUE_INT) {
		rt_error(env, N_TR("Element %d is not an int."), index);
		return false;
	}

	/* Extracts the integer value. */
	*i = val->val.i;

	/* Succeeded. */
	return true;
}

/*
 * Reads an array element and verifies that it is a 64-bit integer.
 */
NOCT_DLL
bool
noct_get_array_elem_check_long(
	NoctEnv *env,
	NoctValue *array,
	size_t index,
	NoctValue *val,
	int64_t *l)
{
	int type;
	bool ok;

	assert(env != NULL);
	assert(array != NULL);
	assert(l != NULL);

	/* Reads the array element at the requested index. */
	ok = noct_get_array_elem(env, array, index, val);
	if (!ok)
		return false;

	/* Verifies that the element has long type. */
	ok = noct_get_value_type(env, val, &type);
	if (!ok)
		return false;
	if (type != NOCT_VALUE_LONG) {
		rt_error(env, N_TR("Element %d is not a long."), index);
		return false;
	}

	/* Extracts the long value. */
	*l = val->val.l;

	/* Succeeded. */
	return true;
}

/*
 * Reads an array element and verifies that it is a 32-bit float.
 */
NOCT_DLL
bool
noct_get_array_elem_check_float(
	NoctEnv *env,
	NoctValue *array,
	size_t index,
	NoctValue *val,
	float *f)
{
	int type;
	bool ok;

	assert(env != NULL);
	assert(array != NULL);
	assert(f != NULL);

	/* Reads the array element at the requested index. */
	ok = noct_get_array_elem(env, array, index, val);
	if (!ok)
		return false;

	/* Verifies that the element has float type. */
	ok = noct_get_value_type(env, val, &type);
	if (!ok)
		return false;
	if (type != NOCT_VALUE_FLOAT) {
		rt_error(env, N_TR("Element %d is not a float."), index);
		return false;
	}

	/* Extracts the float value. */
	*f = val->val.f;

	/* Succeeded. */
	return true;
}

/*
 * Reads an array element and verifies that it is a 64-bit double.
 */
NOCT_DLL
bool
noct_get_array_elem_check_double(
	NoctEnv *env,
	NoctValue *array,
	size_t index,
	NoctValue *val,
	double *lf)
{
	int type;
	bool ok;

	assert(env != NULL);
	assert(array != NULL);
	assert(lf != NULL);

	/* Reads the array element at the requested index. */
	ok = noct_get_array_elem(env, array, index, val);
	if (!ok)
		return false;

	/* Verifies that the element has double type. */
	ok = noct_get_value_type(env, val, &type);
	if (!ok)
		return false;
	if (type != NOCT_VALUE_DOUBLE) {
		rt_error(env, N_TR("Element %d is not a double."), index);
		return false;
	}

	/* Extracts the double value. */
	*lf = val->val.lf;

	/* Succeeded. */
	return true;
}

/*
 * Reads an array element and verifies that it is a string.
 */
NOCT_DLL
bool
noct_get_array_elem_check_string(
	NoctEnv *env,
	NoctValue *array,
	size_t index,
	NoctValue *val,
	const char **data)
{
	int type;
	bool ok;

	assert(env != NULL);
	assert(array != NULL);
	assert(val != NULL);
	assert(data != NULL);

	/* Reads the array element at the requested index. */
	ok = noct_get_array_elem(env, array, index, val);
	if (!ok)
		return false;

	/* Verifies that the element has string type. */
	ok = noct_get_value_type(env, val, &type);
	if (!ok)
		return false;
	if (type != NOCT_VALUE_STRING) {
		rt_error(env, N_TR("Element %d is not a string."), index);
		return false;
	}

	/* Extracts the C string pointer. */
	*data = val->val.str->data;

	/* Succeeded. */
	return true;
}

/*
 * Reads an array element and verifies that it is an array.
 */
NOCT_DLL
bool
noct_get_array_elem_check_array(
	NoctEnv *env,
	NoctValue *array,
	size_t index,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(array != NULL);
	assert(val != NULL);

	/* Reads the array element at the requested index. */
	ok = noct_get_array_elem(env, array, index, val);
	if (!ok)
		return false;

	/* Verifies that the element has array type. */
	if (val->type != NOCT_VALUE_ARRAY) {
		rt_error(env, N_TR("Element %d is not an array."), index);
		return false;
	}

	/* Succeeded. */
	return true;
}

/*
 * Reads an array element and checks its type tag.
 */
NOCT_DLL
bool
noct_get_array_elem_dict(
	NoctEnv *env,
	NoctValue *array,
	size_t index,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(array != NULL);
	assert(val != NULL);

	/* Reads the array element at the requested index. */
	ok = noct_get_array_elem(env, array, index, val);
	if (!ok)
		return false;

	/* Verifies the element type tag. */
	if (val->type != NOCT_VALUE_ARRAY) {
		rt_error(env, N_TR("Element %d is not a dictionary."), index);
		return false;
	}

	/* Succeeded. */
	return true;
}

/*
 * Reads an array element and verifies that it is a function.
 */
NOCT_DLL
bool
noct_get_array_elem_check_func(
	NoctEnv *env,
	NoctValue *array,
	size_t index,
	NoctValue *val,
	NoctFunc **f)
{
	bool ok;

	assert(env != NULL);
	assert(array != NULL);
	assert(val != NULL);

	/* Reads the array element at the requested index. */
	ok = noct_get_array_elem(env, array, index, val);
	if (!ok)
		return false;

	/* Verifies that the element has function type. */
	if (val->type != NOCT_VALUE_FUNC) {
		rt_error(env, N_TR("Element %d is not a function."), index);
		return false;
	}

	/* Extracts the function pointer. */
	*f = val->val.func;

	/* Succeeded. */
	return true;
}

/*
 * Array Setters
 */

/*
 * Stores a 32-bit integer into val and writes it into an array element.
 */
NOCT_DLL
bool
noct_set_array_elem_make_int(
	NoctEnv *env,
	NoctValue *array,
	size_t index,
	NoctValue *val,
	int i)
{
	bool ok;

	assert(env != NULL);
	assert(array != NULL);
	assert(val != NULL);

	/* Builds the integer value. */
	val->type = NOCT_VALUE_INT;
	val->val.i = i;

	/* Writes the value into the array at index. */
	ok = noct_set_array_elem(env, array, index, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Stores a 64-bit integer into val and writes it into an array element.
 */
NOCT_DLL
bool
noct_set_array_elem_make_long(
	NoctEnv *env,
	NoctValue *array,
	size_t index,
	NoctValue *val,
	int64_t l)
{
	bool ok;

	assert(env != NULL);
	assert(array != NULL);
	assert(val != NULL);

	/* Builds the long integer value. */
	val->type = NOCT_VALUE_LONG;
	val->val.l = l;

	/* Writes the value into the array at index. */
	ok = noct_set_array_elem(env, array, index, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Stores a 32-bit float into val and writes it into an array element.
 */
NOCT_DLL
bool
noct_set_array_elem_make_float(
	NoctEnv *env,
	NoctValue *array,
	size_t index,
	NoctValue *val,
	float f)
{
	bool ok;

	assert(env != NULL);
	assert(array != NULL);
	assert(val != NULL);

	/* Builds the float value. */
	val->type = NOCT_VALUE_FLOAT;
	val->val.f = f;

	/* Writes the value into the array at index. */
	ok = noct_set_array_elem(env, array, index, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Stores a 64-bit double into val and writes it into an array element.
 */
NOCT_DLL
bool
noct_set_array_elem_make_double(
	NoctEnv *env,
	NoctValue *array,
	size_t index,
	NoctValue *val,
	double lf)
{
	bool ok;

	assert(env != NULL);
	assert(array != NULL);
	assert(val != NULL);

	/* Builds the double value. */
	val->type = NOCT_VALUE_DOUBLE;
	val->val.lf = lf;

	/* Writes the value into the array at index. */
	ok = noct_set_array_elem(env, array, index, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Creates a string value into val and writes it into an array element.
 */
NOCT_DLL
bool
noct_set_array_elem_make_string(
	NoctEnv *env,
	NoctValue *array,
	size_t index,
	NoctValue *val,
	const char *data)
{
	bool ok;

	assert(env != NULL);
	assert(array != NULL);
	assert(val != NULL);
	assert(data != NULL);

	/* Allocates the string value in the runtime. */
	ok = rt_make_string(env, val, data);
	if (!ok)
		return false;

	/* Writes the string value into the array at index. */
	ok = noct_set_array_elem(env, array, index, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Dictionary Getters
 */

/*
 * Reads a dictionary entry by C-string key and verifies that it is an int.
 */
NOCT_DLL
bool
noct_get_dict_elem_check_int(
	NoctEnv *env,
	NoctValue *dict,
	const char *key,
	NoctValue *val,
	int *i)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(i != NULL);
	assert(val != NULL);

	/* Looks up the dictionary entry for key. */
	ok = noct_get_dict_elem_cstr(env, dict, key, val);
	if (!ok)
		return false;

	/* Verifies that the entry has int type. */
	if (val->type != NOCT_VALUE_INT) {
		rt_error(env, N_TR("Value for key %s is not an int."), key);
		return false;
	}

	/* Extracts the integer value. */
	*i = val->val.i;

	/* Succeeded. */
	return true;
}

/*
 * Reads a dictionary entry by C-string key and verifies that it is a long.
 */
NOCT_DLL
bool
noct_get_dict_elem_check_long(
	NoctEnv *env,
	NoctValue *dict,
	const char *key,
	NoctValue *val,
	int64_t *l)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(l != NULL);
	assert(val != NULL);

	/* Looks up the dictionary entry for key. */
	ok = noct_get_dict_elem_cstr(env, dict, key, val);
	if (!ok)
		return false;

	/* Verifies that the entry has long type. */
	if (val->type != NOCT_VALUE_LONG) {
		rt_error(env, N_TR("Value for key %s is not a long."), key);
		return false;
	}

	/* Extracts the long value. */
	*l = val->val.l;

	/* Succeeded. */
	return true;
}

/*
 * Reads a dictionary entry by C-string key and verifies that it is a float.
 */
NOCT_DLL
bool
noct_get_dict_elem_check_float(
	NoctEnv *env,
	NoctValue *dict,
	const char *key,
	NoctValue *val,
	float *f)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(f != NULL);
	assert(val != NULL);

	/* Looks up the dictionary entry for key. */
	ok = noct_get_dict_elem_cstr(env, dict, key, val);
	if (!ok)
		return false;

	/* Verifies that the entry has float type. */
	if (val->type != NOCT_VALUE_FLOAT) {
		rt_error(env, N_TR("Value for key %s is not a float."), key);
		return false;
	}

	/* Extracts the float value. */
	*f = val->val.f;

	/* Succeeded. */
	return true;
}

/*
 * Reads a dictionary entry by C-string key and verifies that it is a double.
 */
NOCT_DLL
bool
noct_get_dict_elem_check_double(
	NoctEnv *env,
	NoctValue *dict,
	const char *key,
	NoctValue *val,
	double *lf)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(lf != NULL);
	assert(val != NULL);

	/* Looks up the dictionary entry for key. */
	ok = noct_get_dict_elem_cstr(env, dict, key, val);
	if (!ok)
		return false;

	/* Verifies that the entry has double type. */
	if (val->type != NOCT_VALUE_DOUBLE) {
		rt_error(env, N_TR("Value for key %s is not a double."), key);
		return false;
	}

	/* Extracts the double value. */
	*lf = val->val.lf;

	/* Succeeded. */
	return true;
}

/*
 * Reads a dictionary entry by C-string key and verifies that it is a string.
 */
NOCT_DLL
bool
noct_get_dict_elem_check_string(
	NoctEnv *env,
	NoctValue *dict,
	const char *key,
	NoctValue *val,
	const char **data)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(val != NULL);
	assert(data != NULL);

	/* Looks up the dictionary entry for key. */
	ok = noct_get_dict_elem_cstr(env, dict, key, val);
	if (!ok)
		return false;

	/* Verifies that the entry has string type. */
	if (val->type != NOCT_VALUE_STRING) {
		rt_error(env, N_TR("Value for key %s is not a string."), key);
		return false;
	}

	/* Extracts the C string pointer. */
	*data = val->val.str->data;

	/* Succeeded. */
	return true;
}

/*
 * Reads a dictionary entry by C-string key and verifies that it is an array.
 */
NOCT_DLL
bool
noct_get_dict_elem_check_array(
	NoctEnv *env,
	NoctValue *dict,
	const char *key,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(val != NULL);

	/* Looks up the dictionary entry for key. */
	ok = noct_get_dict_elem_cstr(env, dict, key, val);
	if (!ok)
		return false;

	/* Verifies that the entry has array type. */
	if (val->type != NOCT_VALUE_ARRAY) {
		rt_error(env, N_TR("Value for key %s is not an array."), key);
		return false;
	}

	/* Succeeded. */
	return true;
}

/*
 * Reads a dictionary entry by C-string key and verifies that it is a dictionary.
 */
NOCT_DLL
bool
noct_get_dict_elem_check_dict(
	NoctEnv *env,
	NoctValue *dict,
	const char *key,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(val != NULL);

	/* Looks up the dictionary entry for key. */
	ok = noct_get_dict_elem_cstr(env, dict, key, val);
	if (!ok)
		return false;

	/* Verifies that the entry has dictionary type. */
	if (val->type != NOCT_VALUE_DICT) {
		rt_error(env, N_TR("Value for key %s is not a dictionary."), key);
		return false;
	}

	/* Succeeded. */
	return true;
}

/*
 * Reads a dictionary entry by C-string key and verifies that it is a function.
 */
NOCT_DLL
bool
noct_get_dict_elem_check_func(
	NoctEnv *env,
	NoctValue *dict,
	const char *key,
	NoctValue *val,
	NoctFunc **f)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(f != NULL);
	assert(val != NULL);

	/* Looks up the dictionary entry for key. */
	ok = noct_get_dict_elem_cstr(env, dict, key, val);
	if (!ok)
		return false;

	/* Verifies that the entry has function type. */
	if (val->type != NOCT_VALUE_FUNC) {
		rt_error(env, N_TR("Value for key %s is not a function."), key);
		return false;
	}

	/* Extracts the function pointer. */
	*f = val->val.func;

	/* Succeeded. */
	return true;
}

/*
 * Dictionary Setters
 */

/*
 * Stores a 32-bit integer into val and writes it into a dictionary entry.
 */
NOCT_DLL
bool
noct_set_dict_elem_make_int(
	NoctEnv *env,
	NoctValue *dict,
	const char *key,
	NoctValue *val,
	int i)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(val != NULL);

	/* Builds the integer value. */
	val->type = NOCT_VALUE_INT;
	val->val.i = i;

	/* Writes the key-value pair into the dictionary. */
	ok = noct_set_dict_elem_cstr(env, dict, key, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Stores a 64-bit integer into val and writes it into a dictionary entry.
 */
NOCT_DLL
bool
noct_set_dict_elem_make_long(
	NoctEnv *env,
	NoctValue *dict,
	const char *key,
	NoctValue *val,
	int64_t l)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(val != NULL);

	/* Builds the long integer value. */
	val->type = NOCT_VALUE_LONG;
	val->val.l = l;

	/* Writes the key-value pair into the dictionary. */
	ok = noct_set_dict_elem_cstr(env, dict, key, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Stores a 32-bit float into val and writes it into a dictionary entry.
 */
NOCT_DLL
bool
noct_set_dict_elem_make_float(
	NoctEnv *env,
	NoctValue *dict,
	const char *key,
	NoctValue *val,
	float f)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(val != NULL);

	/* Builds the float value. */
	val->type = NOCT_VALUE_FLOAT;
	val->val.f = f;

	/* Writes the key-value pair into the dictionary. */
	ok = noct_set_dict_elem_cstr(env, dict, key, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Stores a 64-bit double into val and writes it into a dictionary entry.
 */
NOCT_DLL
bool
noct_set_dict_elem_make_double(
	NoctEnv *env,
	NoctValue *dict,
	const char *key,
	NoctValue *val,
	double lf)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(val != NULL);

	/* Builds the double value. */
	val->type = NOCT_VALUE_DOUBLE;
	val->val.lf = lf;

	/* Writes the key-value pair into the dictionary. */
	ok = noct_set_dict_elem_cstr(env, dict, key, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Creates a string value into val and writes it into a dictionary entry.
 */
NOCT_DLL
bool
noct_set_dict_elem_make_string(
	NoctEnv *env,
	NoctValue *dict,
	const char *key,
	NoctValue *val,
	const char *data)
{
	bool ok;

	assert(env != NULL);
	assert(dict != NULL);
	assert(key != NULL);
	assert(val != NULL);
	assert(data != NULL);

	/* Allocates the string value in the runtime. */
	ok = rt_make_string(env, val, data);
	if (!ok)
		return false;

	/* Writes the key-value pair into the dictionary. */
	ok = noct_set_dict_elem_cstr(env, dict, key, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Argument Getters
 */

/*
 * Reads a call argument and verifies that it is a 32-bit integer.
 */
NOCT_DLL
bool
noct_get_arg_check_int(
	NoctEnv *env,
	uint32_t index,
	NoctValue *val,
	int *i)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);
	assert(i != NULL);

	/* Reads the argument from the current frame. */
	ok = noct_get_arg(env, index, val);
	if (!ok)
		return false;

	/* Verifies that the argument has int type. */
	if (val->type != NOCT_VALUE_INT) {
		rt_error(env,
			 N_TR("Argument (%d: %s) is not an int."),
			 index,
			 env->frame->func->param_name[index]);
		return false;
	}

	/* Extracts the integer value. */
	*i = val->val.i;

	/* Succeeded. */
	return true;
}

/*
 * Reads a call argument and verifies that it is a 64-bit integer.
 */
NOCT_DLL
bool
noct_get_arg_check_long(
	NoctEnv *env,
	uint32_t index,
	NoctValue *val,
	int64_t *l)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);
	assert(l != NULL);

	/* Reads the argument from the current frame. */
	ok = noct_get_arg(env, index, val);
	if (!ok)
		return false;

	/* Verifies that the argument has long type. */
	if (val->type != NOCT_VALUE_LONG) {
		rt_error(env,
			 N_TR("Argument (%d: %s) is not a long."),
			 index,
			 env->frame->func->param_name[index]);
		return false;
	}

	/* Extracts the long value. */
	*l = val->val.l;

	/* Succeeded. */
	return true;
}

/*
 * Reads a call argument and converts an int or long value into a size_t.
 */
NOCT_DLL
bool
noct_get_arg_check_int_long(
	NoctEnv *env,
	uint32_t index,
	NoctValue *val,
	size_t *i)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);
	assert(i != NULL);

	/* Reads the argument from the current frame. */
	ok = noct_get_arg(env, index, val);
	if (!ok)
		return false;

	/* Converts int or long arguments to size_t, or reports an error. */
	if (val->type == NOCT_VALUE_INT) {
		*i = (size_t)(uint32_t)val->val.i;
	} else if (val->type == NOCT_VALUE_LONG) {
		*i = (size_t)(uint64_t)val->val.l;
	} else {
		rt_error(env,
			 N_TR("Argument (%d: %s) is not an integer."),
			 index,
			 env->frame->func->param_name[index]);
		return false;
	}

	/* Succeeded. */
	return true;
}

/*
 * Reads a call argument and verifies that it is a 32-bit float.
 */
NOCT_DLL
bool
noct_get_arg_check_float(
	NoctEnv *env,
	uint32_t index,
	NoctValue *val,
	float *f)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);
	assert(f != NULL);

	/* Reads the argument from the current frame. */
	ok = noct_get_arg(env, index, val);
	if (!ok)
		return false;

	/* Verifies that the argument has float type. */
	if (val->type != NOCT_VALUE_FLOAT) {
		rt_error(env,
			 N_TR("Argument (%d: %s) is not a float."),
			 index,
			 env->frame->func->param_name[index]);
		return false;
	}

	/* Extracts the float value. */
	*f = val->val.f;

	/* Succeeded. */
	return true;
}

/*
 * Reads a call argument and verifies that it is a 64-bit double.
 */
NOCT_DLL
bool
noct_get_arg_check_double(
	NoctEnv *env,
	uint32_t index,
	NoctValue *val,
	double *lf)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);
	assert(lf != NULL);

	/* Reads the argument from the current frame. */
	ok = noct_get_arg(env, index, val);
	if (!ok)
		return false;

	/* Verifies that the argument has double type. */
	if (val->type != NOCT_VALUE_DOUBLE) {
		rt_error(env,
			 N_TR("Argument (%d: %s) is not a double."),
			 index,
			 env->frame->func->param_name[index]);
		return false;
	}

	/* Extracts the double value. */
	*lf = val->val.lf;

	/* Succeeded. */
	return true;
}

/*
 * Reads a call argument and verifies that it is a string.
 */
NOCT_DLL
bool
noct_get_arg_check_string(
	NoctEnv *env,
	uint32_t index,
	NoctValue *val,
	const char **data)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);
	assert(data != NULL);

	/* Reads the argument from the current frame. */
	ok = noct_get_arg(env, index, val);
	if (!ok)
		return false;

	/* Verifies that the argument has string type. */
	if (val->type != NOCT_VALUE_STRING) {
		rt_error(env,
			 N_TR("Argument (%d: %s) is not a string."),
			 index,
			 env->frame->func->param_name[index]);
		return false;
	}

	/* Extracts the C string pointer. */
	*data = val->val.str->data;

	/* Succeeded. */
	return true;
}

/*
 * Reads a call argument and verifies that it is an array.
 */
NOCT_DLL
bool
noct_get_arg_check_array(
	NoctEnv *env,
	uint32_t index,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);

	/* Reads the argument from the current frame. */
	ok = noct_get_arg(env, index, val);
	if (!ok)
		return false;

	/* Verifies that the argument has array type. */
	if (val->type != NOCT_VALUE_ARRAY) {
		rt_error(env,
			 N_TR("Argument (%d: %s) is not an array."),
			 index,
			 env->frame->func->param_name[index]);
		return false;
	}

	/* Succeeded. */
	return true;
}

/*
 * Reads a call argument and verifies that it is a dictionary.
 */
NOCT_DLL
bool
noct_get_arg_check_dict(
	NoctEnv *env,
	uint32_t index,
	NoctValue *val)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);

	/* Reads the argument from the current frame. */
	ok = noct_get_arg(env, index, val);
	if (!ok)
		return false;

	/* Verifies that the argument has dictionary type. */
	if (val->type != NOCT_VALUE_DICT) {
		rt_error(env,
			 N_TR("Argument (%d: %s) is not a dictionary."),
			 index,
			 env->frame->func->param_name[index]);
		return false;
	}

	/* Succeeded. */
	return true;
}

/*
 * Reads a call argument and verifies that it is a packed buffer of the given type.
 */
NOCT_DLL
bool
noct_get_arg_check_packed(
	NoctEnv *env,
	uint32_t index,
	NoctValue *val,
	int type)
{
	const char *type_s;
	bool ok;

	assert(env != NULL);
	assert(val != NULL);

	/* Reads the argument from the current frame. */
	ok = noct_get_arg(env, index, val);
	if (!ok)
		return false;

	/* Verifies that the argument has packed type. */
	if (val->type != NOCT_VALUE_PACKED) {
		rt_error(env,
			 N_TR("Argument (%d: %s) is not a packed."),
			 index,
			 env->frame->func->param_name[index]);
		return false;
	}

	/* Verifies the packed element type when a specific type is requested. */
	if (type != NOCT_PACKED_ANY) {
		if (val->val.packed->type != type) {
			/* Resolves a readable name for the expected packed element type. */
			switch (type) {
			case NOCT_PACKED_INT8:
				type_s = "int8";
				break;
			case NOCT_PACKED_INT16:
				type_s = "int16";
				break;
			case NOCT_PACKED_INT32:
				type_s = "int32";
				break;
			case NOCT_PACKED_INT64:
				type_s = "int64";
				break;
			case NOCT_PACKED_UINT8:
				type_s = "uint8";
				break;
			case NOCT_PACKED_UINT16:
				type_s = "uint16";
				break;
			case NOCT_PACKED_UINT32:
				type_s = "uint32";
				break;
			case NOCT_PACKED_UINT64:
				type_s = "uint64";
				break;
			default:
				assert(0);
				type_s = "(error)";
				break;
			}

			/* Reports the packed element type mismatch. */
			rt_error(env,
				 N_TR("Argument (%d: %s) is not a packed of type %s."),
				 index,
				 env->frame->func->param_name[index],
				 type_s);
		}
	}

	/* Succeeded. */
	return true;
}

/*
 * Reads a call argument and verifies that it is a function.
 */
NOCT_DLL
bool
noct_get_arg_check_func(
	NoctEnv *env,
	uint32_t index,
	NoctValue *val,
	NoctFunc **f)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);
	assert(f != NULL);

	/* Reads the argument from the current frame. */
	ok = noct_get_arg(env, index, val);
	if (!ok)
		return false;

	/* Verifies that the argument has function type. */
	if (val->type != NOCT_VALUE_FUNC) {
		rt_error(env,
			 N_TR("Argument (%d: %s) is not a function."),
			 index,
			 env->frame->func->param_name[index]);
		return false;
	}

	/* Extracts the function pointer. */
	*f = val->val.func;

	/* Succeeded. */
	return true;
}

/*
 * Return Setter
 */

/*
 * Stores a 32-bit integer into val and sets it as the call return value.
 */
NOCT_DLL
bool
noct_set_return_make_int(
	NoctEnv *env,
	NoctValue *val,
	int i)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);

	/* Builds the integer value. */
	val->type = NOCT_VALUE_INT;
	val->val.i = i;

	/* Stores the value as the frame's return value. */
	ok = noct_set_return(env, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Stores a 64-bit integer into val and sets it as the call return value.
 */
NOCT_DLL
bool
noct_set_return_make_long(
	NoctEnv *env,
	NoctValue *val,
	int64_t l)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);

	/* Builds the long integer value. */
	val->type = NOCT_VALUE_LONG;
	val->val.l = l;

	/* Stores the value as the frame's return value. */
	ok = noct_set_return(env, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Stores a size_t as int or long into val and sets it as the call return value.
 */
NOCT_DLL
bool
noct_set_return_make_int_long(
	NoctEnv *env,
	NoctValue *val,
	size_t i)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);

	/* Chooses int or long representation depending on INT_MAX range. */
	if (i > INT_MAX) {
		val->type = NOCT_VALUE_LONG;
		val->val.l = (int64_t)(uint64_t)i;
	} else {
		val->type = NOCT_VALUE_INT;
		val->val.i = (int32_t)(uint32_t)i;
	}

	/* Stores the value as the frame's return value. */
	ok = noct_set_return(env, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Stores a 32-bit float into val and sets it as the call return value.
 */
NOCT_DLL
bool
noct_set_return_make_float(
	NoctEnv *env,
	NoctValue *val,
	float f)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);

	/* Builds the float value. */
	val->type = NOCT_VALUE_FLOAT;
	val->val.f = f;

	/* Stores the value as the frame's return value. */
	ok = noct_set_return(env, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Stores a 64-bit double into val and sets it as the call return value.
 */
NOCT_DLL
bool
noct_set_return_make_double(
	NoctEnv *env,
	NoctValue *val,
	double lf)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);

	/* Builds the double value. */
	val->type = NOCT_VALUE_DOUBLE;
	val->val.lf = lf;

	/* Stores the value as the frame's return value. */
	ok = noct_set_return(env, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Creates a string value into val and sets it as the call return value.
 */
NOCT_DLL
bool
noct_set_return_make_string(
	NoctEnv *env,
	NoctValue *val,
	const char *data)
{
	bool ok;

	assert(env != NULL);
	assert(val != NULL);
	assert(data != NULL);

	/* Allocates the string value in the runtime. */
	ok = rt_make_string(env, val, data);
	if (!ok)
		return false;

	/* Stores the string value as the frame's return value. */
	ok = noct_set_return(env, val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}
