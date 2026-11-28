/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * Restricted native-library resolver and process/VM lifetime management.
 */

#include "dynlib.h"
#include "noct-api.h"
#include "atomic.h"

#if defined(NOCT_USE_DYNLIB)
#include "dynlib-os.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Process-wide lifecycle states for a loaded OS shared library.
 *
 * Transitions from OPENING to either OPEN or FAILED under process_library_lock.
 */
enum process_library_state {
	PROCESS_LIBRARY_OPENING,
	PROCESS_LIBRARY_OPEN,
	PROCESS_LIBRARY_FAILED
};

/*
 * Per-VM lifecycle states for a native library initialization attempt.
 *
 * Transitions from LOADING to either LOADED or FAILED under the VM lock.
 */
enum vm_library_state {
	VM_LIBRARY_LOADING,
	VM_LIBRARY_LOADED,
	VM_LIBRARY_FAILED
};

/*
 * Process-wide record of one opened OS shared library.
 *
 * Linked into process_library_list and protected by process_library_lock.
 * Handles remain open for the lifetime of the process so function pointers
 * and static data stay valid.
 */
struct process_library {
	char *path;
	int state;
	void *handle;
	bool (CDECL *init)(const NoctAPI *api, NoctEnv *env);
	char error[512];
	struct process_library *next;
};

/*
 * Per-VM record of one native library loaded into a Noct VM instance.
 *
 * Linked into vm->library_list and freed when rt_cleanup_libraries() runs.
 */
struct rt_library_state {
	char *path;
	int state;
	struct rt_env *loading_env;
	char error[512];
	struct rt_library_state *next;
};

#if defined(NOCT_USE_DYNLIB)
/*
 * Singly-linked list of all OS shared libraries opened in this process.
 *
 * Protected by process_library_lock; entries are append-only and never freed
 * because OS handles intentionally remain loaded for the process lifetime.
 */
static struct process_library *process_library_list;

/*
 * Spinlock protecting process_library_list and entry state transitions.
 *
 * Zero means unlocked; acquired around list lookups and state updates.
 */
static int process_library_lock;
#endif

static bool dynlib_valid_name(const char *name);
static void dynlib_copy_error(char *dst, size_t size, const char *src);
#if defined(NOCT_USE_DYNLIB)
static char *dynlib_join(const char *dir, const char *name);
static char *dynlib_mapped_name(const char *name);
static const char *dynlib_target_triple(void);
static int dynlib_try_directory(const char *dir, const char *mapped, char **canonical, char *error, size_t error_size);
static int dynlib_resolve(struct rt_env *env, const char *name, char **canonical, char *error, size_t error_size);
static struct process_library *dynlib_get_process_library(const char *path, char *error, size_t error_size);
static void dynlib_vm_lock(struct rt_vm *vm);
static void dynlib_vm_unlock(struct rt_vm *vm);
#endif

/*
 * Loads and initializes a native library by name into the current VM.
 *
 * Resolves the library in restricted search paths, opens it once per process,
 * runs noct_library_init() inside a registration transaction, and records the
 * result on the VM.
 */
