/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/* Headless synchronous Vulkan compute backend. */

#include "../core/runtime.h"

#include <vulkan/vulkan.h>
#include <shaderc/shaderc.h>

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Forward declaration for the linked list of persistent device buffers. */
struct accel_vk_resource;

/*
 * Process-local Vulkan runtime state for a VM instance.
 *
 * One instance is lazily initialized on the VM and lives until VM cleanup,
 * holding the selected compute device, queue, command pool, and all
 * persistent device-resident buffers.
 */
struct accel_vk_runtime {
	VkInstance instance;
	VkPhysicalDevice physical_device;
	VkDevice device;
	VkQueue queue;
	uint32_t queue_family;
	VkCommandPool command_pool;
	char device_name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
	struct accel_vk_resource *resources;
	bool unavailable;
};

/*
 * Compiled Vulkan compute pipeline for one accelerator kernel.
 *
 * Created on first dispatch of a kernel and cached on kernel->backend_data
 * until the VM tears down the Vulkan runtime.
 */
struct accel_vk_pipeline {
	VkShaderModule shader_module;
	VkDescriptorSetLayout descriptor_layout;
	VkPipelineLayout pipeline_layout;
	VkPipeline pipeline;
	uint32_t push_size;
};

/*
 * Host-visible, host-coherent Vulkan storage buffer and its mapping.
 *
 * Used both for transient per-dispatch kernel arguments and as the backing
 * storage for persistent device-resident resources.
 */
struct accel_vk_buffer {
	VkBuffer buffer;
	VkDeviceMemory memory;
	void *mapped;
	VkDeviceSize size;
};

/*
 * Persistent device-resident buffer bound to an accelerated packed array.
 *
 * Linked into accel_vk_runtime.resources so all persistent allocations are
 * freed together when the VM shuts down.
 */
struct accel_vk_resource {
	struct accel_vk_buffer storage;
	struct accel_vk_resource *next;
};

static void accel_vk_destroy_runtime(struct accel_vk_runtime *vk);
#ifdef DEBUG_DUMP
static bool accel_vk_has_validation_layer(void);
#endif
static struct accel_vk_runtime *accel_vk_get_runtime(struct rt_env *env);
static bool accel_vk_make_pipeline(struct rt_env *env, struct accel_vk_runtime *vk, struct accel_kernel *kernel, const char *display_name);
static uint32_t accel_vk_find_memory(struct accel_vk_runtime *vk, uint32_t bits, VkMemoryPropertyFlags flags);
static bool accel_vk_make_buffer(struct accel_vk_runtime *vk, VkDeviceSize size, struct accel_vk_buffer *buffer);
static void accel_vk_free_buffer(struct accel_vk_runtime *vk, struct accel_vk_buffer *buffer);
static size_t accel_vk_element_width(int type);
static struct accel_vk_resource *accel_vk_get_resource(struct rt_env *env, struct rt_packed *packed);
static uint32_t accel_vk_descriptor_count(const struct accel_kernel *kernel);
static bool accel_vk_record_dispatch(struct accel_vk_runtime *vk, VkDescriptorPool descriptor_pool, VkCommandBuffer command, struct accel_kernel *kernel, struct accel_vk_pipeline *pipeline, struct accel_vk_buffer **binding, const uint32_t *push, uint32_t group_count);
static void accel_vk_shader_barrier(VkCommandBuffer command);
static int accel_vk_dispatch_program(struct rt_env *env, struct rt_func *func, uint32_t arg_count, struct rt_value *arg);

/*
 * Enumerates Vulkan compute-capable physical devices to standard output.
 *
 * Returns true if at least one compute-capable device was found and printed.
 */
bool
accel_vulkan_list_devices(void)
{
	VkApplicationInfo app;
	VkInstanceCreateInfo instance_info;
	VkInstance instance;
	VkPhysicalDevice *devices;
	VkPhysicalDeviceProperties properties;
	VkPhysicalDeviceMemoryProperties memory;
	VkQueueFamilyProperties *families;
	VkResult vk_result;
	uint32_t device_count;
	uint32_t family_count;
	uint32_t i;
	uint32_t j;
	uint32_t heap;
	uint64_t device_memory;
	const char *type;
	bool compute;
	bool found;

	/* Describes the Noct accelerator application for Vulkan instance creation. */
	memset(&app, 0, sizeof(app));
	app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app.pApplicationName = "Noct";
	app.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
	app.pEngineName = "Noct Accel";
	app.engineVersion = VK_MAKE_VERSION(1, 0, 0);
	app.apiVersion = VK_API_VERSION_1_1;

	/* Creates a temporary Vulkan instance to query available devices. */
	memset(&instance_info, 0, sizeof(instance_info));
	instance_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	instance_info.pApplicationInfo = &app;
	instance = VK_NULL_HANDLE;
	vk_result = vkCreateInstance(&instance_info, NULL, &instance);
	if (vk_result != VK_SUCCESS)
		return false;

	/* Queries the number of physical devices exposed by the instance. */
	device_count = 0;
	vk_result = vkEnumeratePhysicalDevices(instance, &device_count, NULL);
	if (vk_result != VK_SUCCESS || device_count == 0) {
		vkDestroyInstance(instance, NULL);
		return false;
	}

	/* Allocates space for the physical device handles. */
	devices = noct_malloc(sizeof(*devices) * device_count);
	if (devices == NULL) {
		vkDestroyInstance(instance, NULL);
		return false;
	}

	/* Fetches all physical device handles from the instance. */
	vk_result = vkEnumeratePhysicalDevices(instance, &device_count, devices);
	if (vk_result != VK_SUCCESS) {
		noct_free(devices);
		vkDestroyInstance(instance, NULL);
		return false;
	}

	/* Prints each physical device that exposes a compute queue family. */
	found = false;
	for (i = 0; i < device_count; i++) {
		/* Queries how many queue families the device provides. */
		family_count = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &family_count, NULL);
		if (family_count == 0)
			continue;

		/* Allocates storage for the device's queue family properties. */
		families = noct_malloc(sizeof(*families) * family_count);
		if (families == NULL)
			continue;

		/* Searches the queue families for compute capability. */
		vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &family_count, families);
		compute = false;
		for (j = 0; j < family_count; j++) {
			if ((families[j].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0) {
				compute = true;
				break;
			}
		}

		noct_free(families);

		/* Skips devices without a compute queue. */
		if (!compute)
			continue;

		/* Retrieves device properties and memory heap sizes for display. */
		vkGetPhysicalDeviceProperties(devices[i], &properties);
		vkGetPhysicalDeviceMemoryProperties(devices[i], &memory);

		/* Sums all device-local memory heaps to report VRAM capacity. */
		device_memory = 0;
		for (heap = 0; heap < memory.memoryHeapCount; heap++) {
			if ((memory.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0)
				device_memory += memory.memoryHeaps[heap].size;
		}

		/* Maps the Vulkan physical device type to a human-readable label. */
		switch (properties.deviceType) {
		case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
			type = "discrete";
			break;
		case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
			type = "integrated";
			break;
		case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
			type = "virtual";
			break;
		case VK_PHYSICAL_DEVICE_TYPE_CPU:
			type = "software";
			break;
		default:
			type = "other";
			break;
		}

		/* Prints the device index, name, memory size in MiB, and kind. */
		printf("%u  %s  %llu MiB  %s\n",
		       i,
		       properties.deviceName,
		       (unsigned long long)(device_memory / (1024 * 1024)),
		       type);
		found = true;
	}

	/* Releases the temporary device list and Vulkan instance. */
	noct_free(devices);
	vkDestroyInstance(instance, NULL);

	/* Reports when no compute-capable Vulkan device was discovered. */
	if (!found)
		return false;

	/* Succeeded: at least one compute device was listed. */
	return true;
}

/*
 * Uploads a host slice of a packed array to its persistent Vulkan buffer.
 *
 * Returns ACCEL_DISPATCH_OK on success, ACCEL_DISPATCH_FALLBACK if the
 * array has no persistent Vulkan backing, or ACCEL_DISPATCH_ERROR on bounds failure.
 */
