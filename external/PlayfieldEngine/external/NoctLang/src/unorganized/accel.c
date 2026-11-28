/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/* Backend-neutral accelerator descriptor and GPU-only managed execution. */

#include "../core/runtime.h"
#include "../core/objectmodel.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>

/* OpenWatcom 1.9's stdint.h does not define the C99 limit macros. */
#define ACCEL_API_INT64_MAX ((int64_t)(((uint64_t)-1) >> 1))

/*
 * Operands and byte ranges for a host-to-accelerator or accelerator-to-host
 * copy request.
 */
struct accel_copy_op {
	struct rt_value source;
	struct rt_value destination;
	size_t source_offset;
	size_t destination_offset;
	size_t length;
};

/*
 * Maps an intrinsic link name to the C handler that allocates a typed
 * accelerator resource.
 */
struct accel_resource_intrin {
	const char *link_name;
	bool (*cfunc)(struct rt_env *env);
};

#if defined(NOCT_USE_ACCEL_VULKAN)
/*
 * Backend operations table for Vulkan accelerator execution.
 *
 * Registered at VM startup when Vulkan support is compiled in and treated as
 * an immutable dispatch table for the lifetime of the VM.
 */
static const struct accel_backend_ops vulkan_backend = {
	ACCEL_BACKEND_INTERFACE_VERSION,
	NOCT_ACCEL_BACKEND_VULKAN,
	"Vulkan",
	0,
	accel_vulkan_list_devices,
	accel_vulkan_dispatch,
	NULL,
	NULL,
	NULL,
	accel_vulkan_copy_to,
	accel_vulkan_copy_from,
	NULL,
	accel_vulkan_cleanup
};
#endif

#if defined(NOCT_USE_ACCEL_OPENGL)
/*
 * Backend operations table for OpenGL ES accelerator execution.
 *
 * Registered at VM startup when OpenGL support is compiled in and treated as
 * an immutable dispatch table for the lifetime of the VM.
 */
static const struct accel_backend_ops opengl_backend = {
	ACCEL_BACKEND_INTERFACE_VERSION,
	NOCT_ACCEL_BACKEND_OPENGL,
	"OpenGL ES",
	0,
	accel_opengl_list_devices,
	accel_opengl_dispatch,
	accel_opengl_dispatch_raw_async,
	accel_opengl_join,
	accel_opengl_copy_async,
	accel_opengl_copy_to,
	accel_opengl_copy_from,
	accel_opengl_sync_cpu,
	accel_opengl_cleanup
};
#endif

#if defined(NOCT_USE_ACCEL_DX12)
/*
 * Backend operations table for DirectX 12 accelerator execution.
 *
 * Registered at VM startup when DirectX 12 support is compiled in and treated
 * as an immutable dispatch table for the lifetime of the VM.
 */
static const struct accel_backend_ops dx12_backend = {
	ACCEL_BACKEND_INTERFACE_VERSION,
	NOCT_ACCEL_BACKEND_DX12,
	"DirectX 12",
	0,
	accel_dx12_list_devices,
	accel_dx12_dispatch,
	accel_dx12_dispatch_raw,
	accel_dx12_join,
	accel_dx12_copy_async,
	accel_dx12_copy_to,
	accel_dx12_copy_from,
	NULL,
	accel_dx12_cleanup
};
#endif

static bool rt_intrin_Accel_call(struct rt_env *env);
static bool rt_intrin_Accel_dispatchAsync(struct rt_env *env);
static bool rt_intrin_Accel_dispatchSync(struct rt_env *env);
static bool rt_intrin_Accel_join(struct rt_env *env);
static bool rt_intrin_Accel_copyToAccel(struct rt_env *env);
static bool rt_intrin_Accel_copyToAccelAsync(struct rt_env *env);
static bool rt_intrin_Accel_copyFromAccel(struct rt_env *env);
static bool rt_intrin_Accel_copyFromAccelAsync(struct rt_env *env);
static bool rt_intrin_Accel_int8(struct rt_env *env);
static bool rt_intrin_Accel_int16(struct rt_env *env);
static bool rt_intrin_Accel_int32(struct rt_env *env);
static bool rt_intrin_Accel_int64(struct rt_env *env);
static bool rt_intrin_Accel_uint8(struct rt_env *env);
static bool rt_intrin_Accel_uint16(struct rt_env *env);
static bool rt_intrin_Accel_uint32(struct rt_env *env);
static bool rt_intrin_Accel_uint64(struct rt_env *env);
static bool rt_intrin_Accel_float32(struct rt_env *env);
static bool rt_intrin_Accel_float64(struct rt_env *env);
static bool accel_make_typed_resource(struct rt_env *env, int type, size_t element_width, const char *type_name);
static size_t accel_packed_element_width(int type);
static bool accel_get_packed_bytes(struct rt_env *env, struct rt_value *value, const char *argument_name, bool require_accel, size_t *byte_size);
static bool accel_prepare_copy(struct rt_env *env, bool to_accel, struct accel_copy_op *op);
static bool accel_execute_copy(struct rt_env *env, bool to_accel, struct accel_copy_op *op);
static bool accel_copy(struct rt_env *env, bool to_accel);
static bool accel_copy_async(struct rt_env *env, bool to_accel);
static bool accel_preflight_call(struct rt_env *env, struct rt_func *func, uint32_t arg_count, struct rt_value *arg);
static const char *accel_backend_name(struct rt_env *env);
static int accel_backend_dispatch(struct rt_env *env, struct rt_func *func, uint32_t arg_count, struct rt_value *arg);
static int accel_backend_copy(struct rt_env *env, bool to_accel, struct rt_packed *resource, size_t offset, size_t size);
static bool accel_reserve_event(struct rt_env *env, uint32_t *event_id, struct accel_event **ret_event);

/*
 * Registers an accelerator backend descriptor with the VM.
 *
 * Rejects malformed, duplicate, or out-of-capacity backend descriptors.
 */
bool
accel_register_backend(
	struct rt_vm *vm,
	const struct accel_backend_ops *backend)
{
	uint32_t i;
	int name_cmp;

	/* Rejects an invalid descriptor or a full backend table. */
	if (backend == NULL ||
	    backend->interface_version != ACCEL_BACKEND_INTERFACE_VERSION ||
	    backend->id <= NOCT_ACCEL_BACKEND_NONE ||
	    backend->name == NULL ||
	    backend->name[0] == '\0' ||
	    backend->list_devices == NULL ||
	    backend->dispatch == NULL ||
	    vm->accel_backend_count >= ACCEL_BACKEND_MAX)
		return false;

	/* Rejects a backend whose identifier or name is already registered. */
	for (i = 0; i < vm->accel_backend_count; i++) {
		if (vm->accel_backend[i]->id == backend->id)
			return false;

		/* Compares backend names to prevent duplicate registration. */
		name_cmp = strcmp(vm->accel_backend[i]->name, backend->name);
		if (name_cmp == 0)
			return false;
	}

	/* Appends the validated backend descriptor to the VM table. */
	vm->accel_backend[vm->accel_backend_count++] = backend;

	/* Succeeded: the backend is registered with the VM. */
	return true;
}

/*
 * Registers all compiled-in accelerator backends and selects the active one.
 *
 * Selection follows the VM accelerator configuration when acceleration is
 * enabled.
 */
void
accel_register_builtin_backends(
	struct rt_vm *vm)
{
	uint32_t i;

	/* Clears any prior backend registration state on the VM. */
	vm->accel_backend_count = 0;
	vm->selected_accel_backend = NULL;

#if defined(NOCT_USE_ACCEL_DX12)
	/* Registers the compiled-in DirectX 12 backend. */
	(void)accel_register_backend(vm, &dx12_backend);
#endif

#if defined(NOCT_USE_ACCEL_VULKAN)
	/* Registers the compiled-in Vulkan backend. */
	(void)accel_register_backend(vm, &vulkan_backend);
#endif

#if defined(NOCT_USE_ACCEL_OPENGL)
	/* Registers the compiled-in OpenGL ES backend. */
	(void)accel_register_backend(vm, &opengl_backend);
#endif

	/* Leaves no backend selected when acceleration is disabled. */
	if (!vm->config.accel_enable)
		return;