bool
rt_load_library(
	struct rt_env *env,
	const char *name,
	bool optional,
	bool *loaded)
{
#if !defined(NOCT_USE_DYNLIB)
	bool valid;

	/* Initialize the output flag before validation. */
	*loaded = false;

	/* Reject invalid library names even when dynlib is disabled. */
	valid = dynlib_valid_name(name);
	if (!valid) {
		rt_error(env,
			 N_TR("Invalid native library name \"%s\"."),
			 name != NULL ? name : "");
		return false;
	}

	/* Optional libraries succeed as not-loaded when dynlib is disabled. */
	if (optional)
		return true;

	/* Report that native library loading is unsupported on this target. */
	rt_error(env, N_TR("Native library loading is unavailable on this target."));
	return false;
#else
	char *canonical;
	char error[512];
	int resolve_result;
	struct rt_library_state *state;
	struct process_library *process;
	int vm_state;
	struct rt_env *loading_env;
	bool valid;
	bool tx_ok;
	bool init_result;
	uint64_t relax;
	int cmp;

	/* Initialize the output flag before validation. */
	*loaded = false;

	/* Validate the requested library identifier. */
	valid = dynlib_valid_name(name);
	if (!valid) {
		rt_error(env,
			 N_TR("Invalid native library name \"%s\"."),
			 name != NULL ? name : "");
		return false;
	}

	/* Disallow nested library loads while another init transaction is active. */
	if (env->library_transaction != NULL) {
		rt_error(env, N_TR("A native library cannot load another library during noct_library_init()."));
		return false;
	}

	/* Resolve the library name to a canonical file path. */
	error[0] = '\0';
	resolve_result = dynlib_resolve(env, name, &canonical, error, sizeof(error));
	if (resolve_result == 0) {
		if (optional)
			return true;
		rt_error(env, N_TR("Native library \"%s\" was not found."), name);
		return false;
	}
	if (resolve_result < 0) {
		rt_error(env, N_TR("Cannot resolve native library \"%s\": %s"), name, error);
		return false;
	}

	/* Claim or wait on the per-VM library state for this canonical path. */
	relax = CPU_RELAX_BASE_INITIALIZER;
retry_vm:
	dynlib_vm_lock(env->vm);

	for (state = env->vm->library_list; state != NULL; state = state->next) {
		cmp = strcmp(state->path, canonical);
		if (cmp == 0)
			break;
	}

	if (state != NULL) {
		vm_state = state->state;
		loading_env = state->loading_env;
		snprintf(error, sizeof(error), "%s", state->error);
		dynlib_vm_unlock(env->vm);

		if (vm_state == VM_LIBRARY_LOADED) {
			free(canonical);
			*loaded = true;
			return true;
		}
		if (vm_state == VM_LIBRARY_LOADING && loading_env != env) {
			cpu_relax(&relax);
			goto retry_vm;
		}
		free(canonical);
		if (vm_state == VM_LIBRARY_LOADING) {
			rt_error(env, N_TR("Recursive native library initialization is not supported."));
		} else {
			rt_error(env, N_TR("Native library \"%s\" previously failed: %s"), name, error);
		}
		return false;
	}

	state = noct_calloc(1, sizeof(*state));
	if (state == NULL) {
		dynlib_vm_unlock(env->vm);
		free(canonical);
		rt_out_of_memory(env);
		return false;
	}

	state->path = noct_strdup(canonical);
	if (state->path == NULL) {
		dynlib_vm_unlock(env->vm);
		free(canonical);
		noct_free(state);
		rt_out_of_memory(env);
		return false;
	}

	/* Mark the VM entry as LOADING so concurrent threads wait for completion. */
	state->state = VM_LIBRARY_LOADING;
	state->loading_env = env;
	state->next = env->vm->library_list;
	env->vm->library_list = state;

	dynlib_vm_unlock(env->vm);

	/* Open the shared library once at the process level. */
	process = dynlib_get_process_library(canonical, error, sizeof(error));
	free(canonical);
	if (process == NULL) {
		dynlib_vm_lock(env->vm);
		state->state = VM_LIBRARY_FAILED;
		state->loading_env = NULL;
		snprintf(state->error, sizeof(state->error), "%s", error);
		dynlib_vm_unlock(env->vm);

		rt_error(env, N_TR("Cannot load native library \"%s\": %s"), name, error);
		return false;
	}

	/* Begin an atomic FFI registration transaction for noct_library_init(). */
	tx_ok = rt_library_transaction_begin(env);
	if (!tx_ok) {
		dynlib_vm_lock(env->vm);
		state->state = VM_LIBRARY_FAILED;
		state->loading_env = NULL;
		snprintf(state->error, sizeof(state->error), "cannot begin registration");
		dynlib_vm_unlock(env->vm);

		return false;
	}

	/* Invoke the library's initialization entry point. */
	init_result = process->init(noct_get_api_table(), env);
	if (!init_result) {
		rt_library_transaction_abort(env);
		dynlib_vm_lock(env->vm);
		state->state = VM_LIBRARY_FAILED;
		state->loading_env = NULL;
		if (env->error_message[0] == '\0')
			rt_error(env, N_TR("Native library \"%s\" initialization failed."), name);
		dynlib_copy_error(state->error, sizeof(state->error), env->error_message);
		dynlib_vm_unlock(env->vm);

		return false;
	}

	/* Commit the registered functions and globals to the VM. */
	tx_ok = rt_library_transaction_commit(env);
	if (!tx_ok) {
		dynlib_vm_lock(env->vm);
		state->state = VM_LIBRARY_FAILED;
		state->loading_env = NULL;
		dynlib_copy_error(state->error, sizeof(state->error), env->error_message);
		dynlib_vm_unlock(env->vm);

		return false;
	}

	/* Mark the library as LOADED in the VM state table. */
	dynlib_vm_lock(env->vm);

	state->state = VM_LIBRARY_LOADED;
	state->loading_env = NULL;

	dynlib_vm_unlock(env->vm);

	/* Succeeded: native library is loaded and initialized in this VM. */
	*loaded = true;
	return true;
#endif
}