int
accel_vulkan_copy_to(
	struct rt_env *env,
	struct rt_packed *packed,
	size_t offset,
	size_t size)
{
	struct accel_vk_resource *resource;

	/* Resolves or allocates the persistent device buffer for this packed array. */
	resource = accel_vk_get_resource(env, packed);
	if (resource == NULL)
		return ACCEL_DISPATCH_FALLBACK;

	/* Rejects out-of-bounds upload ranges before touching mapped memory. */
	if (offset > resource->storage.size ||
	    size > resource->storage.size - offset) {
		rt_error(env, "Vulkan accelerator upload range is out-of-bounds.");
		return ACCEL_DISPATCH_ERROR;
	}

	/* Copies the requested host slice into the host-coherent mapped buffer. */
	if (size != 0) {
		memcpy((char *)resource->storage.mapped + offset,
		       (char *)packed->packed_buffer + offset,
		       size);
	}

	/* Succeeded: the host slice is now visible in the device buffer. */
	return ACCEL_DISPATCH_OK;
}

/*
 * Downloads a slice from a persistent Vulkan buffer back to host memory.
 *
 * Returns ACCEL_DISPATCH_OK on success, ACCEL_DISPATCH_FALLBACK if the
 * array has no persistent Vulkan backing, or ACCEL_DISPATCH_ERROR on bounds failure.
 */
int
accel_vulkan_copy_from(
	struct rt_env *env,
	struct rt_packed *packed,
	size_t offset,
	size_t size)
{
	struct accel_vk_resource *resource;

	/* Resolves the persistent device buffer for this packed array. */
	resource = accel_vk_get_resource(env, packed);
	if (resource == NULL)
		return ACCEL_DISPATCH_FALLBACK;

	/* Rejects out-of-bounds download ranges before reading mapped memory. */
	if (offset > resource->storage.size ||
	    size > resource->storage.size - offset) {
		rt_error(env, "Vulkan accelerator download range is out-of-bounds.");
		return ACCEL_DISPATCH_ERROR;
	}

	/* Copies the requested device slice back into the packed array buffer. */
	if (size != 0) {
		memcpy((char *)packed->packed_buffer + offset,
		       (char *)resource->storage.mapped + offset,
		       size);
	}

	/* Succeeded: the host packed array holds the downloaded data. */
	return ACCEL_DISPATCH_OK;
}

/*
 * Dispatches an accelerated Noct function on the Vulkan compute backend.
 *
 * Handles both multi-step accelerator programs and single-kernel functions,
 * returning ACCEL_DISPATCH_FALLBACK when the call cannot run on Vulkan.
 */
int
accel_vulkan_dispatch(
	struct rt_env *env,
	struct rt_func *func,
	uint32_t arg_count,
	struct rt_value *arg)
{
	struct accel_kernel *kernel;
	struct accel_vk_runtime *vk;
	struct accel_vk_pipeline *pipeline;
	struct accel_vk_buffer buffers[NOCT_ARG_MAX];
	struct accel_vk_buffer *binding[NOCT_ARG_MAX];
	struct accel_vk_resource *resource;
	VkDescriptorPoolSize pool_size;
	VkDescriptorPoolCreateInfo pool_info;
	VkDescriptorPool descriptor_pool;
	VkDescriptorSetAllocateInfo set_info;
	VkDescriptorSet descriptor_set;
	VkDescriptorBufferInfo buffer_info[NOCT_ARG_MAX];
	VkWriteDescriptorSet writes[NOCT_ARG_MAX];
	VkCommandBufferAllocateInfo command_alloc;
	VkCommandBuffer command;
	VkCommandBufferBeginInfo begin_info;
	VkMemoryBarrier before_barrier;
	VkMemoryBarrier after_barrier;
	VkPhysicalDeviceProperties properties;
	VkFenceCreateInfo fence_info;
	VkFence fence;
	VkSubmitInfo submit_info;
	VkResult vk_result;
	uint32_t push[NOCT_ARG_MAX + 1];
	uint32_t descriptor_count;
	uint32_t push_count;
	uint32_t count;
	uint32_t group_count;
	uint32_t i;
	uint32_t j;
	size_t packed_size;
	size_t byte_size;
	bool submitted;
	bool ok;
	int result;

	/* Routes multi-step accelerator programs to the program dispatcher. */
	if (func->accel_program != NULL) {
		result = accel_vk_dispatch_program(env, func, arg_count, arg);
		if (result != ACCEL_DISPATCH_OK)
			return result;

		/* Succeeded: the multi-step program completed on Vulkan. */
		return ACCEL_DISPATCH_OK;
	}

	/* Ensures the function carries an eligible single-kernel descriptor. */
	kernel = func->accel_kernel;
	if (kernel == NULL || !kernel->eligible || arg_count != kernel->param_count)
		return ACCEL_DISPATCH_FALLBACK;

	/* Validates and extracts the dispatch trip count when specified. */
	count = 0;
	if (kernel->dispatch_param >= 0) {
		if (arg[kernel->dispatch_param].type != NOCT_VALUE_INT ||
		    arg[kernel->dispatch_param].val.i < 0)
			return ACCEL_DISPATCH_FALLBACK;

		count = (uint32_t)arg[kernel->dispatch_param].val.i;
	}

	/* Verifies argument types, packed array bounds, and buffer aliasing. */
	for (i = 0; i < arg_count; i++) {
		if (kernel->param_transport[i] == ACCEL_TRANSPORT_SCALAR) {
			if (arg[i].type != kernel->param_type[i])
				return ACCEL_DISPATCH_FALLBACK;

			continue;
		}

		if (arg[i].type != NOCT_VALUE_PACKED ||
		    arg[i].val.packed->type != kernel->param_packed_type[i])
			return ACCEL_DISPATCH_FALLBACK;

		packed_size = arg[i].val.packed->elem_size;
		if ((size_t)count > packed_size)
			return ACCEL_DISPATCH_FALLBACK;

		/* Rejects aliased packed arrays across buffer parameters. */
		for (j = 0; j < i; j++) {
			if (kernel->param_transport[j] != ACCEL_TRANSPORT_SCALAR &&
			    arg[j].val.packed == arg[i].val.packed)
				return ACCEL_DISPATCH_FALLBACK;
		}
	}

	/* Treats a zero-element dispatch as an immediate no-op success. */
	if (count == 0)
		return ACCEL_DISPATCH_OK;

	/* Acquires the Vulkan runtime and compiles the kernel pipeline. */
	vk = accel_vk_get_runtime(env);
	if (vk == NULL)
		return ACCEL_DISPATCH_FALLBACK;

	ok = accel_vk_make_pipeline(env, vk, kernel, func->name);
	if (!ok)
		return ACCEL_DISPATCH_FALLBACK;

	/* Initializes per-dispatch Vulkan resource tracking before allocation. */
	pipeline = kernel->backend_data;
	memset(buffers, 0, sizeof(buffers));
	memset(binding, 0, sizeof(binding));
	descriptor_pool = VK_NULL_HANDLE;
	command = VK_NULL_HANDLE;
	fence = VK_NULL_HANDLE;
	submitted = false;
	result = ACCEL_DISPATCH_FALLBACK;

	/* Binds persistent device buffers or allocates transient storage buffers. */
	for (i = 0; i < arg_count; i++) {
		if (kernel->param_transport[i] == ACCEL_TRANSPORT_SCALAR)
			continue;

		if (kernel->param_transport[i] == ACCEL_TRANSPORT_DEVICE_PTR) {
			resource = accel_vk_get_resource(env, arg[i].val.packed);
			if (resource == NULL)
				goto cleanup;

			binding[i] = &resource->storage;
			continue;
		}

		byte_size = arg[i].val.packed->elem_size * 4;
		ok = accel_vk_make_buffer(vk, (VkDeviceSize)byte_size, &buffers[i]);
		if (!ok)
			goto cleanup;

		binding[i] = &buffers[i];
		if (kernel->param_transport[i] == ACCEL_TRANSPORT_COPY_IN) {
			memcpy(buffers[i].mapped,
			       arg[i].val.packed->packed_buffer,
			       byte_size);
		}
	}