	/* Selects the first registered backend matching the VM preference. */
	for (i = 0; i < vm->accel_backend_count; i++) {
		if (vm->config.accel_backend == NOCT_ACCEL_BACKEND_NONE ||
		    vm->config.accel_backend == NOCT_ACCEL_BACKEND_AUTO ||
		    vm->accel_backend[i]->id == vm->config.accel_backend) {
			vm->selected_accel_backend = vm->accel_backend[i];
			vm->config.accel_backend = (uint8_t)vm->accel_backend[i]->id;
			break;
		}
	}
}

/*
 * Returns the active accelerator backend selected for the VM.
 *
 * Returns NULL when acceleration is disabled or no backend matched.
 */
const struct accel_backend_ops *
accel_get_backend(
	struct rt_vm *vm)
{
	/* Succeeded: returns the VM's selected backend descriptor. */
	return vm->selected_accel_backend;
}

/*
 * Prints accelerator devices discovered by each compiled-in backend.
 *
 * Returns true if at least one backend reported an available device.
 */
bool
accel_list_devices(void)
{
	bool found;
#if defined(NOCT_USE_ACCEL_DX12) || defined(NOCT_USE_ACCEL_VULKAN) || defined(NOCT_USE_ACCEL_OPENGL)
	bool listed;
#endif

	found = false;

#if defined(NOCT_USE_ACCEL_DX12)
	/* Lists devices exposed by the DirectX 12 backend. */
	printf("Backend: %s\n", dx12_backend.name);
	listed = dx12_backend.list_devices();
	if (listed)
		found = true;
#endif

#if defined(NOCT_USE_ACCEL_VULKAN)
	/* Lists devices exposed by the Vulkan backend. */
	printf("Backend: %s\n", vulkan_backend.name);
	listed = vulkan_backend.list_devices();
	if (listed)
		found = true;
#endif

#if defined(NOCT_USE_ACCEL_OPENGL)
	/* Lists devices exposed by the OpenGL ES backend. */
	printf("Backend: %s\n", opengl_backend.name);
	listed = opengl_backend.list_devices();
	if (listed)
		found = true;
#endif

	/* Succeeded: reports whether any accelerator device was found. */
	return found;
}

/*
 * Registers the Accel global package and all accelerator runtime intrinsics.
 *
 * Freezes the Accel package dictionary and marks the global constant.
 */
bool
rt_register_accel_intrinsics(
	struct rt_env *env)
{
	static const struct accel_resource_intrin resource_intrin[] = {
		{ "$Accel.int8", rt_intrin_Accel_int8 },
		{ "$Accel.int16", rt_intrin_Accel_int16 },
		{ "$Accel.int32", rt_intrin_Accel_int32 },
		{ "$Accel.int64", rt_intrin_Accel_int64 },
		{ "$Accel.uint8", rt_intrin_Accel_uint8 },
		{ "$Accel.uint16", rt_intrin_Accel_uint16 },
		{ "$Accel.uint32", rt_intrin_Accel_uint32 },
		{ "$Accel.uint64", rt_intrin_Accel_uint64 },
		{ "$Accel.float32", rt_intrin_Accel_float32 },
		{ "$Accel.float64", rt_intrin_Accel_float64 }
	};
	static const char *param[] = { "kernel" };
	static const char *length_param[] = { "length" };
	static const char *dispatch_param[] = { "kernel", "grid", "block" };
	static const char *join_param[] = { "event" };
	static const char *copy_to_param[] = {
		"hostSource",
		"hostByteOffset",
		"accelDestination",
		"accelByteOffset",
		"byteLength"
	};
	static const char *copy_from_param[] = {
		"accelSource",
		"accelByteOffset",
		"hostDestination",
		"hostByteOffset",
		"byteLength"
	};
	struct rt_func *func;
	struct rt_func *dispatch_async_func;
	struct rt_func *dispatch_sync_func;
	struct rt_func *join_func;
	struct rt_func *copy_to_func;
	struct rt_func *copy_to_async_func;
	struct rt_func *copy_from_func;
	struct rt_func *copy_from_async_func;
	struct rt_func *resource_func;
	struct rt_value pkg;
	struct rt_value val;
	size_t i;
	bool ok;

	/* Registers the synchronous managed accelerator call intrinsic. */
	ok = noct_register_cfunc(env, "Accel.call", 1, param, rt_intrin_Accel_call, &func);
	if (!ok)
		return false;

	func->cfunc_variadic = true;
	func->tmpvar_size = NOCT_ARG_MAX;

	/* Registers the asynchronous raw GPU dispatch intrinsic. */
	ok = noct_register_cfunc(env, "Accel.dispatchAsync", 3, dispatch_param, rt_intrin_Accel_dispatchAsync, &dispatch_async_func);
	if (!ok)
		return false;

	dispatch_async_func->cfunc_variadic = true;
	dispatch_async_func->tmpvar_size = NOCT_ARG_MAX;

	/* Registers the synchronous raw GPU dispatch intrinsic. */
	ok = noct_register_cfunc(env, "$Accel.dispatchSync", 3, dispatch_param, rt_intrin_Accel_dispatchSync, &dispatch_sync_func);
	if (!ok)
		return false;

	dispatch_sync_func->cfunc_variadic = true;
	dispatch_sync_func->tmpvar_size = NOCT_ARG_MAX;

	/* Registers the event join intrinsic. */
	ok = noct_register_cfunc(env, "Accel.join", 1, join_param, rt_intrin_Accel_join, &join_func);
	if (!ok)
		return false;

	/* Registers the synchronous host-to-accelerator copy intrinsic. */
	ok = noct_register_cfunc(env, "Accel.copyToAccel", 5, copy_to_param, rt_intrin_Accel_copyToAccel, &copy_to_func);
	if (!ok)
		return false;

	/* Registers the asynchronous host-to-accelerator copy intrinsic. */
	ok = noct_register_cfunc(env, "Accel.copyToAccelAsync", 5, copy_to_param, rt_intrin_Accel_copyToAccelAsync, &copy_to_async_func);
	if (!ok)
		return false;

	/* Registers the synchronous accelerator-to-host copy intrinsic. */
	ok = noct_register_cfunc(env, "Accel.copyFromAccel", 5, copy_from_param, rt_intrin_Accel_copyFromAccel, &copy_from_func);
	if (!ok)
		return false;

	/* Registers the asynchronous accelerator-to-host copy intrinsic. */
	ok = noct_register_cfunc(env, "Accel.copyFromAccelAsync", 5, copy_from_param, rt_intrin_Accel_copyFromAccelAsync, &copy_from_async_func);
	if (!ok)
		return false;

	/* Allocates the Accel global package dictionary. */
	ok = rt_make_empty_dict(env, &pkg);
	if (!ok)
		return false;

	/* Publishes Accel.call in the package dictionary and binds the global. */
	val.type = NOCT_VALUE_FUNC;
	val.val.func = func;
	ok = rt_set_dict_elem_cstr(env, &pkg, "call", &val);
	if (!ok)
		return false;

	/* Binds the Accel package dictionary to the global Accel name. */
	ok = rt_set_global(env, "Accel", &pkg);
	if (!ok)
		return false;

	/* Publishes Accel.dispatchAsync in the package dictionary. */
	val.val.func = dispatch_async_func;
	ok = rt_set_dict_elem_cstr(env, &pkg, "dispatchAsync", &val);
	if (!ok)
		return false;

	/* Publishes Accel.join in the package dictionary. */
	val.val.func = join_func;
	ok = rt_set_dict_elem_cstr(env, &pkg, "join", &val);
	if (!ok)
		return false;

	/* Publishes Accel.copyToAccel in the package dictionary. */
	val.val.func = copy_to_func;
	ok = rt_set_dict_elem_cstr(env, &pkg, "copyToAccel", &val);
	if (!ok)
		return false;

	/* Publishes Accel.copyToAccelAsync in the package dictionary. */
	val.val.func = copy_to_async_func;
	ok = rt_set_dict_elem_cstr(env, &pkg, "copyToAccelAsync", &val);
	if (!ok)
		return false;

	/* Publishes Accel.copyFromAccel in the package dictionary. */
	val.val.func = copy_from_func;
	ok = rt_set_dict_elem_cstr(env, &pkg, "copyFromAccel", &val);
	if (!ok)
		return false;

	/* Publishes Accel.copyFromAccelAsync in the package dictionary. */
	val.val.func = copy_from_async_func;
	ok = rt_set_dict_elem_cstr(env, &pkg, "copyFromAccelAsync", &val);
	if (!ok)
		return false;

