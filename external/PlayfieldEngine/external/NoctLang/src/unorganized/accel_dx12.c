/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/* Headless synchronous DirectX 12 compute backend. */

#include "../core/runtime.h"

#define CINTERFACE
#define COBJMACROS
#include <windows.h>
#include <dxgi1_6.h>
#include <directx/d3d12.h>
#include <d3dcompiler.h>

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Maximum UAV descriptors reserved per command list submission. */
#define ACCEL_DX12_MAX_DESCRIPTORS	(ACCEL_PROGRAM_MAX_STEPS * NOCT_ARG_MAX * 8U)

/* Maximum thread-group count per dispatch dimension in Direct3D 12. */
#define ACCEL_DX12_MAX_GROUPS		65535U

struct accel_dx12_resource;

/*
 * Per-VM DirectX 12 device, queue, and fence state.
 *
 * One instance is lazily created on the VM and kept alive until
 * accel_dx12_cleanup() releases all persistent resources and COM objects.
 */
struct accel_dx12_runtime {
	IDXGIFactory1 *factory;
	IDXGIAdapter1 *adapter;
	ID3D12Device *device;
	ID3D12CommandQueue *queue;
	ID3D12Fence *fence;
	HANDLE fence_event;
	UINT64 next_fence;
	char device_name[256];
	struct accel_dx12_resource *resources;
	bool unavailable;
};

/*
 * Compiled DirectX 12 compute pipeline specialized for a local group size.
 *
 * Pipelines are cached in a singly linked list on accel_kernel::backend_data
 * and freed when accel_dx12_cleanup() tears down the VM.
 */
struct accel_dx12_pipeline {
	ID3D12RootSignature *root_signature;
	ID3D12PipelineState *pipeline;
	uint32_t descriptor_count;
	uint32_t root_constant_count;
	uint32_t descriptor_root;
	uint32_t constant_root;
	uint32_t local_size;
	struct accel_dx12_pipeline *next;
};

/*
 * GPU or staging buffer allocation together with its tracked resource state.
 *
 * Transient buffers live for a single command submission, while persistent
 * device buffers are owned by an enclosing accel_dx12_resource.
 */
struct accel_dx12_buffer {
	ID3D12Resource *resource;
	UINT64 size;
	uint32_t elements;
	D3D12_RESOURCE_STATES state;
};

/*
 * Persistent device buffer associated with a packed array.
 *
 * Linked onto accel_dx12_runtime::resources so all GPU allocations are
 * reclaimed together at VM teardown.
 */
struct accel_dx12_resource {
	struct accel_dx12_buffer storage;
	struct accel_dx12_resource *next;
};

/*
 * Single-use compute command allocator, command list, and descriptor heap.
 *
 * Created for one submission and released after its fence completes or on
 * error.
 */
struct accel_dx12_command {
	ID3D12CommandAllocator *allocator;
	ID3D12GraphicsCommandList *list;
	ID3D12DescriptorHeap *heap;
	uint32_t descriptor_cursor;
	uint32_t descriptor_capacity;
	UINT descriptor_increment;
};

/*
 * In-flight asynchronous DirectX 12 dispatch or copy operation.
 *
 * Stored on accel_event::backend_data until accel_dx12_join() waits on the
 * fence, finishes any readback copy, and frees the command resources.
 */
struct accel_dx12_submission {
	struct accel_dx12_command command;
	UINT64 fence_value;
	struct accel_dx12_buffer staging;
	struct rt_packed *source;
	struct rt_packed *destination;
	size_t source_offset;
	size_t destination_offset;
	size_t size;
	bool download;
};

static size_t accel_dx12_element_width(int type);
static void accel_dx12_utf8_name(const WCHAR *source, char *destination, size_t destination_size);
static void accel_dx12_destroy_runtime(struct accel_dx12_runtime *dx);
static struct accel_dx12_runtime *accel_dx12_get_runtime(struct rt_env *env);
static bool accel_dx12_make_pipeline(struct rt_env *env, struct accel_dx12_runtime *dx, struct accel_kernel *kernel, uint32_t local_size);
static bool accel_dx12_make_buffer(struct accel_dx12_runtime *dx, UINT64 size, D3D12_HEAP_TYPE heap_type, D3D12_RESOURCE_STATES state, bool unordered_access, struct accel_dx12_buffer *buffer);
static void accel_dx12_free_buffer(struct accel_dx12_buffer *buffer);
static bool accel_dx12_begin_command(struct accel_dx12_runtime *dx, uint32_t descriptors, struct accel_dx12_command *command);
static void accel_dx12_free_command(struct accel_dx12_command *command);
static bool accel_dx12_submit(struct accel_dx12_runtime *dx, struct accel_dx12_command *command, UINT64 *fence_value);
static bool accel_dx12_wait(struct accel_dx12_runtime *dx, UINT64 fence_value);
static bool accel_dx12_execute(struct accel_dx12_runtime *dx, struct accel_dx12_command *command);
static void accel_dx12_transition(struct accel_dx12_command *command, struct accel_dx12_buffer *buffer, D3D12_RESOURCE_STATES state);
static void accel_dx12_uav_barrier(struct accel_dx12_command *command);
static bool accel_dx12_copy_range(struct accel_dx12_runtime *dx, struct accel_dx12_buffer *storage, void *host, size_t offset, size_t size, bool upload);
static struct accel_dx12_resource *accel_dx12_get_resource(struct rt_env *env, struct rt_packed *packed);
static bool accel_dx12_record_dispatch(struct accel_dx12_runtime *dx, struct accel_dx12_command *command, struct accel_kernel *kernel, struct accel_dx12_buffer **binding, const uint32_t *constants, uint32_t group_count);
static int accel_dx12_dispatch_program(struct rt_env *env, struct rt_func *func, uint32_t arg_count, struct rt_value *arg);

/*
 * Lists all DirectX 12 capable DXGI adapters to standard output.
 *
 * Probes each enumerated adapter for feature level 11.0 support and prints its
 * index, UTF-8 name, dedicated video memory, and software flag.
 */
bool
accel_dx12_list_devices(void)
{
	IDXGIFactory1 *factory;
	IDXGIAdapter1 *adapter;
	ID3D12Device *device;
	DXGI_ADAPTER_DESC1 desc;
	char name[256];
	UINT index;
	HRESULT hr;
	bool found;
	const char *software_tag;

	/* Creates the DXGI factory used to enumerate display adapters. */
	factory = NULL;
	hr = CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory);
	if (FAILED(hr))
		return false;

	/* Probes every adapter and prints those that support D3D12. */
	found = false;
	for (index = 0; ; index++) {
		adapter = NULL;
		hr = IDXGIFactory1_EnumAdapters1(factory, index, &adapter);
		if (hr == DXGI_ERROR_NOT_FOUND)
			break;

		/* Skips null adapter slots returned by the enumerator. */
		if (adapter == NULL)
			continue;

		/* Reads the adapter descriptor and tests D3D12 device creation. */
		memset(&desc, 0, sizeof(desc));
		hr = IDXGIAdapter1_GetDesc1(adapter, &desc);
		if (SUCCEEDED(hr)) {
			device = NULL;
			hr = D3D12CreateDevice((IUnknown *)adapter,
					       D3D_FEATURE_LEVEL_11_0,
					       &IID_ID3D12Device,
					       (void **)&device);
			if (SUCCEEDED(hr)) {
				accel_dx12_utf8_name(desc.Description, name, sizeof(name));
				if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0)
					software_tag = "  software";
				else
					software_tag = "";
				printf("%u  %s  %llu MiB%s\n",
				       index,
				       name,
				       (unsigned long long)(desc.DedicatedVideoMemory / (1024 * 1024)),
				       software_tag);
				ID3D12Device_Release(device);
				found = true;
			}
		}

		IDXGIAdapter1_Release(adapter);
	}

	IDXGIFactory1_Release(factory);

	/* Reports that no usable DirectX 12 adapter was found. */
	if (!found)
		return false;

	/* Succeeded: at least one DirectX 12 adapter was listed. */
	return true;
}

/*
 * Dispatches a compiled accelerator program on DirectX 12.
 *
 * Falls back immediately when the function has no lowered accel_program.
 */
int
accel_dx12_dispatch(
	struct rt_env *env,
	struct rt_func *func,
	uint32_t arg_count,
	struct rt_value *arg)
{
	int result;

	/* Rejects functions without an accelerated program plan. */
	if (func->accel_program == NULL)
		return ACCEL_DISPATCH_FALLBACK;

	/* Executes the multi-step program through the DirectX 12 backend. */
	result = accel_dx12_dispatch_program(env, func, arg_count, arg);
	if (result != ACCEL_DISPATCH_OK)
		return result;

	/* Succeeded: the accelerated program finished on DirectX 12. */
	return ACCEL_DISPATCH_OK;
}