/*
 * Frees per-VM native library state records during VM teardown.
 *
 * Process-global OS library handles intentionally remain loaded.
 */
void
rt_cleanup_libraries(
	struct rt_vm *vm)
{
	struct rt_library_state *state;
	struct rt_library_state *next;

	/* Release every per-VM library record while leaving process handles intact. */
	for (state = vm->library_list; state != NULL; state = next) {
		next = state->next;
		noct_free(state->path);
		noct_free(state);
	}
	vm->library_list = NULL;
}

/* Validates that a native library name is a safe identifier. */
static bool
dynlib_valid_name(
	const char *name)
{
	const unsigned char *p;
	unsigned char c;

	/* Reject null pointers. */
	if (name == NULL)
		return false;

	/* Require an ASCII letter or underscore as the first character. */
	c = (unsigned char)name[0];
	if (!((c >= 'A' && c <= 'Z') ||
	      (c >= 'a' && c <= 'z') ||
	      c == '_'))
		return false;

	/* Require remaining characters to be alphanumeric, underscore, or hyphen. */
	for (p = (const unsigned char *)name + 1; *p != '\0'; p++) {
		if (!((*p >= 'A' && *p <= 'Z') ||
		      (*p >= 'a' && *p <= 'z') ||
		      (*p >= '0' && *p <= '9') ||
		      *p == '_' ||
		      *p == '-'))
			return false;
	}

	/* Succeeded: library name is valid. */
	return true;
}

/* Copies an error string into a fixed-size destination buffer with NUL termination. */
static void
dynlib_copy_error(
	char *dst,
	size_t size,
	const char *src)
{
	/* Do nothing if the destination buffer has zero capacity. */
	if (size == 0)
		return;

	/* Copy up to size - 1 bytes and force NUL termination. */
	strncpy(dst, src, size - 1);
	dst[size - 1] = '\0';
}

#if defined(NOCT_USE_DYNLIB)
/* Joins a directory path and file name with a slash separator. */
static char *
dynlib_join(
	const char *dir,
	const char *name)
{
	size_t size;
	char *path;

	/* Allocate and format the combined path string. */
	size = strlen(dir) + 1 + strlen(name) + 1;
	path = malloc(size);
	if (path != NULL)
		snprintf(path, size, "%s/%s", dir, name);

	/* Succeeded: returns the joined path or NULL on allocation failure. */
	return path;
}

/* Formats the platform-specific shared-library filename for a logical name. */
static char *
dynlib_mapped_name(
	const char *name)
{
	const char *prefix;
	const char *suffix;
	size_t size;
	char *mapped;

	/* Select the platform prefix and extension. */
#if defined(NOCT_TARGET_WINDOWS)
	prefix = "";
	suffix = ".dll";
#elif defined(__APPLE__)
	prefix = "lib";
	suffix = ".dylib";
#else
	prefix = "lib";
	suffix = ".so";
#endif

	/* Allocate and format the mapped filename. */
	size = strlen(prefix) + strlen(name) + strlen(suffix) + 1;
	mapped = malloc(size);
	if (mapped != NULL)
		snprintf(mapped, size, "%s%s%s", prefix, name, suffix);

	/* Succeeded: returns the mapped filename or NULL on allocation failure. */
	return mapped;
}