	/* Registers each typed accelerator resource constructor intrinsic. */
	for (i = 0; i < sizeof(resource_intrin) / sizeof(resource_intrin[0]); i++) {
		ok = noct_register_cfunc(env, resource_intrin[i].link_name, 1, length_param, resource_intrin[i].cfunc, &resource_func);
		if (!ok)
			return false;
	}

	/* Freezes the Accel package dictionary so user code cannot mutate it. */
	ok = om_freeze_dict(env, &pkg);
	if (!ok)
		return false;

	/* Marks the Accel global binding constant. */
	ok = rt_mark_global_const(env, "Accel");
	if (!ok)
		return false;

	/* Succeeded: all Accel intrinsics and package bindings are registered. */
	return true;
}

#if !defined(NOCT_USE_ACCEL_VULKAN)
/*
 * Fallback stub for synchronous Vulkan kernel dispatch when Vulkan is disabled.
 *
 * Always reports ACCEL_DISPATCH_FALLBACK.
 */
int
accel_vulkan_dispatch(
	struct rt_env *env,
	struct rt_func *func,
	uint32_t arg_count,
	struct rt_value *arg)
{
	UNUSED_PARAMETER(env);
	UNUSED_PARAMETER(func);
	UNUSED_PARAMETER(arg_count);
	UNUSED_PARAMETER(arg);

	/* Reports that the Vulkan backend is unavailable. */
	return ACCEL_DISPATCH_FALLBACK;
}

/*
 * Fallback stub for Vulkan host-to-device copy when Vulkan is disabled.
 *
 * Always reports ACCEL_DISPATCH_FALLBACK.
 */
int
accel_vulkan_copy_to(
	struct rt_env *env,
	struct rt_packed *resource,
	size_t offset,
	size_t size)
{
	UNUSED_PARAMETER(env);
	UNUSED_PARAMETER(resource);
	UNUSED_PARAMETER(offset);
	UNUSED_PARAMETER(size);

	/* Reports that the Vulkan backend is unavailable. */
	return ACCEL_DISPATCH_FALLBACK;
}

/*
 * Fallback stub for Vulkan device-to-host copy when Vulkan is disabled.
 *
 * Always reports ACCEL_DISPATCH_FALLBACK.
 */
int
accel_vulkan_copy_from(
	struct rt_env *env,
	struct rt_packed *resource,
	size_t offset,
	size_t size)
{
	UNUSED_PARAMETER(env);
	UNUSED_PARAMETER(resource);
	UNUSED_PARAMETER(offset);
	UNUSED_PARAMETER(size);

	/* Reports that the Vulkan backend is unavailable. */
	return ACCEL_DISPATCH_FALLBACK;
}

/*
 * Fallback stub for Vulkan backend cleanup when Vulkan is disabled.
 *
 * Performs no work.
 */
void
accel_vulkan_cleanup(
	struct rt_vm *vm)
{
	UNUSED_PARAMETER(vm);
}
#endif

#if !defined(NOCT_USE_ACCEL_DX12)
/*
 * Fallback stub for synchronous DirectX 12 kernel dispatch when DX12 is disabled.
 *
 * Always reports ACCEL_DISPATCH_FALLBACK.
 */
int
accel_dx12_dispatch(
	struct rt_env *env,
	struct rt_func *func,
	uint32_t arg_count,
	struct rt_value *arg)
{
	UNUSED_PARAMETER(env);
	UNUSED_PARAMETER(func);
	UNUSED_PARAMETER(arg_count);
	UNUSED_PARAMETER(arg);

	/* Reports that the DirectX 12 backend is unavailable. */
	return ACCEL_DISPATCH_FALLBACK;
}

/*
 * Fallback stub for raw DirectX 12 kernel dispatch when DX12 is disabled.
 *
 * Always reports ACCEL_DISPATCH_FALLBACK.
 */
int
accel_dx12_dispatch_raw(
	struct rt_env *env,
	struct rt_func *func,
	uint32_t grid_size,
	uint32_t block_size,
	uint32_t arg_count,
	struct rt_value *arg,
	struct accel_event *event)
{
	UNUSED_PARAMETER(env);
	UNUSED_PARAMETER(func);
	UNUSED_PARAMETER(grid_size);
	UNUSED_PARAMETER(block_size);
	UNUSED_PARAMETER(arg_count);
	UNUSED_PARAMETER(arg);
	UNUSED_PARAMETER(event);

	/* Reports that the DirectX 12 backend is unavailable. */
	return ACCEL_DISPATCH_FALLBACK;
}

/*
 * Fallback stub for DirectX 12 event join when DX12 is disabled.
 *
 * Always returns false.
 */
bool
accel_dx12_join(
	struct rt_env *env,
	struct accel_event *event)
{
	UNUSED_PARAMETER(env);
	UNUSED_PARAMETER(event);

	/* Reports that DirectX 12 event waiting is unavailable. */
	return false;
}

/*
 * Fallback stub for DirectX 12 device enumeration when DX12 is disabled.
 *
 * Always returns false.
 */
bool
accel_dx12_list_devices(void)
{
	/* Reports that no DirectX 12 devices are available. */
	return false;
}

/*
 * Fallback stub for asynchronous DirectX 12 copy when DX12 is disabled.
 *
 * Always reports ACCEL_DISPATCH_FALLBACK.
 */
int
accel_dx12_copy_async(
	struct rt_env *env,
	bool to_accel,
	struct rt_packed *source,
	size_t source_offset,
	struct rt_packed *destination,
	size_t destination_offset,
	size_t size,
	struct accel_event *event)
{
	UNUSED_PARAMETER(env);
	UNUSED_PARAMETER(to_accel);
	UNUSED_PARAMETER(source);
	UNUSED_PARAMETER(source_offset);
	UNUSED_PARAMETER(destination);
	UNUSED_PARAMETER(destination_offset);
	UNUSED_PARAMETER(size);
	UNUSED_PARAMETER(event);

	/* Reports that the DirectX 12 backend is unavailable. */
	return ACCEL_DISPATCH_FALLBACK;
}

/*
 * Fallback stub for DirectX 12 host-to-device copy when DX12 is disabled.
 *
 * Always reports ACCEL_DISPATCH_FALLBACK.
 */
int
accel_dx12_copy_to(
	struct rt_env *env,
	struct rt_packed *resource,
	size_t offset,
	size_t size)
{
	UNUSED_PARAMETER(env);
	UNUSED_PARAMETER(resource);
	UNUSED_PARAMETER(offset);
	UNUSED_PARAMETER(size);

	/* Reports that the DirectX 12 backend is unavailable. */
	return ACCEL_DISPATCH_FALLBACK;
}

/*
 * Fallback stub for DirectX 12 device-to-host copy when DX12 is disabled.
 *
 * Always reports ACCEL_DISPATCH_FALLBACK.
 */
int
accel_dx12_copy_from(
	struct rt_env *env,
	struct rt_packed *resource,
	size_t offset,
	size_t size)
{
	UNUSED_PARAMETER(env);
	UNUSED_PARAMETER(resource);
	UNUSED_PARAMETER(offset);
	UNUSED_PARAMETER(size);

	/* Reports that the DirectX 12 backend is unavailable. */
	return ACCEL_DISPATCH_FALLBACK;
}

/*
 * Fallback stub for DirectX 12 backend cleanup when DX12 is disabled.
 *
 * Performs no work.
 */
void
accel_dx12_cleanup(
	struct rt_vm *vm)
{
	UNUSED_PARAMETER(vm);
}
#endif

#if !defined(NOCT_USE_ACCEL_OPENGL)
/*
 * Fallback stub for synchronous OpenGL kernel dispatch when OpenGL is disabled.
 *
 * Always reports ACCEL_DISPATCH_FALLBACK.
 */
int
accel_opengl_dispatch(
	struct rt_env *env,
	struct rt_func *func,
	uint32_t arg_count,
	struct rt_value *arg)
{
	UNUSED_PARAMETER(env);
	UNUSED_PARAMETER(func);
	UNUSED_PARAMETER(arg_count);
	UNUSED_PARAMETER(arg);

	/* Reports that the OpenGL backend is unavailable. */
	return ACCEL_DISPATCH_FALLBACK;
}

/*
 * Fallback stub for asynchronous OpenGL kernel dispatch when OpenGL is disabled.
 *
 * Always reports ACCEL_DISPATCH_FALLBACK.
 */