/*
 * Dispatches a raw GPU kernel synchronously or asynchronously on DirectX 12.
 *
 * When event is non-NULL, the command list is submitted and the fence state
 * is stored on the event for a later accel_dx12_join().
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
	struct accel_dx12_runtime *dx;
	struct accel_dx12_pipeline *pipeline;
	struct accel_dx12_command command;
	struct accel_dx12_buffer *binding[NOCT_ARG_MAX];
	struct accel_dx12_resource *resource;
	struct accel_dx12_submission *submission;
	uint32_t constants[NOCT_ARG_MAX + 2];
	uint32_t constant_count;
	uint32_t i;
	int result;
	bool ok;

	/* Validates that the target is a raw GPU kernel within launch limits. */
	if (func->accel_kernel == NULL ||
	    func->accel_kernel->func_kind != NOCT_FUNC_GPU ||
	    arg_count != func->accel_kernel->param_count ||
	    grid_size == 0 ||
	    grid_size > ACCEL_DX12_MAX_GROUPS ||
	    block_size == 0 ||
	    block_size > 1024)
		return ACCEL_DISPATCH_FALLBACK;

	/* Acquires the DirectX 12 runtime for this VM. */
	dx = accel_dx12_get_runtime(env);
	if (dx == NULL)
		return ACCEL_DISPATCH_FALLBACK;

	/* Compiles or reuses the compute pipeline for the requested block size. */
	ok = accel_dx12_make_pipeline(env, dx, func->accel_kernel, block_size);
	if (!ok)
		return ACCEL_DISPATCH_FALLBACK;

	/* Allocates a command list sized for the kernel's descriptor table. */
	pipeline = func->accel_kernel->backend_data;
	memset(binding, 0, sizeof(binding));
	memset(&command, 0, sizeof(command));
	submission = NULL;
	ok = accel_dx12_begin_command(dx, pipeline->descriptor_count, &command);
	if (!ok)
		return ACCEL_DISPATCH_FALLBACK;

	/* Packs dispatch geometry and kernel parameters into root constants and UAVs. */
	result = ACCEL_DISPATCH_FALLBACK;
	constant_count = 0;
	constants[constant_count++] = grid_size;
	constants[constant_count++] = block_size;
	for (i = 0; i < arg_count; i++) {
		if (func->accel_kernel->param_transport[i] == ACCEL_TRANSPORT_SCALAR) {
			if (arg[i].type == NOCT_VALUE_FLOAT)
				memcpy(&constants[constant_count], &arg[i].val.f, 4);
			else
				constants[constant_count] = (uint32_t)arg[i].val.i;
			constant_count++;
			continue;
		}

		resource = accel_dx12_get_resource(env, arg[i].val.packed);
		if (resource == NULL)
			goto cleanup;

		binding[i] = &resource->storage;
		accel_dx12_transition(&command, binding[i], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	}

	/* Records the compute dispatch and a trailing UAV barrier. */
	ok = accel_dx12_record_dispatch(dx,
					&command,
					func->accel_kernel,
					binding,
					constants,
					grid_size);
	if (!ok)
		goto cleanup;

	accel_dx12_uav_barrier(&command);

	/* Submits asynchronously when an event is provided, or executes inline. */
	if (event != NULL) {
		submission = noct_calloc(1, sizeof(*submission));
		if (submission == NULL) {
			rt_out_of_memory(env);
			result = ACCEL_DISPATCH_ERROR;
			goto cleanup;
		}

		submission->command = command;
		memset(&command, 0, sizeof(command));
		ok = accel_dx12_submit(dx, &submission->command, &submission->fence_value);
		if (!ok) {
			accel_dx12_free_command(&submission->command);
			noct_free(submission);
			submission = NULL;
			goto cleanup;
		}

		event->backend_data = submission;
	} else {
		ok = accel_dx12_execute(dx, &command);
		if (!ok) {
			rt_error(env, "DirectX 12 raw GPU execution failed for '%s'.", func->name);
			result = ACCEL_DISPATCH_ERROR;
			goto cleanup;
		}
	}

	result = ACCEL_DISPATCH_OK;

cleanup:
	accel_dx12_free_command(&command);

	/* Propagates dispatch failure or fallback to the caller. */
	if (result != ACCEL_DISPATCH_OK)
		return result;

	/* Succeeded: the raw GPU kernel was dispatched. */
	return ACCEL_DISPATCH_OK;
}

/*
 * Waits for an asynchronous DirectX 12 event and completes any readback.
 *
 * Releases the submission's command list and staging buffer regardless of
 * whether the wait succeeded.
 */
bool
accel_dx12_join(
	struct rt_env *env,
	struct accel_event *event)
{
	struct accel_dx12_runtime *dx;
	struct accel_dx12_submission *submission;
	D3D12_RANGE range;
	void *mapped;
	HRESULT hr;
	bool ok;

	/* Returns immediately when no backend submission is attached. */
	submission = event->backend_data;
	if (submission == NULL)
		return true;

	/* Waits for the submission's fence to complete on the GPU. */
	dx = accel_dx12_get_runtime(env);
	if (dx == NULL)
		ok = false;
	else
		ok = accel_dx12_wait(dx, submission->fence_value);

	/* Maps the readback buffer and copies downloaded bytes to host buffers. */
	if (ok && submission->download && submission->size != 0) {
		range.Begin = 0;
		range.End = submission->size;
		mapped = NULL;
		hr = ID3D12Resource_Map(submission->staging.resource, 0, &range, &mapped);
		if (FAILED(hr)) {
			ok = false;
		} else {
			memcpy((char *)submission->source->packed_buffer + submission->source_offset,
			       mapped,
			       submission->size);
			memmove((char *)submission->destination->packed_buffer + submission->destination_offset,
				mapped,
				submission->size);
			range.Begin = 0;
			range.End = 0;
			ID3D12Resource_Unmap(submission->staging.resource, 0, &range);
		}
	}

	/* Releases submission resources and detaches the submission from the event. */
	accel_dx12_free_command(&submission->command);
	accel_dx12_free_buffer(&submission->staging);
	noct_free(submission);
	event->backend_data = NULL;

	/* Reports a runtime error if waiting or readback mapping failed. */
	if (!ok) {
		rt_error(env, "DirectX 12 accelerator event wait failed.");
		return false;
	}

	/* Succeeded: the asynchronous DirectX 12 operation completed. */
	return true;
}

/*
 * Starts an asynchronous host-to-device or device-to-host buffer copy.
 *
 * Retains both packed buffers on the event so they remain alive until
 * accel_dx12_join() completes.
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
	struct accel_dx12_runtime *dx;
	struct accel_dx12_resource *resource;
	struct accel_dx12_submission *submission;
	struct rt_packed *device_packed;
	D3D12_HEAP_TYPE heap_type;
	D3D12_RESOURCE_STATES initial_state;
	D3D12_RANGE range;
	void *mapped;
	HRESULT hr;
	bool ok;

	/* Resolves the persistent device resource for the accelerated side. */
	device_packed = to_accel ? destination : source;
	resource = accel_dx12_get_resource(env, device_packed);
	if (resource == NULL)
		return ACCEL_DISPATCH_FALLBACK;

	/* Treats a zero-byte copy as an immediate no-op success. */
	if (size == 0)
		return ACCEL_DISPATCH_OK;

	/* Acquires the DirectX 12 runtime for this VM. */
	dx = accel_dx12_get_runtime(env);
	if (dx == NULL)
		return ACCEL_DISPATCH_FALLBACK;

	/* Allocates and initializes the asynchronous submission descriptor. */
	submission = noct_calloc(1, sizeof(*submission));
	if (submission == NULL) {
		rt_out_of_memory(env);
		return ACCEL_DISPATCH_ERROR;
	}

	submission->source = source;
	submission->destination = destination;
	submission->source_offset = source_offset;
	submission->destination_offset = destination_offset;
	submission->size = size;
	submission->download = !to_accel;

	/* Allocates the staging buffer matching the transfer direction. */
	if (to_accel) {
		heap_type = D3D12_HEAP_TYPE_UPLOAD;
		initial_state = D3D12_RESOURCE_STATE_GENERIC_READ;
	} else {
		heap_type = D3D12_HEAP_TYPE_READBACK;
		initial_state = D3D12_RESOURCE_STATE_COPY_DEST;
	}
	ok = accel_dx12_make_buffer(dx,
				    (UINT64)size,
				    heap_type,
				    initial_state,
				    false,
				    &submission->staging);
	if (!ok)
		goto failed;

	/* Allocates the command list for the copy operation. */
	ok = accel_dx12_begin_command(dx, 0, &submission->command);
	if (!ok)
		goto failed;

	/* Records either an upload from host memory or a download to readback. */
	if (to_accel) {
		memmove((char *)destination->packed_buffer + destination_offset,
			(char *)source->packed_buffer + source_offset,
			size);
		range.Begin = 0;
		range.End = 0;
		mapped = NULL;
		hr = ID3D12Resource_Map(submission->staging.resource, 0, &range, &mapped);
		if (FAILED(hr))
			goto failed;

		memcpy(mapped, (char *)source->packed_buffer + source_offset, size);
		ID3D12Resource_Unmap(submission->staging.resource, 0, NULL);
		accel_dx12_transition(&submission->command,
				      &resource->storage,
				      D3D12_RESOURCE_STATE_COPY_DEST);
		ID3D12GraphicsCommandList_CopyBufferRegion(submission->command.list,
							   resource->storage.resource,
							   (UINT64)destination_offset,
							   submission->staging.resource,
							   0,
							   (UINT64)size);
	} else {
		accel_dx12_transition(&submission->command,
				      &resource->storage,
				      D3D12_RESOURCE_STATE_COPY_SOURCE);
		ID3D12GraphicsCommandList_CopyBufferRegion(submission->command.list,
							   submission->staging.resource,
							   0,
							   resource->storage.resource,
							   (UINT64)source_offset,
							   (UINT64)size);
	}

	/* Submits the copy command list and records its completion fence. */
	ok = accel_dx12_submit(dx, &submission->command, &submission->fence_value);
	if (!ok)
		goto failed;

	/* Retains both packed buffers on the event until join completes. */
	event->backend_data = submission;
	event->retained[0].type = NOCT_VALUE_PACKED;
	event->retained[0].val.packed = source;
	event->retained[1].type = NOCT_VALUE_PACKED;
	event->retained[1].val.packed = destination;
	event->retained_count = 2;

	/* Succeeded: the asynchronous copy has been queued on DirectX 12. */
	return ACCEL_DISPATCH_OK;