	/* Builds storage buffer descriptor info for each non-scalar parameter. */
	descriptor_count = 0;
	memset(buffer_info, 0, sizeof(buffer_info));
	memset(writes, 0, sizeof(writes));
	for (i = 0; i < arg_count; i++) {
		if (kernel->param_transport[i] == ACCEL_TRANSPORT_SCALAR)
			continue;

		buffer_info[descriptor_count].buffer = binding[i]->buffer;
		buffer_info[descriptor_count].range = binding[i]->size;
		writes[descriptor_count].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[descriptor_count].dstBinding = i;
		writes[descriptor_count].descriptorCount = 1;
		writes[descriptor_count].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		writes[descriptor_count].pBufferInfo = &buffer_info[descriptor_count];
		descriptor_count++;
	}

	/* Creates the descriptor pool for the single compute descriptor set. */
	memset(&pool_size, 0, sizeof(pool_size));
	pool_size.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	pool_size.descriptorCount = descriptor_count;
	memset(&pool_info, 0, sizeof(pool_info));
	pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	pool_info.maxSets = 1;
	pool_info.poolSizeCount = 1;
	pool_info.pPoolSizes = &pool_size;
	vk_result = vkCreateDescriptorPool(vk->device,
					   &pool_info,
					   NULL,
					   &descriptor_pool);
	if (vk_result != VK_SUCCESS)
		goto cleanup;

	/* Allocates and populates the descriptor set for the kernel buffers. */
	memset(&set_info, 0, sizeof(set_info));
	set_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	set_info.descriptorPool = descriptor_pool;
	set_info.descriptorSetCount = 1;
	set_info.pSetLayouts = &pipeline->descriptor_layout;
	vk_result = vkAllocateDescriptorSets(vk->device, &set_info, &descriptor_set);
	if (vk_result != VK_SUCCESS)
		goto cleanup;

	for (i = 0; i < descriptor_count; i++)
		writes[i].dstSet = descriptor_set;

	vkUpdateDescriptorSets(vk->device, descriptor_count, writes, 0, NULL);

	/* Packs the trip count and scalar arguments into push constants. */
	push_count = 0;
	push[push_count++] = count;
	for (i = 0; i < arg_count; i++) {
		if (kernel->param_transport[i] != ACCEL_TRANSPORT_SCALAR)
			continue;

		if (arg[i].type == NOCT_VALUE_FLOAT)
			memcpy(&push[push_count], &arg[i].val.f, 4);
		else
			memcpy(&push[push_count], &arg[i].val.i, 4);

		push_count++;
	}

	/* Allocates a one-time primary command buffer for the dispatch. */
	memset(&command_alloc, 0, sizeof(command_alloc));
	command_alloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	command_alloc.commandPool = vk->command_pool;
	command_alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	command_alloc.commandBufferCount = 1;
	vk_result = vkAllocateCommandBuffers(vk->device, &command_alloc, &command);
	if (vk_result != VK_SUCCESS)
		goto cleanup;

	/* Begins recording the compute command buffer. */
	memset(&begin_info, 0, sizeof(begin_info));
	begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vk_result = vkBeginCommandBuffer(command, &begin_info);
	if (vk_result != VK_SUCCESS)
		goto cleanup;

	/* Ensures host writes are visible before the compute shader reads them. */
	memset(&before_barrier, 0, sizeof(before_barrier));
	before_barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	before_barrier.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
	before_barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	vkCmdPipelineBarrier(command,
			     VK_PIPELINE_STAGE_HOST_BIT,
			     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			     0,
			     1,
			     &before_barrier,
			     0,
			     NULL,
			     0,
			     NULL);

	/* Binds the pipeline, descriptors, and push constants, then dispatches. */
	vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->pipeline);
	vkCmdBindDescriptorSets(command,
				VK_PIPELINE_BIND_POINT_COMPUTE,
				pipeline->pipeline_layout,
				0,
				1,
				&descriptor_set,
				0,
				NULL);
	vkCmdPushConstants(command,
			   pipeline->pipeline_layout,
			   VK_SHADER_STAGE_COMPUTE_BIT,
			   0,
			   pipeline->push_size,
			   push);
	group_count = (count + 63U) / 64U;
	vkGetPhysicalDeviceProperties(vk->physical_device, &properties);
	if (group_count > properties.limits.maxComputeWorkGroupCount[0])
		group_count = properties.limits.maxComputeWorkGroupCount[0];

	vkCmdDispatch(command, group_count, 1, 1);

	/* Flushes shader writes back to host memory for readback. */
	memset(&after_barrier, 0, sizeof(after_barrier));
	after_barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	after_barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	after_barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
	vkCmdPipelineBarrier(command,
			     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			     VK_PIPELINE_STAGE_HOST_BIT,
			     0,
			     1,
			     &after_barrier,
			     0,
			     NULL,
			     0,
			     NULL);

	/* Finishes recording the command buffer. */
	vk_result = vkEndCommandBuffer(command);
	if (vk_result != VK_SUCCESS)
		goto cleanup;

	/* Creates a fence to synchronize with command completion. */
	memset(&fence_info, 0, sizeof(fence_info));
	fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	vk_result = vkCreateFence(vk->device, &fence_info, NULL, &fence);
	if (vk_result != VK_SUCCESS)
		goto cleanup;

	/* Submits the command buffer to the Vulkan compute queue. */
	memset(&submit_info, 0, sizeof(submit_info));
	submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	submit_info.commandBufferCount = 1;
	submit_info.pCommandBuffers = &command;
	vk_result = vkQueueSubmit(vk->queue, 1, &submit_info, fence);
	if (vk_result != VK_SUCCESS) {
		rt_error(env, "Vulkan queue submission failed for kernel '%s'.", func->name);
		result = ACCEL_DISPATCH_ERROR;
		goto cleanup;
	}

	/* Waits synchronously for the compute dispatch to finish. */
	submitted = true;
	vk_result = vkWaitForFences(vk->device, 1, &fence, VK_TRUE, UINT64_MAX);
	if (vk_result != VK_SUCCESS) {
		rt_error(env, "Vulkan execution failed for kernel '%s'.", func->name);
		result = ACCEL_DISPATCH_ERROR;
		goto cleanup;
	}

	/* Copies output buffers back into the caller's packed arrays. */
	for (i = 0; i < arg_count; i++) {
		if (kernel->param_transport[i] == ACCEL_TRANSPORT_COPY_OUT) {
			memcpy(arg[i].val.packed->packed_buffer,
			       buffers[i].mapped,
			       (size_t)count * 4);
		}
	}

	result = ACCEL_DISPATCH_OK;

cleanup:
	/* Converts any post-submission failure into a hard dispatch error. */
	if (submitted && result == ACCEL_DISPATCH_FALLBACK)
		result = ACCEL_DISPATCH_ERROR;

	/* Releases synchronization, command, descriptor, and transient buffer objects. */
	if (fence != VK_NULL_HANDLE)
		vkDestroyFence(vk->device, fence, NULL);

	if (command != VK_NULL_HANDLE)
		vkFreeCommandBuffers(vk->device, vk->command_pool, 1, &command);

	if (descriptor_pool != VK_NULL_HANDLE)
		vkDestroyDescriptorPool(vk->device, descriptor_pool, NULL);

	for (i = 0; i < arg_count; i++)
		accel_vk_free_buffer(vk, &buffers[i]);

	/* Reports fallback or error status to the caller. */
	if (result != ACCEL_DISPATCH_OK)
		return result;

	/* Succeeded: the Vulkan kernel dispatch completed and outputs are copied back. */
	return ACCEL_DISPATCH_OK;
}

/*
 * Releases all Vulkan pipelines, buffers, and runtime handles owned by a VM.
 *
 * Waits for the device to go idle before destroying cached pipelines and
 * tearing down the runtime object.
 */
void
accel_vulkan_cleanup(
	struct rt_vm *vm)
{
	struct accel_vk_runtime *vk;
	struct rt_func *func;
	struct accel_vk_pipeline *pipeline;
	uint32_t i;

	/* Returns immediately if this VM never initialized Vulkan. */
	vk = vm->accel_runtime;
	if (vk == NULL)
		return;