int
accel_opengl_dispatch_async(
	struct rt_env *env,
	struct rt_func *func,
	uint32_t arg_count,
	struct rt_value *arg,
	struct accel_event *event)
{
	UNUSED_PARAMETER(env);
	UNUSED_PARAMETER(func);
	UNUSED_PARAMETER(arg_count);
	UNUSED_PARAMETER(arg);
	UNUSED_PARAMETER(event);

	/* Reports that the OpenGL backend is unavailable. */
	return ACCEL_DISPATCH_FALLBACK;
}

/*
 * Fallback stub for raw asynchronous OpenGL dispatch when OpenGL is disabled.
 *
 * Always reports ACCEL_DISPATCH_ERROR.
 */
int
accel_opengl_dispatch_raw_async(
	struct rt_env *env,
	struct rt_func *func,
	uint32_t grid_size,
	uint32_t block_size,
	uint32_t arg_count,
	struct rt_value *arg,
	struct accel_event *event)
{
	UNUSED_PARAMETER(env);
	UNUSED_PARAMETER(func);
	UNUSED_PARAMETER(grid_size);
	UNUSED_PARAMETER(block_size);
	UNUSED_PARAMETER(arg_count);
	UNUSED_PARAMETER(arg);
	UNUSED_PARAMETER(event);

	/* Reports an error because raw OpenGL dispatch has no fallback. */
	return ACCEL_DISPATCH_ERROR;
}

/*
 * Fallback stub for OpenGL event join when OpenGL is disabled.
 *
 * Raises a runtime error and returns false.
 */
bool
accel_opengl_join(
	struct rt_env *env,
	struct accel_event *event)
{
	UNUSED_PARAMETER(event);

	/* Reports that asynchronous OpenGL support is unavailable. */
	rt_error(env, "OpenGL asynchronous accelerator support is not available.");
	return false;
}

/*
 * Fallback stub for OpenGL host-to-device copy when OpenGL is disabled.
 *
 * Always reports ACCEL_DISPATCH_FALLBACK.
 */
int
accel_opengl_copy_to(
	struct rt_env *env,
	struct rt_packed *resource,
	size_t offset,
	size_t size)
{
	UNUSED_PARAMETER(env);
	UNUSED_PARAMETER(resource);
	UNUSED_PARAMETER(offset);
	UNUSED_PARAMETER(size);

	/* Reports that the OpenGL backend is unavailable. */
	return ACCEL_DISPATCH_FALLBACK;
}

/*
 * Fallback stub for OpenGL device-to-host copy when OpenGL is disabled.
 *
 * Always reports ACCEL_DISPATCH_FALLBACK.
 */
int
accel_opengl_copy_from(
	struct rt_env *env,
	struct rt_packed *resource,
	size_t offset,
	size_t size)
{
	UNUSED_PARAMETER(env);
	UNUSED_PARAMETER(resource);
	UNUSED_PARAMETER(offset);
	UNUSED_PARAMETER(size);

	/* Reports that the OpenGL backend is unavailable. */
	return ACCEL_DISPATCH_FALLBACK;
}

/*
 * Fallback stub for asynchronous OpenGL copy when OpenGL is disabled.
 *
 * Always reports ACCEL_DISPATCH_FALLBACK.
 */
int
accel_opengl_copy_async(
	struct rt_env *env,
	bool to_accel,
	struct rt_packed *source,
	size_t source_offset,
	struct rt_packed *destination,
	size_t destination_offset,
	size_t size,
	struct accel_event *event)
{
	UNUSED_PARAMETER(env);
	UNUSED_PARAMETER(to_accel);
	UNUSED_PARAMETER(source);
	UNUSED_PARAMETER(source_offset);
	UNUSED_PARAMETER(destination);
	UNUSED_PARAMETER(destination_offset);
	UNUSED_PARAMETER(size);
	UNUSED_PARAMETER(event);

	/* Reports that the OpenGL backend is unavailable. */
	return ACCEL_DISPATCH_FALLBACK;
}

/*
 * Fallback stub for OpenGL CPU synchronization when OpenGL is disabled.
 *
 * Always succeeds with true.
 */
bool
accel_opengl_sync_cpu(
	struct rt_env *env,
	struct rt_func *func,
	uint32_t arg_count,
	struct rt_value *arg,
	bool before_call)
{
	UNUSED_PARAMETER(env);
	UNUSED_PARAMETER(func);
	UNUSED_PARAMETER(arg_count);
	UNUSED_PARAMETER(arg);
	UNUSED_PARAMETER(before_call);

	/* Succeeded: no OpenGL device state requires synchronization. */
	return true;
}

/*
 * Fallback stub for OpenGL backend cleanup when OpenGL is disabled.
 *
 * Performs no work.
 */
void
accel_opengl_cleanup(
	struct rt_vm *vm)
{
	UNUSED_PARAMETER(vm);
}
#endif

/*
 * Tears down runtime resources held by the active accelerator backend.
 *
 * Safe to call when no backend is selected or no cleanup hook is installed.
 */
void
accel_runtime_cleanup(
	struct rt_vm *vm)
{
	const struct accel_backend_ops *backend;

	/* Looks up the active backend and invokes its cleanup hook if present. */
	backend = accel_get_backend(vm);
	if (backend != NULL && backend->cleanup != NULL)
		backend->cleanup(vm);
}

/*
 * Deep-copies an accelerator kernel descriptor and its shader source strings.
 *
 * Resets backend_data in the clone so each cloned descriptor owns independent
 * GPU state.
 */
struct accel_kernel *
accel_kernel_clone(
	const struct accel_kernel *src)
{
	struct accel_kernel *dst;

	/* Preserves NULL when cloning an absent kernel descriptor. */
	if (src == NULL)
		return NULL;

	/* Allocates the destination kernel descriptor. */
	dst = noct_malloc(sizeof(*dst));
	if (dst == NULL)
		return NULL;

	/* Copies scalar metadata and clears owned pointers before duplicating them. */
	memcpy(dst, src, sizeof(*dst));
	dst->name = NULL;
	dst->source_name = NULL;
	dst->glsl = NULL;
	dst->hlsl = NULL;
	dst->backend_data = NULL;

	/* Duplicates the kernel entry-point name when present. */
	if (src->name != NULL) {
		dst->name = noct_strdup(src->name);
		if (dst->name == NULL)
			goto failed;
	}

	/* Duplicates the source file name when present. */
	if (src->source_name != NULL) {
		dst->source_name = noct_strdup(src->source_name);
		if (dst->source_name == NULL)
			goto failed;
	}

	/* Duplicates the GLSL shader source with a trailing NUL terminator. */
	if (src->glsl != NULL) {
		dst->glsl = noct_malloc(src->glsl_size + 1);
		if (dst->glsl == NULL)
			goto failed;

		memcpy(dst->glsl, src->glsl, src->glsl_size);
		dst->glsl[src->glsl_size] = '\0';
	}

	/* Duplicates the HLSL shader source with a trailing NUL terminator. */
	if (src->hlsl != NULL) {
		dst->hlsl = noct_malloc(src->hlsl_size + 1);
		if (dst->hlsl == NULL)
			goto failed;

		memcpy(dst->hlsl, src->hlsl, src->hlsl_size);
		dst->hlsl[src->hlsl_size] = '\0';
	}

	/* Succeeded: the caller owns the cloned kernel descriptor. */
	return dst;

failed:
	accel_kernel_free(dst);
	return NULL;
}

/*
 * Frees an accelerator kernel descriptor and its owned shader source buffers.
 *
 * Safe to call with a NULL pointer.
 */
void
accel_kernel_free(
	struct accel_kernel *kernel)
{
	/* Ignores a NULL kernel descriptor. */
	if (kernel == NULL)
		return;

	/* Releases the owned strings and the descriptor itself. */
	noct_free(kernel->name);
	noct_free(kernel->source_name);
	noct_free(kernel->glsl);
	noct_free(kernel->hlsl);
	noct_free(kernel);
}