/* Returns the static arch-os target triple string for native library subdirectories. */
static const char *
dynlib_target_triple(
	void)
{
#if defined(NOCT_ARCH_X86_64)
#define NOCT_DYNLIB_ARCH "x86_64"
#elif defined(NOCT_ARCH_X86)
#define NOCT_DYNLIB_ARCH "x86"
#elif defined(NOCT_ARCH_ARM64)
#define NOCT_DYNLIB_ARCH "arm64"
#elif defined(NOCT_ARCH_ARM32)
#define NOCT_DYNLIB_ARCH "armv7"
#elif defined(NOCT_ARCH_PPC64)
#define NOCT_DYNLIB_ARCH "ppc64"
#elif defined(NOCT_ARCH_PPC32)
#define NOCT_DYNLIB_ARCH "ppc32"
#else
#define NOCT_DYNLIB_ARCH "unknown"
#endif

	/* Return the compile-time target triple literal. */
#if defined(NOCT_TARGET_WINDOWS)
	return NOCT_DYNLIB_ARCH "-windows";
#elif defined(__APPLE__)
	return NOCT_DYNLIB_ARCH "-macos";
#else
	return NOCT_DYNLIB_ARCH "-linux";
#endif
#undef NOCT_DYNLIB_ARCH
}

/* Probes a single directory for the mapped shared library file. */
static int
dynlib_try_directory(
	const char *dir,
	const char *mapped,
	char **canonical,
	char *error,
	size_t error_size)
{
	char *candidate;
	int result;

	/* Build the candidate library path inside dir. */
	candidate = dynlib_join(dir, mapped);
	if (candidate == NULL) {
		snprintf(error, error_size, "out of memory");
		return -1;
	}

	/* Ask the OS layer to resolve and validate the candidate path. */
	result = dynlib_os_resolve(candidate, canonical, error, error_size);
	free(candidate);

	/* Report an OS resolution error. */
	if (result < 0)
		return result;

	/* Succeeded: returns 1 if found, 0 if absent. */
	return result;
}

/* Searches allowed package, working, user, and system directories for a library. */
static int
dynlib_resolve(
	struct rt_env *env,
	const char *name,
	char **canonical,
	char *error,
	size_t error_size)
{
	char *mapped;
	const char *home;
	char *user_dir;
	char *native_dir;
	char *triple_dir;
	const char *package_dir;
	struct rt_func *func;
	int frame_index;
	int result;

	/* Map the logical library name to the platform shared-library filename. */
	*canonical = NULL;
	mapped = dynlib_mapped_name(name);
	if (mapped == NULL) {
		snprintf(error, error_size, "out of memory");
		return -1;
	}

	/* Walk the call stack to locate the nearest caller module's package_dir. */
	package_dir = NULL;
	for (frame_index = env->cur_frame_index; frame_index >= 0; frame_index--) {
		func = env->frame_alloc[frame_index].func;
		if (func != NULL &&
		    func->owner_module != NULL &&
		    func->owner_module->package_dir != NULL) {
			package_dir = func->owner_module->package_dir;
			break;
		}
	}

	/* Probe package-local native/<triple> and package root directories first. */
	if (package_dir != NULL) {
		native_dir = dynlib_join(package_dir, "native");
		if (native_dir == NULL) {
			snprintf(error, error_size, "out of memory");
			result = -1;
			goto out;
		}

		triple_dir = dynlib_join(native_dir, dynlib_target_triple());
		free(native_dir);
		if (triple_dir == NULL) {
			snprintf(error, error_size, "out of memory");
			result = -1;
			goto out;
		}

		result = dynlib_try_directory(triple_dir, mapped, canonical, error, error_size);
		free(triple_dir);
		if (result != 0)
			goto out;

		result = dynlib_try_directory(package_dir, mapped, canonical, error, error_size);
		if (result != 0)
			goto out;
	}

	/* Probe the current working directory. */
	result = dynlib_try_directory(".", mapped, canonical, error, error_size);
	if (result != 0)
		goto out;

	/* Probe the user's ~/.noct/libraries directory. */
#if defined(NOCT_TARGET_WINDOWS)
	home = getenv("USERPROFILE");
#else
	home = getenv("HOME");
#endif
	if (home != NULL && home[0] != '\0') {
		user_dir = dynlib_join(home, ".noct/libraries");
		if (user_dir == NULL) {
			snprintf(error, error_size, "out of memory");
			result = -1;
			goto out;
		}

		result = dynlib_try_directory(user_dir, mapped, canonical, error, error_size);
		free(user_dir);
		if (result != 0)
			goto out;
	}

	/* Probe standard system library directories on POSIX platforms. */
#if !defined(NOCT_TARGET_WINDOWS)
	result = dynlib_try_directory("/usr/local/share/noct/libraries", mapped, canonical, error, error_size);
	if (result == 0)
		result = dynlib_try_directory("/usr/share/noct/libraries", mapped, canonical, error, error_size);
#endif

out:
	/* Free the temporary mapped filename. */
	free(mapped);

	/* Report an OS resolution error. */
	if (result < 0)
		return result;

	/* Succeeded: returns 1 if resolved, 0 if not found. */
	return result;
}