	/* Destroys all cached kernel and program pipelines while the device is idle. */
	if (vk->device != VK_NULL_HANDLE) {
		vkDeviceWaitIdle(vk->device);

		/* Walks every function in the VM to free attached Vulkan pipelines. */
		func = vm->func_list;
		while (func != NULL) {
			if (func->accel_kernel != NULL &&
			    func->accel_kernel->backend_data != NULL) {
				pipeline = func->accel_kernel->backend_data;
				vkDestroyPipeline(vk->device, pipeline->pipeline, NULL);
				vkDestroyPipelineLayout(vk->device, pipeline->pipeline_layout, NULL);
				vkDestroyDescriptorSetLayout(vk->device, pipeline->descriptor_layout, NULL);
				vkDestroyShaderModule(vk->device, pipeline->shader_module, NULL);
				noct_free(pipeline);
				func->accel_kernel->backend_data = NULL;
			}

			if (func->accel_program != NULL) {
				for (i = 0; i < func->accel_program->kernel_count; i++) {
					if (func->accel_program->kernel[i] == NULL ||
					    func->accel_program->kernel[i]->backend_data == NULL)
						continue;

					pipeline = func->accel_program->kernel[i]->backend_data;
					vkDestroyPipeline(vk->device, pipeline->pipeline, NULL);
					vkDestroyPipelineLayout(vk->device, pipeline->pipeline_layout, NULL);
					vkDestroyDescriptorSetLayout(vk->device, pipeline->descriptor_layout, NULL);
					vkDestroyShaderModule(vk->device, pipeline->shader_module, NULL);
					noct_free(pipeline);
					func->accel_program->kernel[i]->backend_data = NULL;
				}
			}

			func = func->next;
		}
	}

	/* Frees the runtime, persistent buffers, and clears the VM pointer. */
	accel_vk_destroy_runtime(vk);
	vm->accel_runtime = NULL;
}

/* Destroys the Vulkan runtime, persistent resources, device, and instance. */
static void
accel_vk_destroy_runtime(
	struct accel_vk_runtime *vk)
{
	struct accel_vk_resource *resource;
	struct accel_vk_resource *next;

	/* Ignores a null runtime pointer. */
	if (vk == NULL)
		return;

	/* Frees all persistent device buffers and the logical device. */
	if (vk->device != VK_NULL_HANDLE) {
		resource = vk->resources;
		while (resource != NULL) {
			next = resource->next;
			accel_vk_free_buffer(vk, &resource->storage);
			noct_free(resource);
			resource = next;
		}

		if (vk->command_pool != VK_NULL_HANDLE)
			vkDestroyCommandPool(vk->device, vk->command_pool, NULL);

		vkDestroyDevice(vk->device, NULL);
	}

	/* Destroys the Vulkan instance if it was created. */
	if (vk->instance != VK_NULL_HANDLE)
		vkDestroyInstance(vk->instance, NULL);

	noct_free(vk);
}

#ifdef DEBUG_DUMP
/* Checks whether the Khronos Vulkan validation layer is installed. */
static bool
accel_vk_has_validation_layer(void)
{
	VkLayerProperties *properties;
	VkResult vk_result;
	uint32_t count;
	uint32_t i;
	int match;
	bool found;

	/* Queries the number of available Vulkan instance layers. */
	count = 0;
	vk_result = vkEnumerateInstanceLayerProperties(&count, NULL);
	if (vk_result != VK_SUCCESS || count == 0)
		return false;

	/* Allocates storage for the instance layer property list. */
	properties = noct_malloc(sizeof(*properties) * count);
	if (properties == NULL)
		return false;

	/* Retrieves the instance layer properties. */
	vk_result = vkEnumerateInstanceLayerProperties(&count, properties);
	if (vk_result != VK_SUCCESS) {
		noct_free(properties);
		return false;
	}

	/* Scans the layer list for VK_LAYER_KHRONOS_validation. */
	found = false;
	for (i = 0; i < count; i++) {
		match = strcmp(properties[i].layerName, "VK_LAYER_KHRONOS_validation");
		if (match == 0) {
			found = true;
			break;
		}
	}

	noct_free(properties);

	/* Reports whether the validation layer was present. */
	if (!found)
		return false;

	/* Succeeded: the Khronos validation layer is available. */
	return true;
}
#endif

/* Lazily initializes and returns the VM's Vulkan runtime state. */
static struct accel_vk_runtime *
accel_vk_get_runtime(
	struct rt_env *env)
{
	struct accel_vk_runtime *vk;
	VkApplicationInfo app;
	VkInstanceCreateInfo instance_info;
	VkPhysicalDevice *devices;
	VkPhysicalDeviceProperties properties;
	VkQueueFamilyProperties *families;
	VkDeviceQueueCreateInfo queue_info;
	VkDeviceCreateInfo device_info;
	VkCommandPoolCreateInfo pool_info;
	VkResult vk_result;
	uint32_t device_count;
	uint32_t family_count;
	uint32_t i;
	uint32_t j;
	uint32_t best_score;
	uint32_t score;
	float priority;
#ifdef DEBUG_DUMP
	const char *validation_layer;
	bool has_validation;
#endif

	/* Reuses the cached runtime or returns NULL if initialization previously failed. */
	if (env->vm->accel_runtime != NULL) {
		vk = env->vm->accel_runtime;
		if (vk->unavailable)
			return NULL;

		return vk;
	}

	/* Allocates and attaches the runtime record to the VM. */
	vk = noct_calloc(1, sizeof(*vk));
	if (vk == NULL) {
		rt_out_of_memory(env);
		return NULL;
	}

	env->vm->accel_runtime = vk;

	/* Populates application metadata for the Vulkan instance. */
	memset(&app, 0, sizeof(app));
	app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
	app.pApplicationName = "Noct";
	app.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
	app.pEngineName = "Noct Accel";
	app.engineVersion = VK_MAKE_VERSION(1, 0, 0);
	app.apiVersion = VK_API_VERSION_1_1;

	/* Prepares the instance creation structure. */
	memset(&instance_info, 0, sizeof(instance_info));
	instance_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
	instance_info.pApplicationInfo = &app;

#ifdef DEBUG_DUMP
	/* Enables the Khronos validation layer when available in debug builds. */
	validation_layer = "VK_LAYER_KHRONOS_validation";
	has_validation = accel_vk_has_validation_layer();
	if (has_validation) {
		instance_info.enabledLayerCount = 1;
		instance_info.ppEnabledLayerNames = &validation_layer;
	}
#endif

	/* Creates the Vulkan instance. */
	vk_result = vkCreateInstance(&instance_info, NULL, &vk->instance);
	if (vk_result != VK_SUCCESS)
		goto unavailable;

	/* Queries the number of physical devices. */
	device_count = 0;
	vk_result = vkEnumeratePhysicalDevices(vk->instance, &device_count, NULL);
	if (vk_result != VK_SUCCESS || device_count == 0)
		goto unavailable;

	/* Allocates and populates the physical device array. */
	devices = noct_malloc(sizeof(*devices) * device_count);
	if (devices == NULL) {
		rt_out_of_memory(env);
		goto unavailable;
	}

	vk_result = vkEnumeratePhysicalDevices(vk->instance, &device_count, devices);
	if (vk_result != VK_SUCCESS) {
		noct_free(devices);
		goto unavailable;
	}

	/* Selects the highest-scoring compute-capable physical device. */
	best_score = 0;
	for (i = 0; i < device_count; i++) {
		family_count = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &family_count, NULL);
		if (family_count == 0)
			continue;

		families = noct_malloc(sizeof(*families) * family_count);
		if (families == NULL)
			continue;

		vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &family_count, families);
		for (j = 0; j < family_count; j++) {
			if ((families[j].queueFlags & VK_QUEUE_COMPUTE_BIT) == 0)
				continue;

			vkGetPhysicalDeviceProperties(devices[i], &properties);
			score = 1;
			if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
				score = 2;

			if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
				score = 3;

			if (score > best_score) {
				best_score = score;
				vk->physical_device = devices[i];
				vk->queue_family = j;
				strncpy(vk->device_name,
					properties.deviceName,
					sizeof(vk->device_name) - 1);
			}

			break;
		}

		noct_free(families);
	}

	noct_free(devices);

	/* Fails over to fallback execution if no compute device was found. */
	if (vk->physical_device == VK_NULL_HANDLE)
		goto unavailable;

	/* Creates the logical device and retrieves its compute queue. */
	priority = 1.0f;
	memset(&queue_info, 0, sizeof(queue_info));
	queue_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
	queue_info.queueFamilyIndex = vk->queue_family;
	queue_info.queueCount = 1;
	queue_info.pQueuePriorities = &priority;
	memset(&device_info, 0, sizeof(device_info));
	device_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
	device_info.queueCreateInfoCount = 1;
	device_info.pQueueCreateInfos = &queue_info;
	vk_result = vkCreateDevice(vk->physical_device,
				   &device_info,
				   NULL,
				   &vk->device);
	if (vk_result != VK_SUCCESS)
		goto unavailable;

	vkGetDeviceQueue(vk->device, vk->queue_family, 0, &vk->queue);

	/* Creates the resettable command pool used for compute submissions. */
	memset(&pool_info, 0, sizeof(pool_info));
	pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
	pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	pool_info.queueFamilyIndex = vk->queue_family;
	vk_result = vkCreateCommandPool(vk->device,
					&pool_info,
					NULL,
					&vk->command_pool);
	if (vk_result != VK_SUCCESS)
		goto unavailable;

	/* Logs the selected Vulkan device when accelerator info is enabled. */
	if (env->vm->config.accel_info)
		printf("ACCEL: Vulkan device: %s\n", vk->device_name);

	/* Succeeded: the VM now holds an initialized Vulkan runtime. */
	return vk;

unavailable:
	/* Marks the runtime unavailable so subsequent dispatches do not retry. */
	vk->unavailable = true;
	return NULL;
}

/* Compiles a kernel's GLSL source to SPIR-V and builds its Vulkan compute pipeline. */
static bool
accel_vk_make_pipeline(
	struct rt_env *env,
	struct accel_vk_runtime *vk,
	struct accel_kernel *kernel,
	const char *display_name)
{
	struct accel_vk_pipeline *pipeline;
	shaderc_compiler_t compiler;
	shaderc_compile_options_t options;
	shaderc_compilation_result_t result;
	shaderc_compilation_status status;
	VkShaderModuleCreateInfo shader_info;
	VkDescriptorSetLayoutBinding bindings[NOCT_ARG_MAX];
	VkDescriptorSetLayoutCreateInfo descriptor_info;
	VkPushConstantRange push_range;
	VkPipelineLayoutCreateInfo layout_info;
	VkPipelineShaderStageCreateInfo stage_info;
	VkComputePipelineCreateInfo compute_info;
	VkResult vk_result;
	uint32_t binding_count;
	uint32_t scalar_count;
	uint32_t i;
	const char *error;

	/* Reuses the already-compiled pipeline when present. */
	if (kernel->backend_data != NULL)
		return true;

	/* Logs pipeline compilation when accelerator info is enabled. */
	if (env->vm->config.accel_info)
		printf("ACCEL: kernel %s: compiling Vulkan pipeline\n", display_name);

	/* Initializes the shaderc compiler and Vulkan 1.1 target options. */
	compiler = shaderc_compiler_initialize();
	options = shaderc_compile_options_initialize();
	if (compiler == NULL || options == NULL)
		return false;

	shaderc_compile_options_set_target_env(options,
					       shaderc_target_env_vulkan,
					       shaderc_env_version_vulkan_1_1);

	/* Compiles the GLSL compute shader into SPIR-V bytecode. */
	result = shaderc_compile_into_spv(compiler,
					  kernel->glsl,
					  kernel->glsl_size,
					  shaderc_compute_shader,
					  kernel->name,
					  "main",
					  options);
	shaderc_compile_options_release(options);
	shaderc_compiler_release(compiler);

	/* Checks whether shader compilation succeeded and reports errors if enabled. */
	status = shaderc_compilation_status_compilation_error;
	if (result != NULL)
		status = shaderc_result_get_compilation_status(result);

	if (result == NULL || status != shaderc_compilation_status_success) {
		if (result == NULL)
			error = "shaderc failed";
		else
			error = shaderc_result_get_error_message(result);

#ifdef DEBUG_DUMP
		/* Always logs shader compilation failures in debug builds. */
		printf("ACCEL: kernel %s: shader compilation failed: %s\n",
		       display_name,
		       error);
#else
		/* Logs shader compilation failures when accelerator info is enabled. */
		if (env->vm->config.accel_info) {
			printf("ACCEL: kernel %s: shader compilation failed: %s\n",
			       display_name,
			       error);
		}
#endif

		if (result != NULL)
			shaderc_result_release(result);

		return false;
	}

	/* Allocates the pipeline state record. */
	pipeline = noct_calloc(1, sizeof(*pipeline));
	if (pipeline == NULL) {
		shaderc_result_release(result);
		return false;
	}

	/* Creates the Vulkan shader module from the compiled SPIR-V bytes. */
	memset(&shader_info, 0, sizeof(shader_info));
	shader_info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	shader_info.codeSize = shaderc_result_get_length(result);
	shader_info.pCode = (const uint32_t *)shaderc_result_get_bytes(result);
	vk_result = vkCreateShaderModule(vk->device,
					 &shader_info,
					 NULL,
					 &pipeline->shader_module);
	if (vk_result != VK_SUCCESS) {
		shaderc_result_release(result);
		noct_free(pipeline);
		return false;
	}

	shaderc_result_release(result);

	/* Counts scalar parameters and builds storage buffer descriptor bindings. */
	binding_count = 0;
	scalar_count = 0;
	memset(bindings, 0, sizeof(bindings));
	for (i = 0; i < kernel->param_count; i++) {
		if (kernel->param_transport[i] == ACCEL_TRANSPORT_SCALAR) {
			scalar_count++;
			continue;
		}

		bindings[binding_count].binding = i;
		bindings[binding_count].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		bindings[binding_count].descriptorCount = 1;
		bindings[binding_count].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
		binding_count++;
	}

	/* Creates the descriptor set layout for the kernel's buffer arguments. */
	memset(&descriptor_info, 0, sizeof(descriptor_info));
	descriptor_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	descriptor_info.bindingCount = binding_count;
	descriptor_info.pBindings = bindings;
	vk_result = vkCreateDescriptorSetLayout(vk->device,
						&descriptor_info,
						NULL,
						&pipeline->descriptor_layout);
	if (vk_result != VK_SUCCESS)
		goto failed;

	/* Verifies that push constants fit within the guaranteed 128-byte minimum. */
	pipeline->push_size = (1 + scalar_count) * 4;
	if (pipeline->push_size > 128)
		goto failed;

	/* Creates the pipeline layout combining the descriptor set and push constants. */
	memset(&push_range, 0, sizeof(push_range));
	push_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	push_range.size = pipeline->push_size;
	memset(&layout_info, 0, sizeof(layout_info));
	layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	layout_info.setLayoutCount = 1;
	layout_info.pSetLayouts = &pipeline->descriptor_layout;
	layout_info.pushConstantRangeCount = 1;
	layout_info.pPushConstantRanges = &push_range;
	vk_result = vkCreatePipelineLayout(vk->device,
					   &layout_info,
					   NULL,
					   &pipeline->pipeline_layout);
	if (vk_result != VK_SUCCESS)
		goto failed;

	/* Creates the compute pipeline object for the shader stage. */
	memset(&stage_info, 0, sizeof(stage_info));
	stage_info.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stage_info.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	stage_info.module = pipeline->shader_module;
	stage_info.pName = "main";
	memset(&compute_info, 0, sizeof(compute_info));
	compute_info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
	compute_info.stage = stage_info;
	compute_info.layout = pipeline->pipeline_layout;
	vk_result = vkCreateComputePipelines(vk->device,
					     VK_NULL_HANDLE,
					     1,
					     &compute_info,
					     NULL,
					     &pipeline->pipeline);
	if (vk_result != VK_SUCCESS)
		goto failed;

	/* Succeeded: caches the compiled pipeline on the kernel. */
	kernel->backend_data = pipeline;
	return true;

failed:
	/* Destroys any partially constructed pipeline objects before returning failure. */
	if (pipeline->pipeline_layout != VK_NULL_HANDLE)
		vkDestroyPipelineLayout(vk->device, pipeline->pipeline_layout, NULL);

	if (pipeline->descriptor_layout != VK_NULL_HANDLE)
		vkDestroyDescriptorSetLayout(vk->device, pipeline->descriptor_layout, NULL);

	if (pipeline->shader_module != VK_NULL_HANDLE)
		vkDestroyShaderModule(vk->device, pipeline->shader_module, NULL);

	noct_free(pipeline);
	return false;
}