/* Allocates a typed accelerator-resident Packed buffer from the length argument. */
static bool
accel_make_typed_resource(
	struct rt_env *env,
	int type,
	size_t element_width,
	const char *type_name)
{
	struct rt_value length_value;
	struct rt_value ret;
	size_t length;
	bool ok;

	/* Pins local temporaries across allocation and reads the element count. */
	noct_pin_local(env, 2, &length_value, &ret);
	ok = noct_get_arg_check_int_long(env, 0, &length_value, &length);
	if (!ok)
		return false;

	/* Rejects an empty accelerator buffer allocation. */
	if (length == 0) {
		rt_error(env, "Accel.%s(): element count is 0.", type_name);
		return false;
	}

	/* Rejects an element count whose byte size would overflow size_t. */
	if (length > SIZE_MAX / element_width) {
		rt_error(env, "Accel.%s(): element count is too large.", type_name);
		return false;
	}

	/* Allocates the Packed storage and marks it as an accelerator resource. */
	ok = rt_make_packed(env, &ret, type, length * element_width, length, NULL, NULL, NULL);
	if (!ok)
		return false;

	ret.val.packed->is_accel_resource = true;

	/* Stores the new resource as the intrinsic return value. */
	ok = noct_set_return(env, &ret);
	if (!ok)
		return false;

	noct_unpin_local(env, 2, &length_value, &ret);

	/* Succeeded: the typed accelerator resource is returned. */
	return true;
}

/* Intrinsic constructor for an int8 accelerator resource. */
static bool
rt_intrin_Accel_int8(
	struct rt_env *env)
{
	bool ok;

	/* Allocates an int8 accelerator resource. */
	ok = accel_make_typed_resource(env, NOCT_PACKED_INT8, 1, "int8");
	if (!ok)
		return false;

	/* Succeeded: the int8 accelerator resource is returned. */
	return true;
}

/* Intrinsic constructor for an int16 accelerator resource. */
static bool
rt_intrin_Accel_int16(
	struct rt_env *env)
{
	bool ok;

	/* Allocates an int16 accelerator resource. */
	ok = accel_make_typed_resource(env, NOCT_PACKED_INT16, 2, "int16");
	if (!ok)
		return false;

	/* Succeeded: the int16 accelerator resource is returned. */
	return true;
}

/* Intrinsic constructor for an int32 accelerator resource. */
static bool
rt_intrin_Accel_int32(
	struct rt_env *env)
{
	bool ok;

	/* Allocates an int32 accelerator resource. */
	ok = accel_make_typed_resource(env, NOCT_PACKED_INT32, 4, "int32");
	if (!ok)
		return false;

	/* Succeeded: the int32 accelerator resource is returned. */
	return true;
}

/* Intrinsic constructor for an int64 accelerator resource. */
static bool
rt_intrin_Accel_int64(
	struct rt_env *env)
{
	bool ok;

	/* Allocates an int64 accelerator resource. */
	ok = accel_make_typed_resource(env, NOCT_PACKED_INT64, 8, "int64");
	if (!ok)
		return false;

	/* Succeeded: the int64 accelerator resource is returned. */
	return true;
}

/* Intrinsic constructor for a uint8 accelerator resource. */
static bool
rt_intrin_Accel_uint8(
	struct rt_env *env)
{
	bool ok;

	/* Allocates a uint8 accelerator resource. */
	ok = accel_make_typed_resource(env, NOCT_PACKED_UINT8, 1, "uint8");
	if (!ok)
		return false;

	/* Succeeded: the uint8 accelerator resource is returned. */
	return true;
}

/* Intrinsic constructor for a uint16 accelerator resource. */
static bool
rt_intrin_Accel_uint16(
	struct rt_env *env)
{
	bool ok;

	/* Allocates a uint16 accelerator resource. */
	ok = accel_make_typed_resource(env, NOCT_PACKED_UINT16, 2, "uint16");
	if (!ok)
		return false;

	/* Succeeded: the uint16 accelerator resource is returned. */
	return true;
}

/* Intrinsic constructor for a uint32 accelerator resource. */
static bool
rt_intrin_Accel_uint32(
	struct rt_env *env)
{
	bool ok;

	/* Allocates a uint32 accelerator resource. */
	ok = accel_make_typed_resource(env, NOCT_PACKED_UINT32, 4, "uint32");
	if (!ok)
		return false;

	/* Succeeded: the uint32 accelerator resource is returned. */
	return true;
}

/* Intrinsic constructor for a uint64 accelerator resource. */
static bool
rt_intrin_Accel_uint64(
	struct rt_env *env)
{
	bool ok;

	/* Allocates a uint64 accelerator resource. */
	ok = accel_make_typed_resource(env, NOCT_PACKED_UINT64, 8, "uint64");
	if (!ok)
		return false;

	/* Succeeded: the uint64 accelerator resource is returned. */
	return true;
}

/* Intrinsic constructor for a float32 accelerator resource. */
static bool
rt_intrin_Accel_float32(
	struct rt_env *env)
{
	bool ok;

	/* Allocates a float32 accelerator resource. */
	ok = accel_make_typed_resource(env, NOCT_PACKED_FLOAT32, 4, "float32");
	if (!ok)
		return false;

	/* Succeeded: the float32 accelerator resource is returned. */
	return true;
}

/* Intrinsic constructor for a float64 accelerator resource. */
static bool
rt_intrin_Accel_float64(
	struct rt_env *env)
{
	bool ok;

	/* Allocates a float64 accelerator resource. */
	ok = accel_make_typed_resource(env, NOCT_PACKED_FLOAT64, 8, "float64");
	if (!ok)
		return false;

	/* Succeeded: the float64 accelerator resource is returned. */
	return true;
}

/* Returns the element byte width for a Packed storage element type. */
static size_t
accel_packed_element_width(
	int type)
{
	/* Maps each supported Packed element type to its byte width. */
	switch (type) {
	case NOCT_PACKED_INT8:
	case NOCT_PACKED_UINT8:
		return 1;
	case NOCT_PACKED_INT16:
	case NOCT_PACKED_UINT16:
		return 2;
	case NOCT_PACKED_INT32:
	case NOCT_PACKED_UINT32:
	case NOCT_PACKED_FLOAT32:
		return 4;
	case NOCT_PACKED_INT64:
	case NOCT_PACKED_UINT64:
	case NOCT_PACKED_FLOAT64:
		return 8;
	default:
		return 0;
	}
}

/* Validates a Packed buffer argument and computes its total byte size. */
static bool
accel_get_packed_bytes(
	struct rt_env *env,
	struct rt_value *value,
	const char *argument_name,
	bool require_accel,
	size_t *byte_size)
{
	size_t width;

	/* Ensures the argument is a non-NULL Packed buffer. */
	if (value->type != NOCT_VALUE_PACKED || value->val.packed == NULL) {
		rt_error(env, "%s is not Packed storage.", argument_name);
		return false;
	}

	/* Ensures the buffer matches the expected host or accelerator kind. */
	if (value->val.packed->is_accel_resource != require_accel) {
		rt_error(env, "%s has the wrong accelerator storage kind.", argument_name);
		return false;
	}

	/* Computes the element width and guards against byte-size overflow. */
	width = accel_packed_element_width(value->val.packed->type);
	if (width == 0 || value->val.packed->elem_size > SIZE_MAX / width) {
		rt_error(env, "%s has an invalid Packed element layout.", argument_name);
		return false;
	}

	*byte_size = value->val.packed->elem_size * width;

	/* Succeeded: *byte_size holds the validated buffer size in bytes. */
	return true;
}

/* Extracts and bounds-checks the arguments for a Packed buffer copy. */
static bool
accel_prepare_copy(
	struct rt_env *env,
	bool to_accel,
	struct accel_copy_op *op)
{
	struct rt_value source_offset_value;
	struct rt_value destination_offset_value;
	struct rt_value length_value;
	size_t source_size;
	size_t destination_size;
	bool ok;

	/* Reads the source buffer argument. */
	ok = noct_get_arg(env, 0, &op->source);
	if (!ok)
		return false;

	/* Reads the source byte offset argument. */
	ok = noct_get_arg_check_int_long(env, 1, &source_offset_value, &op->source_offset);
	if (!ok)
		return false;

	/* Reads the destination buffer argument. */
	ok = noct_get_arg(env, 2, &op->destination);
	if (!ok)
		return false;

	/* Reads the destination byte offset argument. */
	ok = noct_get_arg_check_int_long(env, 3, &destination_offset_value, &op->destination_offset);
	if (!ok)
		return false;

	/* Reads the byte length argument. */
	ok = noct_get_arg_check_int_long(env, 4, &length_value, &op->length);
	if (!ok)
		return false;

	/* Validates the source buffer storage kind and byte size. */
	ok = accel_get_packed_bytes(env, &op->source, "copy source", !to_accel, &source_size);
	if (!ok)
		return false;

	/* Validates the destination buffer storage kind and byte size. */
	ok = accel_get_packed_bytes(env, &op->destination, "copy destination", to_accel, &destination_size);
	if (!ok)
		return false;