/* Opens a shared library once per process and resolves noct_library_init. */
static struct process_library *
dynlib_get_process_library(
	const char *path,
	char *error,
	size_t error_size)
{
	struct process_library *library;
	void *handle;
	void *symbol;
	uint64_t relax;
	int cmp;
	bool opened;

	/* Look up an existing entry or insert a new OPENING entry under the process lock. */
	relax = CPU_RELAX_BASE_INITIALIZER;
retry:
	atomic_spin_lock(&process_library_lock);

	for (library = process_library_list; library != NULL; library = library->next) {
		cmp = strcmp(library->path, path);
		if (cmp != 0)
			continue;

		if (library->state == PROCESS_LIBRARY_OPENING) {
			atomic_spin_unlock(&process_library_lock);
			cpu_relax(&relax);
			goto retry;
		}
		if (library->state == PROCESS_LIBRARY_FAILED)
			snprintf(error, error_size, "%s", library->error);

		atomic_spin_unlock(&process_library_lock);
		if (library->state == PROCESS_LIBRARY_OPEN)
			return library;
		return NULL;
	}

	library = calloc(1, sizeof(*library));
	if (library == NULL) {
		atomic_spin_unlock(&process_library_lock);
		snprintf(error, error_size, "out of memory");
		return NULL;
	}

	library->path = malloc(strlen(path) + 1);
	if (library->path == NULL) {
		free(library);
		atomic_spin_unlock(&process_library_lock);
		snprintf(error, error_size, "out of memory");
		return NULL;
	}

	strcpy(library->path, path);
	library->state = PROCESS_LIBRARY_OPENING;
	library->next = process_library_list;
	process_library_list = library;

	atomic_spin_unlock(&process_library_lock);

	/* Open the OS shared library outside the lock. */
	handle = NULL;
	opened = dynlib_os_open(path, &handle, library->error, sizeof(library->error));
	if (!opened) {
		atomic_spin_lock(&process_library_lock);
		library->state = PROCESS_LIBRARY_FAILED;
		atomic_spin_unlock(&process_library_lock);

		snprintf(error, error_size, "%s", library->error);
		return NULL;
	}

	/* Resolve the required noct_library_init entry point. */
	symbol = dynlib_os_symbol(handle, "noct_library_init", library->error, sizeof(library->error));
	if (symbol == NULL) {
		/* The handle intentionally remains loaded even on failure. */
		atomic_spin_lock(&process_library_lock);
		library->handle = handle;
		library->state = PROCESS_LIBRARY_FAILED;
		atomic_spin_unlock(&process_library_lock);

		snprintf(error, error_size, "%s", library->error);
		return NULL;
	}

	/* ISO C has no data/function pointer conversion; platform loaders define it. */
	memcpy(&library->init, &symbol, sizeof(library->init));

	/* Publish the opened library handle and entry point to all threads. */
	atomic_spin_lock(&process_library_lock);

	library->handle = handle;
	library->state = PROCESS_LIBRARY_OPEN;

	atomic_spin_unlock(&process_library_lock);

	/* Succeeded: returns the process-wide library descriptor. */
	return library;
}

/* Acquires the per-VM library state lock when running in multithreaded mode. */
static void
dynlib_vm_lock(
	struct rt_vm *vm)
{
#if defined(NOCT_USE_MULTITHREAD)
	/* Serialize library state list access across VM threads. */
	if (vm->config.object_model == NOCT_OBJECT_MODEL_MULTI)
		atomic_spin_lock(&vm->library_state_lock);
#else
	UNUSED_PARAMETER(vm);
#endif
}

/* Releases the per-VM library state lock when running in multithreaded mode. */
static void
dynlib_vm_unlock(
	struct rt_vm *vm)
{
#if defined(NOCT_USE_MULTITHREAD)
	/* Release the VM library state lock acquired by dynlib_vm_lock(). */
	if (vm->config.object_model == NOCT_OBJECT_MODEL_MULTI)
		atomic_spin_unlock(&vm->library_state_lock);
#else
	UNUSED_PARAMETER(vm);
#endif
}
#endif