/* Finds a Vulkan memory type index matching the required type bits and flags. */
static uint32_t
accel_vk_find_memory(
	struct accel_vk_runtime *vk,
	uint32_t bits,
	VkMemoryPropertyFlags flags)
{
	VkPhysicalDeviceMemoryProperties properties;
	uint32_t i;

	/* Queries the physical device memory types and returns the first match. */
	vkGetPhysicalDeviceMemoryProperties(vk->physical_device, &properties);
	for (i = 0; i < properties.memoryTypeCount; i++) {
		if ((bits & (1U << i)) != 0 &&
		    (properties.memoryTypes[i].propertyFlags & flags) == flags)
			return i;
	}

	/* Reports that no compatible memory type exists. */
	return UINT32_MAX;
}

/* Allocates and maps a host-coherent Vulkan storage buffer. */
static bool
accel_vk_make_buffer(
	struct accel_vk_runtime *vk,
	VkDeviceSize size,
	struct accel_vk_buffer *buffer)
{
	VkBufferCreateInfo buffer_info;
	VkMemoryRequirements requirements;
	VkMemoryAllocateInfo alloc_info;
	VkResult vk_result;
	uint32_t memory_type;

	/* Initializes the buffer descriptor and creates the Vulkan buffer handle. */
	memset(buffer, 0, sizeof(*buffer));
	buffer->size = size;
	memset(&buffer_info, 0, sizeof(buffer_info));
	buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	buffer_info.size = size;
	buffer_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	vk_result = vkCreateBuffer(vk->device,
				   &buffer_info,
				   NULL,
				   &buffer->buffer);
	if (vk_result != VK_SUCCESS)
		return false;

	/* Selects a host-visible, host-coherent memory type for the buffer. */
	vkGetBufferMemoryRequirements(vk->device, buffer->buffer, &requirements);
	memory_type = accel_vk_find_memory(vk,
					   requirements.memoryTypeBits,
					   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	if (memory_type == UINT32_MAX)
		goto failed;

	/* Allocates device memory for the buffer. */
	memset(&alloc_info, 0, sizeof(alloc_info));
	alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	alloc_info.allocationSize = requirements.size;
	alloc_info.memoryTypeIndex = memory_type;
	vk_result = vkAllocateMemory(vk->device,
				     &alloc_info,
				     NULL,
				     &buffer->memory);
	if (vk_result != VK_SUCCESS)
		goto failed;

	/* Binds the allocated memory to the buffer handle. */
	vk_result = vkBindBufferMemory(vk->device,
				       buffer->buffer,
				       buffer->memory,
				       0);
	if (vk_result != VK_SUCCESS)
		goto failed;

	/* Persistently maps the buffer into host address space. */
	vk_result = vkMapMemory(vk->device,
				buffer->memory,
				0,
				size,
				0,
				&buffer->mapped);
	if (vk_result != VK_SUCCESS)
		goto failed;

	/* Succeeded: the buffer is allocated, bound, and mapped. */
	return true;

failed:
	/* Releases any partially allocated buffer state. */
	accel_vk_free_buffer(vk, buffer);
	return false;
}

/* Unmaps and frees a Vulkan storage buffer and its backing memory. */
static void
accel_vk_free_buffer(
	struct accel_vk_runtime *vk,
	struct accel_vk_buffer *buffer)
{
	/* Unmaps, destroys, and frees whichever buffer handles were created. */
	if (buffer->mapped != NULL)
		vkUnmapMemory(vk->device, buffer->memory);

	if (buffer->buffer != VK_NULL_HANDLE)
		vkDestroyBuffer(vk->device, buffer->buffer, NULL);

	if (buffer->memory != VK_NULL_HANDLE)
		vkFreeMemory(vk->device, buffer->memory, NULL);