failed:
	accel_dx12_free_command(&submission->command);
	accel_dx12_free_buffer(&submission->staging);
	noct_free(submission);

	return ACCEL_DISPATCH_ERROR;
}

/*
 * Uploads a byte range from a packed array to its DirectX 12 device buffer.
 *
 * Validates that the requested slice fits within the persistent device
 * allocation before executing a synchronous upload.
 */
int
accel_dx12_copy_to(
	struct rt_env *env,
	struct rt_packed *resource,
	size_t offset,
	size_t size)
{
	struct accel_dx12_runtime *dx;
	struct accel_dx12_resource *dx_resource;
	bool ok;

	/* Resolves the persistent DirectX 12 resource for this packed array. */
	dx_resource = accel_dx12_get_resource(env, resource);
	if (dx_resource == NULL)
		return ACCEL_DISPATCH_FALLBACK;

	/* Rejects out-of-bounds upload ranges. */
	if (offset > dx_resource->storage.size ||
	    size > dx_resource->storage.size - offset) {
		rt_error(env, "DirectX 12 accelerator upload range is out-of-bounds.");
		return ACCEL_DISPATCH_ERROR;
	}

	/* Acquires the runtime and performs the synchronous upload copy. */
	dx = accel_dx12_get_runtime(env);
	if (dx == NULL) {
		rt_error(env, "DirectX 12 accelerator upload failed.");
		return ACCEL_DISPATCH_ERROR;
	}

	ok = accel_dx12_copy_range(dx,
				   &dx_resource->storage,
				   (char *)resource->packed_buffer + offset,
				   offset,
				   size,
				   true);
	if (!ok) {
		rt_error(env, "DirectX 12 accelerator upload failed.");
		return ACCEL_DISPATCH_ERROR;
	}

	/* Succeeded: the host slice was uploaded to the device buffer. */
	return ACCEL_DISPATCH_OK;
}

/*
 * Downloads a byte range from a DirectX 12 device buffer to its packed array.
 *
 * Validates that the requested slice fits within the persistent device
 * allocation before executing a synchronous readback.
 */
int
accel_dx12_copy_from(
	struct rt_env *env,
	struct rt_packed *resource,
	size_t offset,
	size_t size)
{
	struct accel_dx12_runtime *dx;
	struct accel_dx12_resource *dx_resource;
	bool ok;

	/* Resolves the persistent DirectX 12 resource for this packed array. */
	dx_resource = accel_dx12_get_resource(env, resource);
	if (dx_resource == NULL)
		return ACCEL_DISPATCH_FALLBACK;

	/* Rejects out-of-bounds download ranges. */
	if (offset > dx_resource->storage.size ||
	    size > dx_resource->storage.size - offset) {
		rt_error(env, "DirectX 12 accelerator download range is out-of-bounds.");
		return ACCEL_DISPATCH_ERROR;
	}

	/* Acquires the runtime and performs the synchronous readback copy. */
	dx = accel_dx12_get_runtime(env);
	if (dx == NULL) {
		rt_error(env, "DirectX 12 accelerator download failed.");
		return ACCEL_DISPATCH_ERROR;
	}

	ok = accel_dx12_copy_range(dx,
				   &dx_resource->storage,
				   (char *)resource->packed_buffer + offset,
				   offset,
				   size,
				   false);
	if (!ok) {
		rt_error(env, "DirectX 12 accelerator download failed.");
		return ACCEL_DISPATCH_ERROR;
	}

	/* Succeeded: the device slice was downloaded to host memory. */
	return ACCEL_DISPATCH_OK;
}

/*
 * Releases all DirectX 12 pipelines, events, and runtime state for a VM.
 *
 * Joins any still-submitted accelerator events before freeing cached kernel
 * pipelines and destroying the VM's DirectX 12 runtime.
 */
void
accel_dx12_cleanup(
	struct rt_vm *vm)
{
	struct rt_func *func;
	struct accel_dx12_pipeline *pipeline;
	struct accel_dx12_pipeline *next_pipeline;
	uint32_t i;

	/* Returns immediately when the VM never initialized DirectX 12. */
	if (vm->accel_runtime == NULL)
		return;

	/* Joins any still-submitted accelerator events before freeing resources. */
	if (vm->env_list != NULL) {
		for (i = 0; i < ACCEL_EVENT_MAX; i++) {
			if (vm->accel_event[i].state == ACCEL_EVENT_SUBMITTED &&
			    vm->accel_event[i].backend_data != NULL) {
				(void)accel_dx12_join(vm->env_list, &vm->accel_event[i]);
				vm->accel_event[i].state = ACCEL_EVENT_JOINED;
			}
		}
	}

	/* Frees all cached compute pipelines attached to functions and programs. */
	func = vm->func_list;
	while (func != NULL) {
		if (func->accel_kernel != NULL &&
		    func->accel_kernel->backend_data != NULL) {
			pipeline = func->accel_kernel->backend_data;
			while (pipeline != NULL) {
				next_pipeline = pipeline->next;
				if (pipeline->pipeline != NULL)
					ID3D12PipelineState_Release(pipeline->pipeline);
				if (pipeline->root_signature != NULL)
					ID3D12RootSignature_Release(pipeline->root_signature);
				noct_free(pipeline);
				pipeline = next_pipeline;
			}
			func->accel_kernel->backend_data = NULL;
		}

		if (func->accel_program != NULL) {
			for (i = 0; i < func->accel_program->kernel_count; i++) {
				if (func->accel_program->kernel[i]->backend_data == NULL)
					continue;

				pipeline = func->accel_program->kernel[i]->backend_data;
				while (pipeline != NULL) {
					next_pipeline = pipeline->next;
					if (pipeline->pipeline != NULL)
						ID3D12PipelineState_Release(pipeline->pipeline);
					if (pipeline->root_signature != NULL)
						ID3D12RootSignature_Release(pipeline->root_signature);
					noct_free(pipeline);
					pipeline = next_pipeline;
				}
				func->accel_program->kernel[i]->backend_data = NULL;
			}
		}

		func = func->next;
	}

	/* Destroys the DirectX 12 runtime and clears the VM pointer. */
	accel_dx12_destroy_runtime(vm->accel_runtime);
	vm->accel_runtime = NULL;
}