	/* Rejects copy ranges that exceed either buffer's bounds. */
	if (op->source_offset > source_size ||
	    op->length > source_size - op->source_offset ||
	    op->destination_offset > destination_size ||
	    op->length > destination_size - op->destination_offset) {
		rt_error(env, "Accelerator copy range is out-of-bounds.");
		return false;
	}

	/* Succeeded: op holds validated copy operands and byte bounds. */
	return true;
}

/* Executes a synchronous copy between host and accelerator Packed buffers. */
static bool
accel_execute_copy(
	struct rt_env *env,
	bool to_accel,
	struct accel_copy_op *op)
{
	int copy_result;

	/* Pulls device data into the host mirror before copying from an accelerator. */
	if (!to_accel) {
		copy_result = accel_backend_copy(env,
						 false,
						 op->source.val.packed,
						 op->source_offset,
						 op->length);
		if (copy_result == ACCEL_DISPATCH_ERROR)
			return false;
	}

	/* Copies the requested byte range between the Packed backing buffers. */
	memmove((char *)op->destination.val.packed->packed_buffer + op->destination_offset,
		(char *)op->source.val.packed->packed_buffer + op->source_offset,
		op->length);

	/* Pushes the updated host mirror to the device after copying to an accelerator. */
	if (to_accel) {
		copy_result = accel_backend_copy(env,
						 true,
						 op->destination.val.packed,
						 op->destination_offset,
						 op->length);
		if (copy_result == ACCEL_DISPATCH_ERROR)
			return false;
	}

	/* Succeeded: the host and accelerator buffers reflect the copy. */
	return true;
}

/* Implements synchronous copyToAccel and copyFromAccel intrinsics. */
static bool
accel_copy(
	struct rt_env *env,
	bool to_accel)
{
	struct accel_copy_op op;
	struct rt_value ret;
	bool ok;

	/* Validates and bounds-checks the copy arguments. */
	ok = accel_prepare_copy(env, to_accel, &op);
	if (!ok)
		return false;

	/* Executes the synchronous copy operation. */
	ok = accel_execute_copy(env, to_accel, &op);
	if (!ok)
		return false;

	/* Returns 0 to indicate synchronous copy completion. */
	ret.type = NOCT_VALUE_INT;
	ret.val.i = 0;
	ok = noct_set_return(env, &ret);
	if (!ok)
		return false;

	/* Succeeded: the synchronous copy returned 0. */
	return true;
}

/* Intrinsic entry point for Accel.copyToAccel. */
static bool
rt_intrin_Accel_copyToAccel(
	struct rt_env *env)
{
	bool ok;

	/* Copies from a host Packed buffer to an accelerator resource. */
	ok = accel_copy(env, true);
	if (!ok)
		return false;

	/* Succeeded: the host-to-accelerator copy completed. */
	return true;
}

/* Intrinsic entry point for Accel.copyFromAccel. */
static bool
rt_intrin_Accel_copyFromAccel(
	struct rt_env *env)
{
	bool ok;

	/* Copies from an accelerator resource to a host Packed buffer. */
	ok = accel_copy(env, false);
	if (!ok)
		return false;

	/* Succeeded: the accelerator-to-host copy completed. */
	return true;
}

/* Implements asynchronous copyToAccelAsync and copyFromAccelAsync intrinsics. */
static bool
accel_copy_async(
	struct rt_env *env,
	bool to_accel)
{
	struct accel_copy_op op;
	struct rt_value ret;
	struct accel_event *event;
	uint32_t event_id;
	int copy_result;
	const struct accel_backend_ops *backend;
	bool ok;

	/* Validates and bounds-checks the copy arguments. */
	ok = accel_prepare_copy(env, to_accel, &op);
	if (!ok)
		return false;

	/* Reserves an event slot to track the asynchronous copy. */
	ok = accel_reserve_event(env, &event_id, &event);
	if (!ok)
		return false;

	/* Submits the copy asynchronously when the active backend supports it. */
	copy_result = ACCEL_DISPATCH_FALLBACK;
	backend = accel_get_backend(env->vm);
	if (env->vm->config.accel_enable &&
	    backend != NULL &&
	    backend->copy_async != NULL) {
		event->backend = backend;
		copy_result = backend->copy_async(env,
						  to_accel,
						  op.source.val.packed,
						  op.source_offset,
						  op.destination.val.packed,
						  op.destination_offset,
						  op.length,
						  event);
	}

	/* Releases the reserved event slot when backend submission fails. */
	if (copy_result == ACCEL_DISPATCH_ERROR) {
		event->state = ACCEL_EVENT_FREE;
		return false;
	}

	/* Falls back to a synchronous copy when no async backend handled it. */
	if (copy_result == ACCEL_DISPATCH_FALLBACK) {
		ok = accel_execute_copy(env, to_accel, &op);
		if (!ok) {
			event->state = ACCEL_EVENT_FREE;
			return false;
		}
		event->state = ACCEL_EVENT_COMPLETE;
	} else {
		/* Marks events with backend state as submitted, otherwise complete. */
		if (event->backend_data != NULL)
			event->state = ACCEL_EVENT_SUBMITTED;
		else
			event->state = ACCEL_EVENT_COMPLETE;
	}

	/* Returns the event identifier for joining the asynchronous copy. */
	ret.type = NOCT_VALUE_INT;
	ret.val.i = (int)event_id;
	ok = noct_set_return(env, &ret);
	if (!ok)
		return false;

	/* Succeeded: the asynchronous copy event identifier is returned. */
	return true;
}

/* Intrinsic entry point for Accel.copyToAccelAsync. */
static bool
rt_intrin_Accel_copyToAccelAsync(
	struct rt_env *env)
{
	bool ok;

	/* Submits an asynchronous copy from host to accelerator storage. */
	ok = accel_copy_async(env, true);
	if (!ok)
		return false;

	/* Succeeded: the asynchronous copy event identifier is returned. */
	return true;
}

/* Intrinsic entry point for Accel.copyFromAccelAsync. */
static bool
rt_intrin_Accel_copyFromAccelAsync(
	struct rt_env *env)
{
	bool ok;

	/* Submits an asynchronous copy from accelerator to host storage. */
	ok = accel_copy_async(env, false);
	if (!ok)
		return false;

	/* Succeeded: the asynchronous copy event identifier is returned. */
	return true;
}

/* Intrinsic entry point for Accel.call. */
static bool
rt_intrin_Accel_call(
	struct rt_env *env)
{
	struct rt_value kernel_value;
	struct rt_value arg[NOCT_ARG_MAX];
	struct rt_value ignored;
	uint32_t argc;
	uint32_t i;
	int dispatch_result;
	const char *backend_name;
	bool ok;

	/* Verifies that at least the kernel argument was supplied. */
	argc = env->frame->arg_count;
	if (argc < 1 || argc > NOCT_ARG_MAX) {
		rt_error(env, "Accel.call(): invalid argument count.");
		return false;
	}

	/* Ensures the first argument is a managed accelerator function. */
	kernel_value = env->frame->tmpvar[0];
	if (kernel_value.type != NOCT_VALUE_FUNC ||
	    kernel_value.val.func->func_kind != NOCT_FUNC_ACCEL) {
		rt_error(env, "Accel.call(): first argument is not an accelerator function.");
		return false;
	}

	/* Collects the kernel arguments following the function value. */
	for (i = 1; i < argc; i++)
		arg[i - 1] = env->frame->tmpvar[i];

	/* Validates argument types, storage kinds, aliasing, and buffer ranges. */
	ok = accel_preflight_call(env, kernel_value.val.func, argc - 1, arg);
	if (!ok)
		return false;

	/* Refuses execution when GPU acceleration is disabled on the VM. */
	if (!env->vm->config.accel_enable) {
		rt_error(env, "Accel.call(): GPU accelerator is disabled; __accel func has no CPU fallback.");
		return false;
	}

	/* Refuses execution when the function has no eligible compiled GPU kernel. */
	if (kernel_value.val.func->accel_program == NULL ||
	    kernel_value.val.func->accel_kernel == NULL ||
	    !kernel_value.val.func->accel_kernel->eligible) {
		rt_error(env, "Accel.call(): accelerator function has no executable GPU program.");
		return false;
	}

	/* Dispatches the managed accelerator function on the active backend. */
	dispatch_result = accel_backend_dispatch(env, kernel_value.val.func, argc - 1, arg);
	if (dispatch_result == ACCEL_DISPATCH_ERROR)
		return false;