	memset(buffer, 0, sizeof(*buffer));
}

/* Returns the byte width of a Noct packed array element type. */
static size_t
accel_vk_element_width(
	int type)
{
	/* Maps packed element type tags to their element size in bytes. */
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

/* Resolves or allocates a persistent Vulkan resource for an accelerated packed array. */
static struct accel_vk_resource *
accel_vk_get_resource(
	struct rt_env *env,
	struct rt_packed *packed)
{
	struct accel_vk_runtime *vk;
	struct accel_vk_resource *resource;
	size_t width;
	size_t size;
	bool ok;

	/* Ignores packed arrays that are not marked as accelerator resources. */
	if (!packed->is_accel_resource)
		return NULL;

	/* Returns the already-allocated persistent resource when present. */
	if (packed->accel_backend_data != NULL)
		return packed->accel_backend_data;

	/* Ensures the Vulkan runtime is available. */
	vk = accel_vk_get_runtime(env);
	if (vk == NULL)
		return NULL;

	/* Computes the total byte size while guarding against multiplication overflow. */
	width = accel_vk_element_width(packed->type);
	if (width == 0 || packed->elem_size > SIZE_MAX / width)
		return NULL;

	size = packed->elem_size * width;

	/* Allocates the resource tracking node. */
	resource = noct_calloc(1, sizeof(*resource));
	if (resource == NULL) {
		rt_out_of_memory(env);
		return NULL;
	}

	/* Allocates the backing Vulkan buffer and seeds it with host contents. */
	ok = accel_vk_make_buffer(vk, (VkDeviceSize)size, &resource->storage);
	if (!ok) {
		noct_free(resource);
		return NULL;
	}

	memcpy(resource->storage.mapped, packed->packed_buffer, size);

	/* Links the persistent resource into the runtime's cleanup list. */
	resource->next = vk->resources;
	vk->resources = resource;
	packed->accel_backend_data = resource;

	if (env->vm->config.accel_info) {
		printf("ACCEL: Vulkan persistent resource allocated (%lu bytes)\n",
		       (unsigned long)size);
	}

	/* Succeeded: the persistent Vulkan resource is ready for use. */
	return resource;
}

/* Counts how many storage buffer descriptors a kernel requires. */
static uint32_t
accel_vk_descriptor_count(
	const struct accel_kernel *kernel)
{
	uint32_t count;
	uint32_t i;

	/* Counts every non-scalar kernel parameter as one storage buffer descriptor. */
	count = 0;
	for (i = 0; i < kernel->param_count; i++) {
		if (kernel->param_transport[i] != ACCEL_TRANSPORT_SCALAR)
			count++;
	}

	/* Succeeded: returns the number of buffer descriptors for the kernel. */
	return count;
}

/* Records descriptor updates, bindings, push constants, and a compute dispatch. */
static bool
accel_vk_record_dispatch(
	struct accel_vk_runtime *vk,
	VkDescriptorPool descriptor_pool,
	VkCommandBuffer command,
	struct accel_kernel *kernel,
	struct accel_vk_pipeline *pipeline,
	struct accel_vk_buffer **binding,
	const uint32_t *push,
	uint32_t group_count)
{
	VkDescriptorSetAllocateInfo set_info;
	VkDescriptorSet descriptor_set;
	VkDescriptorBufferInfo buffer_info[NOCT_ARG_MAX];
	VkWriteDescriptorSet writes[NOCT_ARG_MAX];
	VkResult vk_result;
	uint32_t descriptor_count;
	uint32_t i;

	/* Builds descriptor write entries for all buffer parameters of the kernel. */
	descriptor_count = 0;
	memset(buffer_info, 0, sizeof(buffer_info));
	memset(writes, 0, sizeof(writes));
	for (i = 0; i < kernel->param_count; i++) {
		if (kernel->param_transport[i] == ACCEL_TRANSPORT_SCALAR)
			continue;

		if (binding[i] == NULL)
			return false;

		buffer_info[descriptor_count].buffer = binding[i]->buffer;
		buffer_info[descriptor_count].range = binding[i]->size;
		writes[descriptor_count].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[descriptor_count].dstBinding = i;
		writes[descriptor_count].descriptorCount = 1;
		writes[descriptor_count].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		writes[descriptor_count].pBufferInfo = &buffer_info[descriptor_count];
		descriptor_count++;
	}

	/* Allocates a descriptor set from the dispatch pool. */
	memset(&set_info, 0, sizeof(set_info));
	set_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	set_info.descriptorPool = descriptor_pool;
	set_info.descriptorSetCount = 1;
	set_info.pSetLayouts = &pipeline->descriptor_layout;
	vk_result = vkAllocateDescriptorSets(vk->device,
					     &set_info,
					     &descriptor_set);
	if (vk_result != VK_SUCCESS)
		return false;

	/* Updates the allocated descriptor set and records the compute dispatch. */
	for (i = 0; i < descriptor_count; i++)
		writes[i].dstSet = descriptor_set;

	vkUpdateDescriptorSets(vk->device, descriptor_count, writes, 0, NULL);
	vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->pipeline);
	vkCmdBindDescriptorSets(command,
				VK_PIPELINE_BIND_POINT_COMPUTE,
				pipeline->pipeline_layout,
				0,
				1,
				&descriptor_set,
				0,
				NULL);
	vkCmdPushConstants(command,
			   pipeline->pipeline_layout,
			   VK_SHADER_STAGE_COMPUTE_BIT,
			   0,
			   pipeline->push_size,
			   push);
	vkCmdDispatch(command, group_count, 1, 1);

	/* Succeeded: the compute dispatch is recorded into the command buffer. */
	return true;
}

/* Inserts a compute-to-compute memory barrier between shader dispatches. */
static void
accel_vk_shader_barrier(
	VkCommandBuffer command)
{
	VkMemoryBarrier barrier;

	/* Synchronizes shader writes before subsequent compute reads or writes. */
	memset(&barrier, 0, sizeof(barrier));
	barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
	vkCmdPipelineBarrier(command,
			     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			     0,
			     1,
			     &barrier,
			     0,
			     NULL,
			     0,
			     NULL);
}

/* Executes a multi-step accelerator program on the Vulkan compute backend. */
static int
accel_vk_dispatch_program(
	struct rt_env *env,
	struct rt_func *func,
	uint32_t arg_count,
	struct rt_value *arg)
{
	struct accel_program *program;
	struct accel_vk_runtime *vk;
	struct accel_vk_buffer buffers[ACCEL_PROGRAM_MAX_BUFFERS];
	struct accel_vk_resource *resources[ACCEL_PROGRAM_MAX_BUFFERS];
	struct accel_vk_buffer *binding[NOCT_ARG_MAX];
	struct accel_buffer_desc *desc;
	struct accel_vk_buffer *zero_buffer;
	const struct accel_expr *binding_expr;
	int64_t scalar_arg[NOCT_ARG_MAX];
	int64_t buffer_length[ACCEL_PROGRAM_MAX_BUFFERS];
	uint32_t trip_count[ACCEL_PROGRAM_MAX_STEPS];
	struct accel_program_step *step;
	struct accel_kernel *kernel;
	struct accel_vk_pipeline *pipeline;
	VkPhysicalDeviceProperties properties;
	VkDescriptorPoolSize pool_size;
	VkDescriptorPoolCreateInfo pool_info;
	VkDescriptorPool descriptor_pool;
	VkCommandBufferAllocateInfo command_alloc;
	VkCommandBuffer command;
	VkCommandBufferBeginInfo begin_info;
	VkMemoryBarrier barrier;
	VkFenceCreateInfo fence_info;
	VkFence fence;
	VkSubmitInfo submit_info;
	VkResult vk_result;
	uint32_t push[NOCT_ARG_MAX + 1];
	uint32_t dispatch_count;
	uint32_t descriptor_count;
	uint32_t push_count;
	uint32_t group_count;
	uint32_t next_group_count;
	uint32_t current_buffer;
	uint32_t next_buffer;
	uint32_t bound_buffer;
	uint32_t outer;
	uint32_t i;
	uint32_t j;
	uint32_t k;
	int64_t evaluated;
	size_t byte_size;
	char validation_error[128];
	bool submitted;
	bool ok;
	int result;

	/* Validates the program structure and outer parameter count. */
	program = func->accel_program;
	if (program == NULL || arg_count != program->outer_param_count)
		return ACCEL_DISPATCH_FALLBACK;

	ok = accel_program_validate(program, validation_error, sizeof(validation_error));
	if (!ok) {
		if (env->vm->config.accel_info) {
			printf("ACCEL: Vulkan program %s rejected: %s\n",
			       func->name,
			       validation_error);
		}

		return ACCEL_DISPATCH_FALLBACK;
	}

	/* Collects integer scalar arguments for length and trip-count evaluation. */
	memset(scalar_arg, 0, sizeof(scalar_arg));
	memset(buffer_length, 0, sizeof(buffer_length));
	for (i = 0; i < arg_count; i++) {
		if (arg[i].type == NOCT_VALUE_INT)
			scalar_arg[i] = arg[i].val.i;
	}

	/* Checks outer packed array arguments and records their element lengths. */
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