/* Returns the byte width of a packed element type, or 0 if unsupported. */
static size_t
accel_dx12_element_width(
	int type)
{
	/* Maps packed element types to their storage size in bytes. */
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

/* Converts a wide adapter description string to UTF-8 with a fallback name. */
static void
accel_dx12_utf8_name(
	const WCHAR *source,
	char *destination,
	size_t destination_size)
{
	int result;

	/* Guards against zero-sized destination buffers. */
	if (destination_size == 0)
		return;

	/* Converts the UTF-16 adapter name to UTF-8. */
	result = WideCharToMultiByte(CP_UTF8,
				     0,
				     source,
				     -1,
				     destination,
				     (int)destination_size,
				     NULL,
				     NULL);
	if (result == 0) {
		strncpy(destination, "DirectX 12 adapter", destination_size - 1);
		destination[destination_size - 1] = '\0';
	}
}

/* Releases all persistent buffers, COM interfaces, and the runtime struct. */
static void
accel_dx12_destroy_runtime(
	struct accel_dx12_runtime *dx)
{
	struct accel_dx12_resource *resource;
	struct accel_dx12_resource *next;

	/* Ignores a null runtime pointer. */
	if (dx == NULL)
		return;

	/* Frees every persistent GPU buffer owned by this runtime. */
	resource = dx->resources;
	while (resource != NULL) {
		next = resource->next;
		accel_dx12_free_buffer(&resource->storage);
		noct_free(resource);
		resource = next;
	}

	/* Closes the fence event and releases COM objects in reverse init order. */
	if (dx->fence_event != NULL)
		CloseHandle(dx->fence_event);
	if (dx->fence != NULL)
		ID3D12Fence_Release(dx->fence);
	if (dx->queue != NULL)
		ID3D12CommandQueue_Release(dx->queue);
	if (dx->device != NULL)
		ID3D12Device_Release(dx->device);
	if (dx->adapter != NULL)
		IDXGIAdapter1_Release(dx->adapter);
	if (dx->factory != NULL)
		IDXGIFactory1_Release(dx->factory);

	noct_free(dx);
}

/* Lazily initializes and returns the VM's DirectX 12 runtime, or NULL. */
static struct accel_dx12_runtime *
accel_dx12_get_runtime(
	struct rt_env *env)
{
	struct accel_dx12_runtime *dx;
	IDXGIAdapter1 *candidate;
	ID3D12Device *probe;
	DXGI_ADAPTER_DESC1 desc;
	D3D12_COMMAND_QUEUE_DESC queue_desc;
	SIZE_T best_memory;
	UINT index;
	char candidate_name[256];
	bool allow_software;
	HRESULT hr;
#ifdef DEBUG_DUMP
	ID3D12Debug *debug;
#endif

	/* Reuses the cached runtime or negative-cache marker if already probed. */
	if (env->vm->accel_runtime != NULL) {
		dx = env->vm->accel_runtime;
		return dx->unavailable ? NULL : dx;
	}

	/* Allocates the runtime state and attaches it to the VM. */
	dx = noct_calloc(1, sizeof(*dx));
	if (dx == NULL) {
		rt_out_of_memory(env);
		return NULL;
	}

	env->vm->accel_runtime = dx;

#ifdef DEBUG_DUMP
	/* Enables the D3D12 debug layer in diagnostic builds. */
	debug = NULL;
	hr = D3D12GetDebugInterface(&IID_ID3D12Debug, (void **)&debug);
	if (SUCCEEDED(hr)) {
		ID3D12Debug_EnableDebugLayer(debug);
		ID3D12Debug_Release(debug);
	}
#endif

	/* Creates the DXGI factory for adapter selection. */
	hr = CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&dx->factory);
	if (FAILED(hr))
		goto unavailable;

	/* Selects the requested GPU or the hardware adapter with most VRAM. */
	best_memory = 0;
#ifdef DEBUG_DUMP
	allow_software = true;
#else
	allow_software = false;
#endif
	for (index = 0; ; index++) {
		candidate = NULL;
		hr = IDXGIFactory1_EnumAdapters1(dx->factory, index, &candidate);
		if (hr == DXGI_ERROR_NOT_FOUND)
			break;

		if (candidate == NULL)
			continue;

		memset(&desc, 0, sizeof(desc));
		hr = IDXGIAdapter1_GetDesc1(candidate, &desc);
		if (FAILED(hr) ||
		    (!allow_software &&
		     (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0)) {
			IDXGIAdapter1_Release(candidate);
			continue;
		}

		accel_dx12_utf8_name(desc.Description, candidate_name, sizeof(candidate_name));
		if (env->vm->config.gpu_name != NULL &&
		    strcmp(env->vm->config.gpu_name, candidate_name) != 0) {
			IDXGIAdapter1_Release(candidate);
			continue;
		}

		probe = NULL;
		hr = D3D12CreateDevice((IUnknown *)candidate,
				       D3D_FEATURE_LEVEL_11_0,
				       &IID_ID3D12Device,
				       (void **)&probe);
		if (FAILED(hr)) {
			IDXGIAdapter1_Release(candidate);
			continue;
		}

		ID3D12Device_Release(probe);
		if (dx->adapter == NULL ||
		    env->vm->config.gpu_name != NULL ||
		    desc.DedicatedVideoMemory > best_memory) {
			if (dx->adapter != NULL)
				IDXGIAdapter1_Release(dx->adapter);
			dx->adapter = candidate;
			best_memory = desc.DedicatedVideoMemory;
			strncpy(dx->device_name, candidate_name, sizeof(dx->device_name) - 1);
			if (env->vm->config.gpu_name != NULL)
				break;
		} else {
			IDXGIAdapter1_Release(candidate);
		}
	}

	/* Fails when no eligible DirectX 12 adapter was found. */
	if (dx->adapter == NULL)
		goto unavailable;

	/* Creates the Direct3D 12 device on the selected adapter. */
	hr = D3D12CreateDevice((IUnknown *)dx->adapter,
			       D3D_FEATURE_LEVEL_11_0,
			       &IID_ID3D12Device,
			       (void **)&dx->device);
	if (FAILED(hr))
		goto unavailable;

	/* Creates the compute command queue. */
	memset(&queue_desc, 0, sizeof(queue_desc));
	queue_desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
	queue_desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
	hr = ID3D12Device_CreateCommandQueue(dx->device,
					     &queue_desc,
					     &IID_ID3D12CommandQueue,
					     (void **)&dx->queue);
	if (FAILED(hr))
		goto unavailable;

	/* Creates the synchronization fence and Win32 wait event. */
	hr = ID3D12Device_CreateFence(dx->device,
				      0,
				      D3D12_FENCE_FLAG_NONE,
				      &IID_ID3D12Fence,
				      (void **)&dx->fence);
	if (FAILED(hr))
		goto unavailable;

	dx->fence_event = CreateEventW(NULL, FALSE, FALSE, NULL);
	if (dx->fence_event == NULL)
		goto unavailable;

	dx->next_fence = 1;
	if (env->vm->config.accel_info)
		printf("ACCEL: DirectX 12 device: %s\n", dx->device_name);

	/* Succeeded: the VM now holds an initialized DirectX 12 runtime. */
	return dx;

unavailable:
	dx->unavailable = true;

	return NULL;
}

/* Compiles or reuses a cached compute pipeline for a kernel and local size. */
static bool
accel_dx12_make_pipeline(
	struct rt_env *env,
	struct accel_dx12_runtime *dx,
	struct accel_kernel *kernel,
	uint32_t local_size)
{
	struct accel_dx12_pipeline *pipeline;
	struct accel_dx12_pipeline *candidate;
	struct accel_dx12_pipeline *previous;
	ID3DBlob *shader;
	ID3DBlob *errors;
	ID3DBlob *signature;
	ID3DBlob *signature_errors;
	D3D12_DESCRIPTOR_RANGE ranges[NOCT_ARG_MAX];
	D3D12_ROOT_PARAMETER root[2];
	D3D12_ROOT_SIGNATURE_DESC root_desc;
	D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_desc;
	uint32_t descriptor_count;
	uint32_t scalar_count;
	uint32_t root_count;
	uint32_t i;
	D3D_SHADER_MACRO defines[2];
	char local_size_text[16];
	HRESULT hr;
	bool show_diag;

	/* Searches the kernel's MRU pipeline list for a matching local size. */
	previous = NULL;
	candidate = kernel->backend_data;
	while (candidate != NULL) {
		if (candidate->local_size == local_size) {
			if (previous != NULL) {
				previous->next = candidate->next;
				candidate->next = kernel->backend_data;
				kernel->backend_data = candidate;
			}
			return true;
		}
		previous = candidate;
		candidate = candidate->next;
	}

	/* Verifies that HLSL source and a valid workgroup size are present. */
	if (kernel->hlsl == NULL || kernel->hlsl_size == 0)
		return false;

	if (local_size == 0 || local_size > 1024)
		return false;

	if (env->vm->config.accel_info)
		printf("ACCEL: kernel %s: compiling DirectX 12 pipeline\n", kernel->name);

	/* Compiles the HLSL compute shader with NOCT_LOCAL_SIZE_X defined. */
	shader = NULL;
	errors = NULL;
	snprintf(local_size_text, sizeof(local_size_text), "%u", local_size);
	defines[0].Name = "NOCT_LOCAL_SIZE_X";
	defines[0].Definition = local_size_text;
	defines[1].Name = NULL;
	defines[1].Definition = NULL;
	hr = D3DCompile(kernel->hlsl,
			kernel->hlsl_size,
			kernel->name,
			defines,
			NULL,
			"main",
			"cs_5_1",
			D3DCOMPILE_ENABLE_STRICTNESS,
			0,
			&shader,
			&errors);
	if (FAILED(hr)) {
#ifdef DEBUG_DUMP
		show_diag = true;
#else
		show_diag = env->vm->config.accel_info;
#endif
		if (show_diag) {
			printf("ACCEL: kernel %s: HLSL compilation failed: %s\n",
			       kernel->name,
			       errors != NULL ?
			       (const char *)ID3D10Blob_GetBufferPointer(errors) :
			       "D3DCompile failed");
		}
		if (errors != NULL)
			ID3D10Blob_Release(errors);
		if (shader != NULL)
			ID3D10Blob_Release(shader);
		return false;
	}

	if (errors != NULL) {
#ifdef DEBUG_DUMP
		/* Reports non-fatal shader compiler warnings in debug builds. */
		printf("ACCEL: kernel %s: %s\n",
		       kernel->name,
		       (const char *)ID3D10Blob_GetBufferPointer(errors));
#endif
		ID3D10Blob_Release(errors);
	}

	/* Allocates the pipeline cache entry. */
	pipeline = noct_calloc(1, sizeof(*pipeline));
	if (pipeline == NULL) {
		ID3D10Blob_Release(shader);
		return false;
	}

	/* Builds UAV descriptor ranges for buffer parameters and counts scalars. */
	descriptor_count = 0;
	scalar_count = 0;
	memset(ranges, 0, sizeof(ranges));
	for (i = 0; i < kernel->param_count; i++) {
		if (kernel->param_transport[i] == ACCEL_TRANSPORT_SCALAR) {
			scalar_count++;
			continue;
		}

		ranges[descriptor_count].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[descriptor_count].NumDescriptors = 1;
		ranges[descriptor_count].BaseShaderRegister = i;
		ranges[descriptor_count].RegisterSpace = 0;
		ranges[descriptor_count].OffsetInDescriptorsFromTableStart = descriptor_count;
		descriptor_count++;
	}

	/* Configures root parameters for the descriptor table and 32-bit constants. */
	memset(root, 0, sizeof(root));
	root_count = 0;
	pipeline->descriptor_root = UINT32_MAX;
	if (descriptor_count != 0) {
		pipeline->descriptor_root = root_count;
		root[root_count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		root[root_count].DescriptorTable.NumDescriptorRanges = descriptor_count;
		root[root_count].DescriptorTable.pDescriptorRanges = ranges;
		root[root_count].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		root_count++;
	}

	pipeline->constant_root = root_count;
	pipeline->root_constant_count = 2 + scalar_count;
	root[root_count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	root[root_count].Constants.ShaderRegister = 0;
	root[root_count].Constants.RegisterSpace = 0;
	root[root_count].Constants.Num32BitValues = pipeline->root_constant_count;
	root[root_count].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	root_count++;

	/* Serializes and creates the DirectX 12 root signature. */
	memset(&root_desc, 0, sizeof(root_desc));
	root_desc.NumParameters = root_count;
	root_desc.pParameters = root;
	root_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
	signature = NULL;
	signature_errors = NULL;
	hr = D3D12SerializeRootSignature(&root_desc,
					 D3D_ROOT_SIGNATURE_VERSION_1,
					 &signature,
					 &signature_errors);
	if (FAILED(hr))
		goto failed;

	hr = ID3D12Device_CreateRootSignature(dx->device,
					      0,
					      ID3D10Blob_GetBufferPointer(signature),
					      ID3D10Blob_GetBufferSize(signature),
					      &IID_ID3D12RootSignature,
					      (void **)&pipeline->root_signature);
	if (FAILED(hr))
		goto failed;

	/* Creates the compute pipeline state object from the compiled bytecode. */
	memset(&pipeline_desc, 0, sizeof(pipeline_desc));
	pipeline_desc.pRootSignature = pipeline->root_signature;
	pipeline_desc.CS.pShaderBytecode = ID3D10Blob_GetBufferPointer(shader);
	pipeline_desc.CS.BytecodeLength = ID3D10Blob_GetBufferSize(shader);
	hr = ID3D12Device_CreateComputePipelineState(dx->device,
						     &pipeline_desc,
						     &IID_ID3D12PipelineState,
						     (void **)&pipeline->pipeline);
	if (FAILED(hr))
		goto failed;

	/* Publishes the pipeline onto the kernel's MRU list and frees blobs. */
	pipeline->descriptor_count = descriptor_count;
	pipeline->local_size = local_size;
	pipeline->next = kernel->backend_data;
	kernel->backend_data = pipeline;
	ID3D10Blob_Release(shader);
	ID3D10Blob_Release(signature);
	if (signature_errors != NULL)
		ID3D10Blob_Release(signature_errors);

	/* Succeeded: the compiled pipeline is cached on the kernel. */
	return true;

failed:
#ifdef DEBUG_DUMP
	/* Reports root signature serialization errors in debug builds. */
	if (signature_errors != NULL) {
		printf("ACCEL: root signature failed: %s\n",
		       (const char *)ID3D10Blob_GetBufferPointer(signature_errors));
	}
#endif
	if (signature_errors != NULL)
		ID3D10Blob_Release(signature_errors);
	if (signature != NULL)
		ID3D10Blob_Release(signature);
	if (shader != NULL)
		ID3D10Blob_Release(shader);
	if (pipeline->pipeline != NULL)
		ID3D12PipelineState_Release(pipeline->pipeline);
	if (pipeline->root_signature != NULL)
		ID3D12RootSignature_Release(pipeline->root_signature);
	noct_free(pipeline);

	return false;
}

/* Allocates a committed DirectX 12 buffer resource on the requested heap. */
static bool
accel_dx12_make_buffer(
	struct accel_dx12_runtime *dx,
	UINT64 size,
	D3D12_HEAP_TYPE heap_type,
	D3D12_RESOURCE_STATES state,
	bool unordered_access,
	struct accel_dx12_buffer *buffer)
{
	D3D12_HEAP_PROPERTIES heap;
	D3D12_RESOURCE_DESC desc;
	HRESULT hr;

	/* Initializes the heap properties and buffer resource descriptor. */
	memset(buffer, 0, sizeof(*buffer));
	memset(&heap, 0, sizeof(heap));
	heap.Type = heap_type;
	heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
	heap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
	heap.CreationNodeMask = 1;
	heap.VisibleNodeMask = 1;

	memset(&desc, 0, sizeof(desc));
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = size != 0 ? size : 4;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_UNKNOWN;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	if (unordered_access)
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	else
		desc.Flags = D3D12_RESOURCE_FLAG_NONE;

	/* Allocates the committed Direct3D 12 buffer resource. */
	hr = ID3D12Device_CreateCommittedResource(dx->device,
						  &heap,
						  D3D12_HEAP_FLAG_NONE,
						  &desc,
						  state,
						  NULL,
						  &IID_ID3D12Resource,
						  (void **)&buffer->resource);
	if (FAILED(hr))
		return false;

	/* Records the buffer geometry and initial resource state. */
	buffer->size = desc.Width;
	buffer->elements = (uint32_t)(desc.Width / 4);
	buffer->state = state;

	/* Succeeded: the buffer holds a committed Direct3D 12 resource. */
	return true;
}

/* Releases a DirectX 12 buffer resource and zeroes its wrapper struct. */
static void
accel_dx12_free_buffer(
	struct accel_dx12_buffer *buffer)
{
	/* Releases the underlying COM resource if allocated. */
	if (buffer->resource != NULL)
		ID3D12Resource_Release(buffer->resource);

	memset(buffer, 0, sizeof(*buffer));
}

/* Creates a compute command allocator, list, and optional descriptor heap. */
static bool
accel_dx12_begin_command(
	struct accel_dx12_runtime *dx,
	uint32_t descriptors,
	struct accel_dx12_command *command)
{
	D3D12_DESCRIPTOR_HEAP_DESC heap_desc;
	HRESULT hr;

	/* Creates the command allocator and open graphics command list. */
	memset(command, 0, sizeof(*command));
	hr = ID3D12Device_CreateCommandAllocator(dx->device,
						 D3D12_COMMAND_LIST_TYPE_COMPUTE,
						 &IID_ID3D12CommandAllocator,
						 (void **)&command->allocator);
	if (FAILED(hr))
		goto failed;

	hr = ID3D12Device_CreateCommandList(dx->device,
					    0,
					    D3D12_COMMAND_LIST_TYPE_COMPUTE,
					    command->allocator,
					    NULL,
					    &IID_ID3D12GraphicsCommandList,
					    (void **)&command->list);
	if (FAILED(hr))
		goto failed;

	/* Allocates a shader-visible descriptor heap when descriptors are needed. */
	if (descriptors != 0) {
		memset(&heap_desc, 0, sizeof(heap_desc));
		heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heap_desc.NumDescriptors = descriptors;
		heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		hr = ID3D12Device_CreateDescriptorHeap(dx->device,
						       &heap_desc,
						       &IID_ID3D12DescriptorHeap,
						       (void **)&command->heap);
		if (FAILED(hr))
			goto failed;

		command->descriptor_capacity = descriptors;
		command->descriptor_increment =
			ID3D12Device_GetDescriptorHandleIncrementSize(dx->device,
								      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	}

	/* Succeeded: the command list is open and ready to record work. */
	return true;

failed:
	accel_dx12_free_command(command);

	return false;
}

/* Releases the descriptor heap, command list, and allocator of a command. */
static void
accel_dx12_free_command(
	struct accel_dx12_command *command)
{
	/* Releases COM objects in reverse creation order. */
	if (command->heap != NULL)
		ID3D12DescriptorHeap_Release(command->heap);
	if (command->list != NULL)
		ID3D12GraphicsCommandList_Release(command->list);
	if (command->allocator != NULL)
		ID3D12CommandAllocator_Release(command->allocator);

	memset(command, 0, sizeof(*command));
}

/* Closes, executes, and signals a fence for a recorded command list. */
static bool
accel_dx12_submit(
	struct accel_dx12_runtime *dx,
	struct accel_dx12_command *command,
	UINT64 *fence_value)
{
	ID3D12CommandList *lists[1];
	UINT64 value;
	HRESULT hr;

	/* Closes the command list before submitting it to the queue. */
	hr = ID3D12GraphicsCommandList_Close(command->list);
	if (FAILED(hr))
		return false;

	/* Executes the command list and signals the next monotonic fence value. */
	lists[0] = (ID3D12CommandList *)command->list;
	ID3D12CommandQueue_ExecuteCommandLists(dx->queue, 1, lists);
	value = dx->next_fence++;
	hr = ID3D12CommandQueue_Signal(dx->queue, dx->fence, value);
	if (FAILED(hr))
		return false;

	*fence_value = value;

	/* Succeeded: the caller receives the fence value for this submission. */
	return true;
}

/* Blocks until the GPU fence reaches fence_value and verifies device health. */
static bool
accel_dx12_wait(
	struct accel_dx12_runtime *dx,
	UINT64 fence_value)
{
	UINT64 completed;
	DWORD wait_result;
	HRESULT hr;

	/* Waits on the fence event if the GPU has not yet reached fence_value. */
	completed = ID3D12Fence_GetCompletedValue(dx->fence);
	if (completed < fence_value) {
		hr = ID3D12Fence_SetEventOnCompletion(dx->fence, fence_value, dx->fence_event);
		if (FAILED(hr))
			return false;

		wait_result = WaitForSingleObject(dx->fence_event, INFINITE);
		if (wait_result != WAIT_OBJECT_0)
			return false;
	}

	/* Verifies that the device was not removed during execution. */
	hr = ID3D12Device_GetDeviceRemovedReason(dx->device);
	if (FAILED(hr))
		return false;

	/* Succeeded: the GPU completed the fenced work cleanly. */
	return true;
}

/* Submits a command list and waits synchronously for its completion. */
static bool
accel_dx12_execute(
	struct accel_dx12_runtime *dx,
	struct accel_dx12_command *command)
{
	UINT64 fence_value;
	bool ok;

	/* Submits the command list to obtain its fence value. */
	ok = accel_dx12_submit(dx, command, &fence_value);
	if (!ok)
		return false;

	/* Waits for the submitted fence value to complete. */
	ok = accel_dx12_wait(dx, fence_value);
	if (!ok)
		return false;

	/* Succeeded: the command list executed and completed on the GPU. */
	return true;
}

/* Records a resource state transition barrier when the tracked state differs. */
static void
accel_dx12_transition(
	struct accel_dx12_command *command,
	struct accel_dx12_buffer *buffer,
	D3D12_RESOURCE_STATES state)
{
	D3D12_RESOURCE_BARRIER barrier;

	/* Skips redundant barriers when the buffer is already in state. */
	if (buffer->state == state)
		return;

	/* Emits the transition barrier and updates the tracked state. */
	memset(&barrier, 0, sizeof(barrier));
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = buffer->resource;
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = buffer->state;
	barrier.Transition.StateAfter = state;
	ID3D12GraphicsCommandList_ResourceBarrier(command->list, 1, &barrier);
	buffer->state = state;
}

/* Records a global UAV barrier between dependent compute dispatches. */
static void
accel_dx12_uav_barrier(
	struct accel_dx12_command *command)
{
	D3D12_RESOURCE_BARRIER barrier;

	/* Orders subsequent UAV reads and writes after prior dispatches. */
	memset(&barrier, 0, sizeof(barrier));
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	barrier.UAV.pResource = NULL;
	ID3D12GraphicsCommandList_ResourceBarrier(command->list, 1, &barrier);
}

/* Synchronously copies a byte range between host memory and a GPU buffer. */
static bool
accel_dx12_copy_range(
	struct accel_dx12_runtime *dx,
	struct accel_dx12_buffer *storage,
	void *host,
	size_t offset,
	size_t size,
	bool upload)
{
	struct accel_dx12_buffer staging;
	struct accel_dx12_command command;
	D3D12_HEAP_TYPE heap_type;
	D3D12_RESOURCE_STATES initial_state;
	D3D12_RANGE range;
	void *mapped;
	HRESULT hr;
	bool ok;

	/* Treats a zero-byte range as a successful no-op. */
	if (size == 0)
		return true;

	/* Allocates a staging buffer matching the transfer direction. */
	memset(&staging, 0, sizeof(staging));
	memset(&command, 0, sizeof(command));
	ok = false;
	if (upload) {
		heap_type = D3D12_HEAP_TYPE_UPLOAD;
		initial_state = D3D12_RESOURCE_STATE_GENERIC_READ;
	} else {
		heap_type = D3D12_HEAP_TYPE_READBACK;
		initial_state = D3D12_RESOURCE_STATE_COPY_DEST;
	}
	if (!accel_dx12_make_buffer(dx, (UINT64)size, heap_type, initial_state, false, &staging))
		goto cleanup;

	/* Allocates a command list for the copy. */
	if (!accel_dx12_begin_command(dx, 0, &command))
		goto cleanup;

	/* Stages the host data for upload, or records a device-to-readback copy. */
	if (upload) {
		range.Begin = 0;
		range.End = 0;
		mapped = NULL;
		hr = ID3D12Resource_Map(staging.resource, 0, &range, &mapped);
		if (FAILED(hr))
			goto cleanup;

		memcpy(mapped, host, size);
		ID3D12Resource_Unmap(staging.resource, 0, NULL);
		accel_dx12_transition(&command, storage, D3D12_RESOURCE_STATE_COPY_DEST);
		ID3D12GraphicsCommandList_CopyBufferRegion(command.list,
							   storage->resource,
							   (UINT64)offset,
							   staging.resource,
							   0,
							   (UINT64)size);
	} else {
		accel_dx12_transition(&command, storage, D3D12_RESOURCE_STATE_COPY_SOURCE);
		ID3D12GraphicsCommandList_CopyBufferRegion(command.list,
							   staging.resource,
							   0,
							   storage->resource,
							   (UINT64)offset,
							   (UINT64)size);
	}

	/* Executes the copy synchronously on the compute queue. */
	if (!accel_dx12_execute(dx, &command))
		goto cleanup;

	/* Copies downloaded bytes from the mapped readback buffer to host memory. */
	if (!upload) {
		range.Begin = 0;
		range.End = size;
		mapped = NULL;
		hr = ID3D12Resource_Map(staging.resource, 0, &range, &mapped);
		if (FAILED(hr))
			goto cleanup;

		memcpy(host, mapped, size);
		range.Begin = 0;
		range.End = 0;
		ID3D12Resource_Unmap(staging.resource, 0, &range);
	}

	ok = true;

cleanup:
	accel_dx12_free_command(&command);
	accel_dx12_free_buffer(&staging);

	/* Reports copy failure to the caller. */
	if (!ok)
		return false;

	/* Succeeded: the requested byte range was transferred. */
	return true;
}

/* Returns or lazily creates the persistent GPU resource for a packed array. */
static struct accel_dx12_resource *
accel_dx12_get_resource(
	struct rt_env *env,
	struct rt_packed *packed)
{
	struct accel_dx12_runtime *dx;
	struct accel_dx12_resource *resource;
	size_t width;
	size_t size;
	bool ok;

	/* Rejects packed arrays not marked as persistent accelerator resources. */
	if (!packed->is_accel_resource)
		return NULL;

	/* Returns the cached device resource when already allocated. */
	if (packed->accel_backend_data != NULL)
		return packed->accel_backend_data;

	/* Acquires the DirectX 12 runtime and computes the buffer byte size. */
	dx = accel_dx12_get_runtime(env);
	if (dx == NULL)
		return NULL;

	width = accel_dx12_element_width(packed->type);
	if (width == 0 || packed->elem_size > SIZE_MAX / width)
		return NULL;

	size = packed->elem_size * width;

	/* Allocates the resource wrapper, device buffer, and initial upload. */
	resource = noct_calloc(1, sizeof(*resource));
	if (resource == NULL) {
		rt_out_of_memory(env);
		return NULL;
	}

	ok = accel_dx12_make_buffer(dx,
				    (UINT64)size,
				    D3D12_HEAP_TYPE_DEFAULT,
				    D3D12_RESOURCE_STATE_COMMON,
				    true,
				    &resource->storage);
	if (!ok) {
		accel_dx12_free_buffer(&resource->storage);
		noct_free(resource);
		return NULL;
	}

	ok = accel_dx12_copy_range(dx, &resource->storage, packed->packed_buffer, 0, size, true);
	if (!ok) {
		accel_dx12_free_buffer(&resource->storage);
		noct_free(resource);
		return NULL;
	}

	/* Links the resource onto the runtime list and caches it on packed. */
	resource->storage.elements = (uint32_t)packed->elem_size;
	resource->next = dx->resources;
	dx->resources = resource;
	packed->accel_backend_data = resource;
	if (env->vm->config.accel_info)
		printf("ACCEL: DirectX 12 persistent resource allocated (%lu bytes)\n", (unsigned long)size);

	/* Succeeded: the packed array now has a populated device resource. */
	return resource;
}

/* Populates UAV descriptors, binds root arguments, and records a dispatch. */
static bool
accel_dx12_record_dispatch(
	struct accel_dx12_runtime *dx,
	struct accel_dx12_command *command,
	struct accel_kernel *kernel,
	struct accel_dx12_buffer **binding,
	const uint32_t *constants,
	uint32_t group_count)
{
	struct accel_dx12_pipeline *pipeline;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu;
	D3D12_GPU_DESCRIPTOR_HANDLE gpu;
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav;
	ID3D12DescriptorHeap *heaps[1];
	uint32_t first;
	uint32_t i;

	/* Verifies that a pipeline exists and enough descriptor slots remain. */
	pipeline = kernel->backend_data;
	if (pipeline == NULL ||
	    command->descriptor_cursor + pipeline->descriptor_count > command->descriptor_capacity)
		return false;

	/* Writes UAV descriptors into the command's shader-visible heap. */
	first = command->descriptor_cursor;
	if (pipeline->descriptor_count != 0) {
		ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(command->heap, &cpu);
		ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(command->heap, &gpu);
		cpu.ptr += (SIZE_T)first * command->descriptor_increment;
		gpu.ptr += (UINT64)first * command->descriptor_increment;
		for (i = 0; i < kernel->param_count; i++) {
			if (kernel->param_transport[i] == ACCEL_TRANSPORT_SCALAR)
				continue;

			if (binding[i] == NULL)
				return false;

			memset(&uav, 0, sizeof(uav));
			uav.Format = DXGI_FORMAT_UNKNOWN;
			uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
			uav.Buffer.NumElements = binding[i]->elements;
			uav.Buffer.StructureByteStride = 4;
			ID3D12Device_CreateUnorderedAccessView(dx->device,
							       binding[i]->resource,
							       NULL,
							       &uav,
							       cpu);
			cpu.ptr += command->descriptor_increment;
			command->descriptor_cursor++;
		}
		heaps[0] = command->heap;
		ID3D12GraphicsCommandList_SetDescriptorHeaps(command->list, 1, heaps);
	}

	/* Binds the root signature, pipeline state, descriptors, and constants. */
	ID3D12GraphicsCommandList_SetComputeRootSignature(command->list, pipeline->root_signature);
	ID3D12GraphicsCommandList_SetPipelineState(command->list, pipeline->pipeline);
	if (pipeline->descriptor_count != 0) {
		ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(command->heap, &gpu);
		gpu.ptr += (UINT64)first * command->descriptor_increment;
		ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(command->list,
									pipeline->descriptor_root,
									gpu);
	}

	ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(command->list,
							       pipeline->constant_root,
							       pipeline->root_constant_count,
							       constants,
							       0);
	ID3D12GraphicsCommandList_Dispatch(command->list, group_count, 1, 1);

	/* Succeeded: the dispatch is recorded in the command list. */
	return true;
}

/* Executes a validated multi-step accelerator program on DirectX 12. */
static int
accel_dx12_dispatch_program(
	struct rt_env *env,
	struct rt_func *func,
	uint32_t arg_count,
	struct rt_value *arg)
{
	struct accel_program *program;
	struct accel_dx12_runtime *dx;
	struct accel_dx12_buffer buffers[ACCEL_PROGRAM_MAX_BUFFERS];
	struct accel_dx12_buffer uploads[ACCEL_PROGRAM_MAX_BUFFERS];
	struct accel_dx12_buffer readbacks[ACCEL_PROGRAM_MAX_BUFFERS];
	struct accel_dx12_resource *resources[ACCEL_PROGRAM_MAX_BUFFERS];
	struct accel_dx12_buffer *binding[NOCT_ARG_MAX];
	struct accel_dx12_buffer *zero_buffer;
	struct accel_dx12_command command;
	struct accel_buffer_desc *desc;
	struct rt_packed *packed;
	const struct accel_expr *binding_expr;
	int64_t scalar_arg[NOCT_ARG_MAX];
	int64_t buffer_length[ACCEL_PROGRAM_MAX_BUFFERS];
	uint32_t trip_count[ACCEL_PROGRAM_MAX_STEPS];
	uint32_t constants[NOCT_ARG_MAX + 2];
	struct accel_program_step *step;
	struct accel_kernel *kernel;
	uint32_t group_count;
	uint32_t next_group_count;
	uint32_t current_buffer;
	uint32_t next_buffer;
	uint32_t bound_buffer;
	uint32_t constant_count;
	uint32_t descriptor_count;
	uint32_t result_index;
	uint32_t zero;
	uint32_t outer;
	uint32_t i;
	uint32_t j;
	uint32_t k;
	int64_t evaluated;
	size_t byte_size;
	void *mapped;
	D3D12_RANGE range;
	char validation_error[128];
	HRESULT hr;
	bool ok;
	int result;

	/* Validates the program descriptor against the supplied argument list. */
	program = func->accel_program;
	if (program == NULL || arg_count != program->outer_param_count)
		return ACCEL_DISPATCH_FALLBACK;

	ok = accel_program_validate(program, validation_error, sizeof(validation_error));
	if (!ok)
		return ACCEL_DISPATCH_FALLBACK;

	/* Captures scalar integer arguments and outer packed buffer lengths. */
	memset(scalar_arg, 0, sizeof(scalar_arg));
	memset(buffer_length, 0, sizeof(buffer_length));
	for (i = 0; i < arg_count; i++) {
		if (arg[i].type == NOCT_VALUE_INT)
			scalar_arg[i] = arg[i].val.i;
	}

	for (i = 0; i < program->buffer_count; i++) {
		desc = &program->buffer[i];
		if (desc->outer_param >= 0) {
			j = (uint32_t)desc->outer_param;
			if (j >= arg_count ||
			    arg[j].type != NOCT_VALUE_PACKED ||
			    arg[j].val.packed->type != desc->element_kind)
				return ACCEL_DISPATCH_FALLBACK;

			buffer_length[i] = (int64_t)arg[j].val.packed->elem_size;
		}
	}

	/* Evaluates derived buffer lengths and checks element-count bounds. */
	for (i = 0; i < program->buffer_count; i++) {
		if (program->buffer[i].outer_param < 0) {
			ok = accel_expr_evaluate(program,
						 program->buffer[i].length_expr,
						 arg_count,
						 scalar_arg,
						 buffer_length,
						 &evaluated);
			if (!ok)
				return ACCEL_DISPATCH_FALLBACK;

			buffer_length[i] = evaluated;
		}

		if (buffer_length[i] < 0 ||
		    (uint64_t)buffer_length[i] > SIZE_MAX / (size_t)program->buffer[i].element_width ||
		    (uint64_t)buffer_length[i] > UINT32_MAX)
			return ACCEL_DISPATCH_FALLBACK;
	}

	/* Acquires the DirectX 12 runtime for this VM. */
	dx = accel_dx12_get_runtime(env);
	if (dx == NULL)
		return ACCEL_DISPATCH_FALLBACK;

	/* Evaluates step trip counts, compiles pipelines, and budgets descriptors. */
	descriptor_count = 0;
	for (i = 0; i < program->step_count; i++) {
		step = &program->step[i];
		if (step->kind != ACCEL_STEP_DOALL_DISPATCH &&
		    step->kind != ACCEL_STEP_DOSUM_REDUCTION)
			return ACCEL_DISPATCH_FALLBACK;

		ok = accel_expr_evaluate(program,
					 step->trip_expr,
					 arg_count,
					 scalar_arg,
					 buffer_length,
					 &evaluated);
		if (!ok || evaluated < 0 || evaluated > UINT32_MAX)
			return ACCEL_DISPATCH_FALLBACK;

		trip_count[i] = (uint32_t)evaluated;
		ok = accel_dx12_make_pipeline(env, dx, program->kernel[step->kernel], step->block_size);
		if (!ok)
			return ACCEL_DISPATCH_FALLBACK;

		descriptor_count += NOCT_ARG_MAX;
		if (step->kind == ACCEL_STEP_DOSUM_REDUCTION) {
			ok = accel_dx12_make_pipeline(env,
						      dx,
						      program->kernel[step->fold_kernel],
						      step->block_size);
			if (!ok)
				return ACCEL_DISPATCH_FALLBACK;

			descriptor_count += NOCT_ARG_MAX * 8U;
		}
	}

	if (descriptor_count > ACCEL_DX12_MAX_DESCRIPTORS)
		return ACCEL_DISPATCH_FALLBACK;

	/* Allocates the command list for the entire program execution. */
	memset(buffers, 0, sizeof(buffers));
	memset(uploads, 0, sizeof(uploads));
	memset(readbacks, 0, sizeof(readbacks));
	memset(resources, 0, sizeof(resources));
	memset(&command, 0, sizeof(command));
	result = ACCEL_DISPATCH_FALLBACK;
	ok = accel_dx12_begin_command(dx, descriptor_count, &command);
	if (!ok)
		goto cleanup;

	/* Resolves persistent device buffers or allocates and uploads transient ones. */
	for (i = 0; i < program->buffer_count; i++) {
		desc = &program->buffer[i];
		byte_size = (size_t)buffer_length[i] * (size_t)desc->element_width;
		if (desc->origin == ACCEL_BUFFER_DEVICE_PTR) {
			packed = arg[desc->outer_param].val.packed;
			resources[i] = accel_dx12_get_resource(env, packed);
			if (resources[i] == NULL ||
			    resources[i]->storage.size != (UINT64)(byte_size != 0 ? byte_size : 4))
				goto cleanup;

			continue;
		}

		ok = accel_dx12_make_buffer(dx,
					    byte_size,
					    D3D12_HEAP_TYPE_DEFAULT,
					    D3D12_RESOURCE_STATE_COMMON,
					    true,
					    &buffers[i]);
		if (!ok)
			goto cleanup;

		buffers[i].elements = (uint32_t)buffer_length[i];
		if (desc->upload && byte_size != 0) {
			ok = accel_dx12_make_buffer(dx,
						    byte_size,
						    D3D12_HEAP_TYPE_UPLOAD,
						    D3D12_RESOURCE_STATE_GENERIC_READ,
						    false,
						    &uploads[i]);
			if (!ok)
				goto cleanup;

			range.Begin = 0;
			range.End = 0;
			mapped = NULL;
			hr = ID3D12Resource_Map(uploads[i].resource, 0, &range, &mapped);
			if (FAILED(hr))
				goto cleanup;

			memcpy(mapped, arg[desc->outer_param].val.packed->packed_buffer, byte_size);
			ID3D12Resource_Unmap(uploads[i].resource, 0, NULL);
			accel_dx12_transition(&command, &buffers[i], D3D12_RESOURCE_STATE_COPY_DEST);
			ID3D12GraphicsCommandList_CopyBufferRegion(command.list,
								   buffers[i].resource,
								   0,
								   uploads[i].resource,
								   0,
								   byte_size);
		}

		accel_dx12_transition(&command, &buffers[i], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	}

	/* Records every compute step and any reduction fold passes. */
	for (i = 0; i < program->step_count; i++) {
		step = &program->step[i];
		if (trip_count[i] == 0) {
			if (step->kind == ACCEL_STEP_DOSUM_REDUCTION) {
				result_index = (uint32_t)step->result_buffer;
				if (resources[result_index] != NULL)
					zero_buffer = &resources[result_index]->storage;
				else
					zero_buffer = &buffers[result_index];

				if (uploads[result_index].resource == NULL) {
					ok = accel_dx12_make_buffer(dx,
								    4,
								    D3D12_HEAP_TYPE_UPLOAD,
								    D3D12_RESOURCE_STATE_GENERIC_READ,
								    false,
								    &uploads[result_index]);
					if (!ok)
						goto cleanup;
				}

				zero = 0;
				range.Begin = 0;
				range.End = 0;
				mapped = NULL;
				hr = ID3D12Resource_Map(uploads[result_index].resource,
							0,
							&range,
							&mapped);
				if (FAILED(hr))
					goto cleanup;

				memcpy(mapped, &zero, sizeof(zero));
				ID3D12Resource_Unmap(uploads[result_index].resource, 0, NULL);
				accel_dx12_transition(&command,
						      zero_buffer,
						      D3D12_RESOURCE_STATE_COPY_DEST);
				ID3D12GraphicsCommandList_CopyBufferRegion(command.list,
									   zero_buffer->resource,
									   0,
									   uploads[result_index].resource,
									   0,
									   4);
				accel_dx12_transition(&command,
						      zero_buffer,
						      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			}
			continue;
		}

		kernel = program->kernel[step->kernel];
		group_count = (trip_count[i] + step->block_size - 1U) / step->block_size;
		if (group_count > ACCEL_DX12_MAX_GROUPS)
			group_count = ACCEL_DX12_MAX_GROUPS;

		memset(binding, 0, sizeof(binding));
		for (j = 0; j < step->binding_count; j++) {
			if (step->binding[j].kind != ACCEL_BIND_BUFFER)
				continue;

			bound_buffer = (uint32_t)step->binding[j].value;
			if (step->kind == ACCEL_STEP_DOSUM_REDUCTION &&
			    step->binding[j].kernel_param == (int)kernel->param_count - 1) {
				if (group_count == 1)
					bound_buffer = (uint32_t)step->result_buffer;
				else
					bound_buffer = (uint32_t)step->scratch_buffer;
			}

			if (resources[bound_buffer] != NULL)
				binding[step->binding[j].kernel_param] = &resources[bound_buffer]->storage;
			else
				binding[step->binding[j].kernel_param] = &buffers[bound_buffer];
		}

		constant_count = 0;
		constants[constant_count++] = trip_count[i];
		constants[constant_count++] = group_count * step->block_size;
		for (j = 0; j < kernel->param_count; j++) {
			if (kernel->param_transport[j] != ACCEL_TRANSPORT_SCALAR)
				continue;

			for (k = 0; k < step->binding_count; k++) {
				if (step->binding[k].kernel_param == (int)j)
					break;
			}

			if (k == step->binding_count ||
			    step->binding[k].kind != ACCEL_BIND_SCALAR_EXPR)
				goto cleanup;

			binding_expr = &program->expr[step->binding[k].value];
			if (binding_expr->op == ACCEL_EXPR_SCALAR_ARG &&
			    kernel->param_type[j] == NOCT_VALUE_FLOAT) {
				outer = (uint32_t)binding_expr->ref;
				memcpy(&constants[constant_count], &arg[outer].val.f, 4);
			} else {
				ok = accel_expr_evaluate(program,
							 step->binding[k].value,
							 arg_count,
							 scalar_arg,
							 buffer_length,
							 &evaluated);
				if (!ok || evaluated < INT_MIN || evaluated > INT_MAX)
					goto cleanup;

				constants[constant_count] = (uint32_t)evaluated;
			}
			constant_count++;
		}

		ok = accel_dx12_record_dispatch(dx,
						&command,
						kernel,
						binding,
						constants,
						group_count);
		if (!ok)
			goto cleanup;

		accel_dx12_uav_barrier(&command);
		if (step->kind != ACCEL_STEP_DOSUM_REDUCTION || group_count == 1)
			continue;

		current_buffer = (uint32_t)step->scratch_buffer;
		kernel = program->kernel[step->fold_kernel];
		while (group_count > 1) {
			next_group_count = (group_count + step->block_size - 1U) / step->block_size;
			if (next_group_count == 1)
				next_buffer = (uint32_t)step->result_buffer;
			else if (current_buffer == (uint32_t)step->scratch_buffer)
				next_buffer = (uint32_t)step->scratch_buffer2;
			else
				next_buffer = (uint32_t)step->scratch_buffer;

			memset(binding, 0, sizeof(binding));
			if (resources[current_buffer] != NULL)
				binding[0] = &resources[current_buffer]->storage;
			else
				binding[0] = &buffers[current_buffer];

			if (resources[next_buffer] != NULL)
				binding[1] = &resources[next_buffer]->storage;
			else
				binding[1] = &buffers[next_buffer];

			constants[0] = group_count;
			constants[1] = next_group_count * step->block_size;
			constants[2] = group_count;
			ok = accel_dx12_record_dispatch(dx,
							&command,
							kernel,
							binding,
							constants,
							next_group_count);
			if (!ok)
				goto cleanup;

			accel_dx12_uav_barrier(&command);
			current_buffer = next_buffer;
			group_count = next_group_count;
		}
	}

	/* Records readback copies for every output buffer marked for download. */
	for (i = 0; i < program->buffer_count; i++) {
		desc = &program->buffer[i];
		if (!desc->download)
			continue;

		byte_size = (size_t)buffer_length[i] * (size_t)desc->element_width;
		ok = accel_dx12_make_buffer(dx,
					    byte_size,
					    D3D12_HEAP_TYPE_READBACK,
					    D3D12_RESOURCE_STATE_COPY_DEST,
					    false,
					    &readbacks[i]);
		if (!ok)
			goto cleanup;

		accel_dx12_transition(&command, &buffers[i], D3D12_RESOURCE_STATE_COPY_SOURCE);
		if (byte_size != 0) {
			ID3D12GraphicsCommandList_CopyBufferRegion(command.list,
								   readbacks[i].resource,
								   0,
								   buffers[i].resource,
								   0,
								   byte_size);
		}
	}

	/* Executes the recorded program and waits for GPU completion. */
	ok = accel_dx12_execute(dx, &command);
	if (!ok) {
		rt_error(env, "DirectX 12 execution failed for program '%s'.", func->name);
		result = ACCEL_DISPATCH_ERROR;
		goto cleanup;
	}

	/* Copies downloaded results from readback buffers into host arrays. */
	for (i = 0; i < program->buffer_count; i++) {
		desc = &program->buffer[i];
		if (!desc->download)
			continue;

		byte_size = (size_t)buffer_length[i] * (size_t)desc->element_width;
		if (byte_size == 0)
			continue;

		range.Begin = 0;
		range.End = byte_size;
		mapped = NULL;
		hr = ID3D12Resource_Map(readbacks[i].resource, 0, &range, &mapped);
		if (FAILED(hr))
			goto cleanup;

		memcpy(arg[desc->outer_param].val.packed->packed_buffer, mapped, byte_size);
		range.Begin = 0;
		range.End = 0;
		ID3D12Resource_Unmap(readbacks[i].resource, 0, &range);
	}

	result = ACCEL_DISPATCH_OK;

cleanup:
	accel_dx12_free_command(&command);
	for (i = 0; i < program->buffer_count; i++) {
		accel_dx12_free_buffer(&readbacks[i]);
		accel_dx12_free_buffer(&uploads[i]);
		if (resources[i] == NULL)
			accel_dx12_free_buffer(&buffers[i]);
	}

	/* Propagates fallback or error status to the caller. */
	if (result != ACCEL_DISPATCH_OK)
		return result;

	/* Succeeded: all program steps and readbacks completed. */
	return ACCEL_DISPATCH_OK;
}