	/* Reports a backend rejection or unavailability as a runtime error. */
	if (dispatch_result != ACCEL_DISPATCH_OK) {
		backend_name = accel_backend_name(env);
		rt_error(env, "Accel.call(): %s backend is unavailable or rejected the GPU program.", backend_name);
		return false;
	}

	/* Returns 0 to complete the Accel.call intrinsic. */
	ignored.type = NOCT_VALUE_INT;
	ignored.val.i = 0;
	ok = noct_set_return(env, &ignored);
	if (!ok)
		return false;

	/* Succeeded: the managed accelerator kernel finished executing. */
	return true;
}

/* Validates argument types, aliasing, and loop-derived buffer bounds for Accel.call. */
static bool
accel_preflight_call(
	struct rt_env *env,
	struct rt_func *func,
	uint32_t arg_count,
	struct rt_value *arg)
{
	uint32_t i;
	uint32_t j;
	struct accel_kernel *kernel;
	int64_t count;
	int64_t required_end;
	int transport;
	struct accel_param_range *range;

	/* Ensures the supplied argument count matches the kernel signature. */
	if (arg_count != func->param_count) {
		rt_error(env, "Accel.call(): function arguments do not match.");
		return false;
	}

	/* Validates each parameter's type, storage kind, and non-aliasing invariant. */
	for (i = 0; i < arg_count; i++) {
		transport = func->param_accel_transport[i];
		if (transport == ACCEL_TRANSPORT_SCALAR) {
			if (func->param_type[i] >= 0 && arg[i].type != func->param_type[i]) {
				rt_error(env, "Accel.call(): scalar argument type does not match.");
				return false;
			}
			continue;
		}
		if (arg[i].type != NOCT_VALUE_PACKED || arg[i].val.packed == NULL) {
			rt_error(env, "Accel.call(): buffer argument is not Packed storage.");
			return false;
		}
		if (transport == ACCEL_TRANSPORT_DEVICE_PTR && !arg[i].val.packed->is_accel_resource) {
			rt_error(env, "Accel.call(): _ptr argument is not an Accel resource.");
			return false;
		}
		if ((transport == ACCEL_TRANSPORT_COPY_IN || transport == ACCEL_TRANSPORT_COPY_OUT) &&
		    arg[i].val.packed->is_accel_resource) {
			rt_error(env, "Accel.call(): _in/_out require host Packed storage; use _ptr for an Accel resource.");
			return false;
		}
		if (func->param_packed_type[i] >= 0 &&
		    arg[i].val.packed->type != func->param_packed_type[i]) {
			rt_error(env, "Accel.call(): buffer element type does not match.");
			return false;
		}

		/* Rejects any Packed buffer aliased across two buffer parameters. */
		for (j = 0; j < i; j++) {
			if (func->param_accel_transport[j] != ACCEL_TRANSPORT_SCALAR &&
			    arg[j].type == NOCT_VALUE_PACKED &&
			    arg[j].val.packed == arg[i].val.packed) {
				rt_error(env, "Accel.call(): restricted buffer arguments must not alias.");
				return false;
			}
		}
	}

	/* Skips managed loop range checks when no dispatch parameter metadata exists. */
	kernel = func->accel_kernel;
	if (kernel == NULL || !kernel->eligible || kernel->dispatch_param < 0)
		return true;

	/* Ensures the managed loop count parameter is a non-negative integer. */
	if (arg[kernel->dispatch_param].type != NOCT_VALUE_INT ||
	    arg[kernel->dispatch_param].val.i < 0) {
		rt_error(env, "Accel.call(): managed loop range must be non-negative.");
		return false;
	}

	/* Zero-iteration dispatches access no buffer elements. */
	count = arg[kernel->dispatch_param].val.i;
	if (count == 0)
		return true;

	/* Verifies that every accessed buffer covers the analyzed index range. */
	for (i = 0; i < arg_count; i++) {
		range = &kernel->param_range[i];
		if (range->status != ACCEL_RANGE_COMPLETE || !range->has_access)
			continue;
		if (range->min_offset < 0 ||
		    (range->max_offset > 0 && count > ACCEL_API_INT64_MAX - range->max_offset)) {
			rt_error(env, "Accel.call(): required buffer range overflows.");
			return false;
		}
		required_end = count + range->max_offset;
		if (required_end < 0 ||
		    arg[i].type != NOCT_VALUE_PACKED ||
		    (uint64_t)required_end > (uint64_t)arg[i].val.packed->elem_size) {
			rt_error(env, "Accel.call(): buffer is shorter than the managed kernel required range.");
			return false;
		}
	}

	/* Succeeded: all arguments and buffer ranges satisfy preflight checks. */
	return true;
}

/* Returns the human-readable name of the active accelerator backend. */
static const char *
accel_backend_name(
	struct rt_env *env)
{
	const struct accel_backend_ops *backend;

	/* Looks up the active backend and returns its name when present. */
	backend = accel_get_backend(env->vm);
	if (backend != NULL)
		return backend->name;

	/* Reports that no accelerator backend is active. */
	return "disabled";
}

/* Dispatches a managed accelerator kernel through the active backend. */
static int
accel_backend_dispatch(
	struct rt_env *env,
	struct rt_func *func,
	uint32_t arg_count,
	struct rt_value *arg)
{
	const struct accel_backend_ops *backend;
	int dispatch_result;

	/* Falls back when no backend or dispatch hook is installed. */
	backend = accel_get_backend(env->vm);
	if (backend == NULL || backend->dispatch == NULL)
		return ACCEL_DISPATCH_FALLBACK;

	/* Invokes the backend's synchronous kernel dispatch hook. */
	dispatch_result = backend->dispatch(env, func, arg_count, arg);
	return dispatch_result;
}

/* Synchronizes a host/device Packed buffer mirror through the active backend. */
static int
accel_backend_copy(
	struct rt_env *env,
	bool to_accel,
	struct rt_packed *resource,
	size_t offset,
	size_t size)
{
	const struct accel_backend_ops *backend;
	int copy_result;

	/* Skips backend synchronization when acceleration is disabled. */
	if (!env->vm->config.accel_enable)
		return ACCEL_DISPATCH_FALLBACK;

	/* Skips backend synchronization when no backend is selected. */
	backend = accel_get_backend(env->vm);
	if (backend == NULL)
		return ACCEL_DISPATCH_FALLBACK;

	/* Transfers host data to the device when copying to an accelerator. */
	if (to_accel && backend->copy_to != NULL) {
		copy_result = backend->copy_to(env, resource, offset, size);
		return copy_result;
	}

	/* Transfers device data to the host when copying from an accelerator. */
	if (!to_accel && backend->copy_from != NULL) {
		copy_result = backend->copy_from(env, resource, offset, size);
		return copy_result;
	}

	/* Reports fallback when the backend provides no matching copy hook. */
	return ACCEL_DISPATCH_FALLBACK;
}

/* Reserves an event table slot and mints a non-zero generation-tagged ID. */
static bool
accel_reserve_event(
	struct rt_env *env,
	uint32_t *event_id,
	struct accel_event **ret_event)
{
	uint32_t i;
	struct accel_event *event;

	/* Scans the VM event table for a free or already-joined slot. */
	for (i = 0; i < ACCEL_EVENT_MAX; i++) {
		event = &env->vm->accel_event[i];
		if (event->state != ACCEL_EVENT_FREE &&
		    event->state != ACCEL_EVENT_JOINED)
			continue;

		/*
		 * Advances the slot generation and skips 0 so valid event IDs
		 * remain strictly positive and detect stale joins.
		 */
		event->generation++;
		if (event->generation == 0)
			event->generation = 1;

		event->state = ACCEL_EVENT_RESERVED;
		event->output.type = NOCT_VALUE_INT;
		event->output.val.i = 0;
		event->output_pinned = false;
		event->retained_count = 0;
		event->backend_data = NULL;
		event->backend = NULL;
		*event_id = event->generation * ACCEL_EVENT_MAX + i;
		*ret_event = event;

		/* Succeeded: the caller holds the reserved event slot. */
		return true;
	}

	/* Reports that all event slots are currently in flight. */
	rt_error(env, "Accelerator event table is full.");
	return false;
}