	/* Evaluates internal buffer lengths and checks for byte-size overflow. */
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
		    (uint64_t)buffer_length[i] > SIZE_MAX / (size_t)program->buffer[i].element_width)
			return ACCEL_DISPATCH_FALLBACK;
	}

	/* Acquires the Vulkan runtime and queries device workgroup limits. */
	vk = accel_vk_get_runtime(env);
	if (vk == NULL)
		return ACCEL_DISPATCH_FALLBACK;

	vkGetPhysicalDeviceProperties(vk->physical_device, &properties);

	/* Compiles step pipelines and totals the required dispatches and descriptors. */
	dispatch_count = 0;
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
		if (trip_count[i] == 0)
			continue;

		group_count = (trip_count[i] + step->block_size - 1U) / step->block_size;
		if (group_count > properties.limits.maxComputeWorkGroupCount[0]) {
			if (step->kind != ACCEL_STEP_DOALL_DISPATCH)
				return ACCEL_DISPATCH_FALLBACK;

			group_count = properties.limits.maxComputeWorkGroupCount[0];
		}

		kernel = program->kernel[step->kernel];
		ok = accel_vk_make_pipeline(env, vk, kernel, kernel->name);
		if (!ok)
			return ACCEL_DISPATCH_FALLBACK;

		dispatch_count++;
		descriptor_count += accel_vk_descriptor_count(kernel);
		if (step->kind != ACCEL_STEP_DOSUM_REDUCTION)
			continue;

		kernel = program->kernel[step->fold_kernel];
		ok = accel_vk_make_pipeline(env, vk, kernel, kernel->name);
		if (!ok)
			return ACCEL_DISPATCH_FALLBACK;

		while (group_count > 1) {
			group_count = (group_count + step->block_size - 1U) / step->block_size;
			dispatch_count++;
			descriptor_count += accel_vk_descriptor_count(kernel);
		}
	}

	/* Initializes per-program Vulkan resource tracking before allocation. */
	memset(buffers, 0, sizeof(buffers));
	memset(resources, 0, sizeof(resources));
	descriptor_pool = VK_NULL_HANDLE;
	command = VK_NULL_HANDLE;
	fence = VK_NULL_HANDLE;
	submitted = false;
	result = ACCEL_DISPATCH_FALLBACK;

	/* Resolves persistent device buffers and allocates transient program buffers. */
	for (i = 0; i < program->buffer_count; i++) {
		desc = &program->buffer[i];
		byte_size = (size_t)buffer_length[i] * (size_t)desc->element_width;
		if (desc->origin == ACCEL_BUFFER_DEVICE_PTR) {
			resources[i] = accel_vk_get_resource(env, arg[desc->outer_param].val.packed);
			if (resources[i] == NULL ||
			    resources[i]->storage.size != (VkDeviceSize)byte_size)
				goto cleanup;

			continue;
		}

		if (byte_size == 0)
			byte_size = 4;

		ok = accel_vk_make_buffer(vk, (VkDeviceSize)byte_size, &buffers[i]);
		if (!ok)
			goto cleanup;

		byte_size = (size_t)buffer_length[i] * (size_t)desc->element_width;
		if (desc->upload && byte_size != 0) {
			memcpy(buffers[i].mapped,
			       arg[desc->outer_param].val.packed->packed_buffer,
			       byte_size);
		}
	}

	/* Creates the descriptor pool when at least one shader dispatch is needed. */
	if (dispatch_count != 0) {
		memset(&pool_size, 0, sizeof(pool_size));
		pool_size.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		pool_size.descriptorCount = descriptor_count;
		memset(&pool_info, 0, sizeof(pool_info));
		pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		pool_info.maxSets = dispatch_count;
		pool_info.poolSizeCount = 1;
		pool_info.pPoolSizes = &pool_size;
		vk_result = vkCreateDescriptorPool(vk->device,
						   &pool_info,
						   NULL,
						   &descriptor_pool);
		if (vk_result != VK_SUCCESS)
			goto cleanup;
	}

	/* Allocates and begins a one-time command buffer for all program steps. */
	memset(&command_alloc, 0, sizeof(command_alloc));
	command_alloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	command_alloc.commandPool = vk->command_pool;
	command_alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	command_alloc.commandBufferCount = 1;
	vk_result = vkAllocateCommandBuffers(vk->device, &command_alloc, &command);
	if (vk_result != VK_SUCCESS)
		goto cleanup;

	memset(&begin_info, 0, sizeof(begin_info));
	begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vk_result = vkBeginCommandBuffer(command, &begin_info);
	if (vk_result != VK_SUCCESS)
		goto cleanup;

	/* Makes host uploads visible to compute shaders before the first step. */
	memset(&barrier, 0, sizeof(barrier));
	barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	barrier.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
	vkCmdPipelineBarrier(command,
			     VK_PIPELINE_STAGE_HOST_BIT,
			     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			     0,
			     1,
			     &barrier,
			     0,
			     NULL,
			     0,
			     NULL);

	/* Records each program step and any multi-pass reduction folds. */
	for (i = 0; i < program->step_count; i++) {
		step = &program->step[i];
		if (trip_count[i] == 0) {
			if (step->kind == ACCEL_STEP_DOSUM_REDUCTION) {
				if (resources[step->result_buffer] != NULL)
					zero_buffer = &resources[step->result_buffer]->storage;
				else
					zero_buffer = &buffers[step->result_buffer];

				memset(&barrier, 0, sizeof(barrier));
				barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
				barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
				barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				vkCmdPipelineBarrier(command,
						     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
						     VK_PIPELINE_STAGE_TRANSFER_BIT,
						     0,
						     1,
						     &barrier,
						     0,
						     NULL,
						     0,
						     NULL);
				vkCmdFillBuffer(command, zero_buffer->buffer, 0, 4, 0);
				memset(&barrier, 0, sizeof(barrier));
				barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
				barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
				vkCmdPipelineBarrier(command,
						     VK_PIPELINE_STAGE_TRANSFER_BIT,
						     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
						     0,
						     1,
						     &barrier,
						     0,
						     NULL,
						     0,
						     NULL);
			}

			continue;
		}

		kernel = program->kernel[step->kernel];
		pipeline = kernel->backend_data;
		group_count = (trip_count[i] + step->block_size - 1U) / step->block_size;
		if (group_count > properties.limits.maxComputeWorkGroupCount[0])
			group_count = properties.limits.maxComputeWorkGroupCount[0];

		/* Resolves buffer bindings for the step kernel. */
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

		/* Evaluates scalar push constants for the step kernel. */
		push_count = 0;
		push[push_count++] = trip_count[i];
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
				memcpy(&push[push_count], &arg[outer].val.f, 4);
			} else {
				ok = accel_expr_evaluate(program,
							 step->binding[k].value,
							 arg_count,
							 scalar_arg,
							 buffer_length,
							 &evaluated);
				if (!ok || evaluated < INT_MIN || evaluated > INT_MAX)
					goto cleanup;

				push[push_count] = (uint32_t)evaluated;
			}

			push_count++;
		}

		ok = accel_vk_record_dispatch(vk,
					      descriptor_pool,
					      command,
					      kernel,
					      pipeline,
					      binding,
					      push,
					      group_count);
		if (!ok)
			goto cleanup;

		accel_vk_shader_barrier(command);

		if (step->kind != ACCEL_STEP_DOSUM_REDUCTION || group_count == 1)
			continue;

		/* Records tree-reduction fold passes until a single group produces the sum. */
		current_buffer = (uint32_t)step->scratch_buffer;
		kernel = program->kernel[step->fold_kernel];
		pipeline = kernel->backend_data;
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

			push[0] = group_count;
			push[1] = group_count;
			ok = accel_vk_record_dispatch(vk,
						      descriptor_pool,
						      command,
						      kernel,
						      pipeline,
						      binding,
						      push,
						      next_group_count);
			if (!ok)
				goto cleanup;

			accel_vk_shader_barrier(command);
			current_buffer = next_buffer;
			group_count = next_group_count;
		}
	}

	/* Flushes shader and transfer writes back to host memory for readback. */
	memset(&barrier, 0, sizeof(barrier));
	barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
	vkCmdPipelineBarrier(command,
			     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
			     VK_PIPELINE_STAGE_HOST_BIT,
			     0,
			     1,
			     &barrier,
			     0,
			     NULL,
			     0,
			     NULL);

	/* Finishes recording the program command buffer. */
	vk_result = vkEndCommandBuffer(command);
	if (vk_result != VK_SUCCESS)
		goto cleanup;

	/* Creates a fence and submits the program command buffer to the queue. */
	memset(&fence_info, 0, sizeof(fence_info));
	fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	vk_result = vkCreateFence(vk->device, &fence_info, NULL, &fence);
	if (vk_result != VK_SUCCESS)
		goto cleanup;

	memset(&submit_info, 0, sizeof(submit_info));
	submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	submit_info.commandBufferCount = 1;
	submit_info.pCommandBuffers = &command;
	vk_result = vkQueueSubmit(vk->queue, 1, &submit_info, fence);
	if (vk_result != VK_SUCCESS) {
		rt_error(env, "Vulkan queue submission failed for program '%s'.", func->name);
		result = ACCEL_DISPATCH_ERROR;
		goto cleanup;
	}

	/* Waits synchronously for all program steps to complete. */
	submitted = true;
	vk_result = vkWaitForFences(vk->device, 1, &fence, VK_TRUE, UINT64_MAX);
	if (vk_result != VK_SUCCESS) {
		rt_error(env, "Vulkan execution failed for program '%s'.", func->name);
		result = ACCEL_DISPATCH_ERROR;
		goto cleanup;
	}

	/* Copies downloaded program output buffers back to host packed arrays. */
	for (i = 0; i < program->buffer_count; i++) {
		desc = &program->buffer[i];
		if (!desc->download)
			continue;

		byte_size = (size_t)buffer_length[i] * (size_t)desc->element_width;
		if (byte_size != 0) {
			memcpy(arg[desc->outer_param].val.packed->packed_buffer,
			       buffers[i].mapped,
			       byte_size);
		}
	}

	result = ACCEL_DISPATCH_OK;

cleanup:
	/* Converts any post-submission failure into a hard dispatch error. */
	if (submitted && result == ACCEL_DISPATCH_FALLBACK)
		result = ACCEL_DISPATCH_ERROR;

	/* Releases synchronization, command, descriptor, and transient buffer objects. */
	if (fence != VK_NULL_HANDLE)
		vkDestroyFence(vk->device, fence, NULL);

	if (command != VK_NULL_HANDLE)
		vkFreeCommandBuffers(vk->device, vk->command_pool, 1, &command);

	if (descriptor_pool != VK_NULL_HANDLE)
		vkDestroyDescriptorPool(vk->device, descriptor_pool, NULL);

	for (i = 0; i < program->buffer_count; i++) {
		if (resources[i] == NULL)
			accel_vk_free_buffer(vk, &buffers[i]);
	}

	/* Reports fallback or error status to the caller. */
	if (result != ACCEL_DISPATCH_OK)
		return result;

	/* Succeeded: the Vulkan program completed and outputs were downloaded. */
	return ACCEL_DISPATCH_OK;
}