/* Intrinsic entry point for Accel.dispatchAsync. */
static bool
rt_intrin_Accel_dispatchAsync(
	struct rt_env *env)
{
	struct rt_value kernel_value;
	struct rt_value grid_value;
	struct rt_value block_value;
	struct rt_value arg[NOCT_ARG_MAX];
	struct rt_value ret;
	struct rt_func *func;
	struct accel_event *event;
	uint32_t argc;
	uint32_t arg_count;
	uint32_t event_id;
	uint32_t i;
	uint32_t j;
	int result;
	const struct accel_backend_ops *backend;
	bool ok;

	/* Verifies that kernel, grid, and block arguments were supplied. */
	argc = env->frame->arg_count;
	if (argc < 3 || argc > NOCT_ARG_MAX) {
		rt_error(env, "Accel.dispatchAsync(): invalid argument count.");
		return false;
	}

	/* Validates that the first argument is a raw __gpu kernel function. */
	kernel_value = env->frame->tmpvar[0];
	grid_value = env->frame->tmpvar[1];
	block_value = env->frame->tmpvar[2];
	if (kernel_value.type != NOCT_VALUE_FUNC ||
	    kernel_value.val.func->func_kind != NOCT_FUNC_GPU) {
		rt_error(env, "Accel.dispatchAsync(): first argument is not a gpu function.");
		return false;
	}

	/* Validates that grid and block dimensions are positive integers. */
	if (grid_value.type != NOCT_VALUE_INT ||
	    grid_value.val.i <= 0 ||
	    block_value.type != NOCT_VALUE_INT ||
	    block_value.val.i <= 0) {
		rt_error(env, "Accel.dispatchAsync(): grid and block must be positive integers.");
		return false;
	}

	/* Verifies that the remaining argument count matches the kernel signature. */
	func = kernel_value.val.func;
	arg_count = argc - 3;
	if (arg_count != func->param_count) {
		rt_error(env, "Accel.dispatchAsync(): function arguments do not match.");
		return false;
	}

	/* Validates each kernel argument and checks for aliased _ptr resources. */
	for (i = 0; i < arg_count; i++) {
		arg[i] = env->frame->tmpvar[i + 3];
		if (func->param_accel_transport[i] == ACCEL_TRANSPORT_SCALAR) {
			if (arg[i].type != func->param_type[i]) {
				rt_error(env, "Accel.dispatchAsync(): scalar argument type does not match.");
				return false;
			}
			continue;
		}
		if (func->param_accel_transport[i] != ACCEL_TRANSPORT_DEVICE_PTR ||
		    arg[i].type != NOCT_VALUE_PACKED ||
		    arg[i].val.packed == NULL ||
		    !arg[i].val.packed->is_accel_resource ||
		    arg[i].val.packed->type != func->param_packed_type[i]) {
			rt_error(env, "Accel.dispatchAsync(): _ptr argument type/storage does not match.");
			return false;
		}

		/* Rejects any accelerator resource aliased across two _ptr parameters. */
		for (j = 0; j < i; j++) {
			if (func->param_accel_transport[j] == ACCEL_TRANSPORT_DEVICE_PTR &&
			    arg[j].val.packed == arg[i].val.packed) {
				rt_error(env, "Accel.dispatchAsync(): accelerator buffer arguments must not alias.");
				return false;
			}
		}
	}

	/* Ensures the active backend supports asynchronous raw GPU dispatch. */
	backend = accel_get_backend(env->vm);
	if (!env->vm->config.accel_enable ||
	    backend == NULL ||
	    backend->dispatch_raw_async == NULL ||
	    backend->join == NULL) {
		rt_error(env, "Accel.dispatchAsync(): __gpu func requires the OpenGL backend or DirectX 12 backend.");
		return false;
	}

	/* Reserves an event slot and retains the kernel and arguments until join. */
	ok = accel_reserve_event(env, &event_id, &event);
	if (!ok)
		return false;

	event->backend = backend;
	event->retained[0] = kernel_value;
	for (i = 0; i < arg_count; i++)
		event->retained[i + 1] = arg[i];
	event->retained_count = arg_count + 1;

	/* Submits the raw GPU dispatch to the active backend. */
	result = backend->dispatch_raw_async(env,
					       func,
					       (uint32_t)grid_value.val.i,
					       (uint32_t)block_value.val.i,
					       arg_count,
					       arg,
					       event);
	if (result != ACCEL_DISPATCH_OK) {
		event->retained_count = 0;
		event->state = ACCEL_EVENT_FREE;
		return false;
	}

	/* Marks the event as submitted and returns its identifier to the caller. */
	event->state = ACCEL_EVENT_SUBMITTED;
	ret.type = NOCT_VALUE_INT;
	ret.val.i = (int)event_id;
	ok = noct_set_return(env, &ret);
	if (!ok)
		return false;

	/* Succeeded: the asynchronous GPU dispatch event ID is returned. */
	return true;
}

/* Intrinsic entry point for $Accel.dispatchSync. */
static bool
rt_intrin_Accel_dispatchSync(
	struct rt_env *env)
{
	struct rt_value event_value;
	struct rt_value ret;
	struct accel_event *event;
	uint32_t id;
	uint32_t index;
	uint32_t generation;
	bool ok;

	/* Launches the GPU kernel asynchronously to obtain an event handle. */
	ok = rt_intrin_Accel_dispatchAsync(env);
	if (!ok)
		return false;

	/* Reads back the event handle returned by dispatchAsync. */
	event_value = env->frame->tmpvar[0];
	if (event_value.type != NOCT_VALUE_INT || event_value.val.i <= 0) {
		rt_error(env, "Synchronous gpu launch did not produce an event.");
		return false;
	}

	/* Resolves the event slot and checks that it is still submitted. */
	id = (uint32_t)event_value.val.i;
	index = id % ACCEL_EVENT_MAX;
	generation = id / ACCEL_EVENT_MAX;
	event = &env->vm->accel_event[index];
	if (event->generation != generation ||
	    event->state != ACCEL_EVENT_SUBMITTED) {
		rt_error(env, "Synchronous gpu launch produced a stale event.");
		return false;
	}

	/* Waits for the GPU dispatch to complete and retires the event. */
	ok = false;
	if (event->backend != NULL && event->backend->join != NULL)
		ok = event->backend->join(env, event);

	/* Consumes the event and releases retained values regardless of join status. */
	event->retained_count = 0;
	event->state = ACCEL_EVENT_JOINED;
	if (!ok)
		return false;

	/* Returns 0 to complete the synchronous dispatch. */
	ret.type = NOCT_VALUE_INT;
	ret.val.i = 0;
	ok = noct_set_return(env, &ret);
	if (!ok)
		return false;

	/* Succeeded: the synchronous GPU dispatch completed. */
	return true;
}

/* Intrinsic entry point for Accel.join. */
static bool
rt_intrin_Accel_join(
	struct rt_env *env)
{
	struct rt_value id_value;
	struct rt_value ret;
	struct accel_event *event;
	uint32_t id;
	uint32_t index;
	uint32_t generation;
	bool ok;

	/* Reads and validates the event identifier argument. */
	ok = noct_get_arg(env, 0, &id_value);
	if (!ok || id_value.type != NOCT_VALUE_INT || id_value.val.i <= 0) {
		rt_error(env, "Accel.join(): invalid event ID.");
		return false;
	}

	/* Resolves the event slot and checks that it has not been consumed. */
	id = (uint32_t)id_value.val.i;
	index = id % ACCEL_EVENT_MAX;
	generation = id / ACCEL_EVENT_MAX;
	event = &env->vm->accel_event[index];
	if (event->generation != generation ||
	    (event->state != ACCEL_EVENT_COMPLETE &&
	     event->state != ACCEL_EVENT_SUBMITTED)) {
		rt_error(env, "Accel.join(): stale or already consumed event ID.");
		return false;
	}

	/* Waits on the backend only when the event is still in flight. */
	ok = true;
	if (event->state == ACCEL_EVENT_SUBMITTED) {
		if (event->backend == NULL || event->backend->join == NULL) {
			rt_error(env, "Accel.join(): event backend is unavailable.");
			ok = false;
		} else {
			ok = event->backend->join(env, event);
		}
	}

	/* A join always consumes the event, including a failed device wait. */
	event->state = ACCEL_EVENT_JOINED;
	event->retained_count = 0;
	if (!ok)
		return false;

	/* Returns 0 to indicate the joined operation has completed. */
	ret.type = NOCT_VALUE_INT;
	ret.val.i = 0;
	ok = noct_set_return(env, &ret);
	if (!ok)
		return false;

	/* Succeeded: the event has been joined and consumed. */
	return true;
}
