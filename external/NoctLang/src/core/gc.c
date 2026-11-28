/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * Garbage Collector
 */

#include "runtime.h"
#include "gc.h"
#include "atomic.h"
#include "objectmodel.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stddef.h>
#include <assert.h>

/* False assertions. */
#define NEVER_COME_HERE		0
#define PINNED_VAR_NOT_FOUND	0

/* Inserts an element at the head of a doubly linked list. */
#define INSERT_TO_LIST(elem, list, prev, next)					\
	do {									\
		(elem)->prev = NULL;						\
		(elem)->next = (list);						\
		if ((list) != NULL) {						\
			assert(elem != (list)->next);				\
			(list)->prev = (elem);					\
		}								\
		(list) = (elem);						\
	} while (0)

/* Unlinks an element from a doubly linked list. */
#define UNLINK_FROM_LIST(elem, list, prev, next)				\
	do {									\
		if ((elem)->prev != NULL) {					\
			(elem)->prev->next = (elem)->next;			\
			if ((elem)->next != NULL)				\
				(elem)->next->prev = (elem)->prev;		\
		} else {							\
			if ((elem)->next != NULL)				\
				(elem)->next->prev = NULL;			\
			(list) = (elem)->next;					\
		}								\
		(elem)->prev = NULL;						\
		(elem)->next = NULL;						\
	} while (0)

/* Checks whether a runtime value holds a GC-managed heap reference. */
#define IS_REF_VAL(v)								\
	((v)->type == NOCT_VALUE_STRING ||					\
	 (v)->type == NOCT_VALUE_ARRAY ||					\
	 (v)->type == NOCT_VALUE_DICT ||					\
	 (v)->type == NOCT_VALUE_PACKED)

/*
 * Heap lock.
 *  - Guards the nursery arena, the tenure freelist, and the GC object
 *    lists against concurrent mutator allocations.
 *  - Critical sections are short and never park at a safepoint nor
 *    trigger a GC, so a plain spin lock does not deadlock with the
 *    stop-the-world machinery.
 */
#if defined(NOCT_USE_MULTITHREAD)
#define HEAP_LOCK(env)								\
	do {									\
		atomic_spin_lock(&(env)->vm->heap_lock);			\
	} while (0)
#define HEAP_UNLOCK(env)							\
	do {									\
		atomic_spin_unlock(&(env)->vm->heap_lock);			\
	} while (0)
#else
#define HEAP_LOCK(env)		do {} while (0)
#define HEAP_UNLOCK(env)	do {} while (0)
#endif

/* Checks whether a GC object resides in the nursery or graduate region. */
#define IS_YOUNG_OBJ(o)		((o)->region < RT_GC_REGION_TENURE)

/*
 * Pending native finalizer entry deferred until after a young collection
 * finishes unwinding the nursery arena.
 */
struct gc_finalize_entry {
	void *native_pointer;
	void (*native_finalizer)(void *native_pointer);
};

/* Forward declarations. */
static void env_gc_cleanup(struct rt_vm *vm);
static struct rt_string *rt_gc_alloc_string_graduate(struct rt_env *env, const char *data, size_t len, uint32_t hash);
static struct rt_string *rt_gc_alloc_string_tenure(struct rt_env *env, const char *data, size_t len, uint32_t hash);
static struct rt_array *rt_gc_alloc_array_graduate(struct rt_env *env, size_t size);
static struct rt_array *rt_gc_alloc_array_tenure(struct rt_env *env, size_t size);
static struct rt_dict *rt_gc_alloc_dict_graduate(struct rt_env *env, size_t size);
static struct rt_dict *rt_gc_alloc_dict_tenure(struct rt_env *env, size_t size);
static struct rt_packed *rt_gc_alloc_packed_graduate(struct rt_env *env, int type, size_t size, size_t elem_size, void *preallocated, void *native_pointer, void (*native_finalizer)(void *native_pointer));
static struct rt_packed *rt_gc_alloc_packed_tenure(struct rt_env *env, int type, size_t size, size_t elem_size, void *preallocated, void *native_pointer, void (*native_finalizer)(void *native_pointer));
static void rt_gc_young_gc(struct rt_env *env);
static void rt_gc_young_gc_body(struct rt_env *env);
static bool rt_gc_work_push(struct rt_env *env, struct rt_gc_object **slot);
static bool rt_gc_promoted_push(struct rt_env *env, struct rt_gc_object *obj);
static void rt_gc_note_promoted_cross_refs(struct rt_env *env, struct rt_gc_object *obj);
static bool rt_gc_copy_young_object(struct rt_env *env, struct rt_gc_object **root);
static void rt_gc_array_dict_follow_newer(struct rt_env *env, struct rt_gc_object **obj);
static struct rt_gc_object *rt_gc_promote_object(struct rt_env *env, struct rt_gc_object *obj);
static struct rt_gc_object *rt_gc_promote_string(struct rt_env *env, struct rt_gc_object *obj);
static struct rt_gc_object *rt_gc_promote_array(struct rt_env *env, struct rt_gc_object *obj);
static struct rt_gc_object *rt_gc_promote_dict(struct rt_env *env, struct rt_gc_object *obj);
static struct rt_gc_object *rt_gc_promote_packed(struct rt_env *env, struct rt_gc_object *obj);
static struct rt_gc_object *rt_gc_copy_string_to_graduate(struct rt_env *env, struct rt_string *old_obj);
static struct rt_gc_object *rt_gc_copy_array_to_graduate(struct rt_env *env, struct rt_array *old_obj);
static struct rt_gc_object *rt_gc_copy_dict_to_graduate(struct rt_env *env, struct rt_dict *old_obj);
static struct rt_gc_object *rt_gc_copy_packed_to_graduate(struct rt_env *env, struct rt_packed *old_obj);
static void rt_gc_old_gc(struct rt_env *env);
static void rt_gc_old_gc_body(struct rt_env *env);
static bool rt_gc_mark_old_object(struct rt_env *env, struct rt_gc_object **obj);
static void rt_gc_finalize_object(struct rt_gc_object *obj);
static void rt_gc_free_old_object(struct rt_env *env, struct rt_gc_object *obj);
static struct rt_gc_object *rt_gc_compact_remap(struct rt_env *env, struct rt_gc_object *obj);
static void rt_gc_compact_update_value(struct rt_env *env, struct rt_value *v);
static void rt_gc_compact_update_object(struct rt_env *env, struct rt_gc_object *obj);
static bool rt_gc_compact_gc_body(struct rt_env *env);
static bool rt_gc_compact_gc(struct rt_env *env);
static void *nursery_alloc(struct rt_env *env, size_t size);
static void *graduate_alloc(struct rt_env *env, size_t size);
static int rt_gc_tenure_bin(size_t size);
static void rt_gc_tenure_rebuild_bins(struct rt_env *env);
static void *rt_gc_tenure_alloc(struct rt_env *env, size_t size);
static void rt_gc_tenure_free(struct rt_env *env, void *p);

/*
 * Initializes the garbage collector and allocates its memory regions.
 */
bool
rt_gc_init(
	struct rt_vm *vm)
{
	/* Zeroes the collector state before initializing arenas. */
	memset(&vm->gc, 0, sizeof(struct rt_gc_info));

	/* Initializes the nursery arena. */
	if (!arena_init(&vm->gc.nursery_arena, vm->config.gc_nursery_size))
		return false;

	/* Initializes both semi-spaces of the graduate arena. */
	if (!arena_init(&vm->gc.graduate_arena[0], vm->config.gc_graduate_size))
		return false;

	if (!arena_init(&vm->gc.graduate_arena[1], vm->config.gc_graduate_size))
		return false;

	vm->gc.cur_grad_from = 0;
	vm->gc.cur_grad_to = 1;

	/* Allocates the tenure freelist region. */
	vm->gc.tenure_freelist.top = noct_calloc(1, vm->config.gc_tenure_size);
	if (vm->gc.tenure_freelist.top == NULL)
		return false;

	vm->gc.tenure_freelist.end = vm->gc.tenure_freelist.top + vm->config.gc_tenure_size;
	vm->gc.tenure_frontier = vm->gc.tenure_freelist.top;

	/* Succeeded: all GC regions are initialized. */
	return true;
}

/*
 * Finalizes all remaining GC objects and releases collector memory regions.
 */
void
rt_gc_cleanup(
	struct rt_vm *vm)
{
	struct rt_gc_object *obj;

	/* Finalizes all native owners still reachable in the nursery. */
	for (obj = vm->gc.nursery_list; obj != NULL; obj = obj->next)
		rt_gc_finalize_object(obj);

	/* Finalizes all native owners still reachable in the graduate space. */
	for (obj = vm->gc.graduate_list; obj != NULL; obj = obj->next)
		rt_gc_finalize_object(obj);

	/* Finalizes all native owners in the graduate evacuation list. */
	for (obj = vm->gc.graduate_new_list; obj != NULL; obj = obj->next)
		rt_gc_finalize_object(obj);

	/* Finalizes all native owners in the tenure region. */
	for (obj = vm->gc.tenure_list; obj != NULL; obj = obj->next)
		rt_gc_finalize_object(obj);

	/* Releases the collector's arenas and worklists. */
	env_gc_cleanup(vm);
}

/*
 * Allocates a string object in the appropriate region.
 */
struct rt_string *
rt_gc_alloc_string(
	struct rt_env *env,
	const char *data,
	size_t len,
	uint32_t hash)
{
	struct rt_string *rts;
	char *s;
	char *saved;
	int retry;

	saved = NULL;

	/* Rejects a string length that overflows the header size. */
	if (len > SIZE_MAX - sizeof(struct rt_string)) {
		rt_out_of_memory(env);
		return NULL;
	}

	/* Routes large strings directly to the tenure region. */
	if (len >= env->vm->config.gc_lop_threshold) {
		rts = rt_gc_alloc_string_tenure(env, data, len, hash);
		if (rts == NULL)
			return NULL;

		/* Succeeded: large string allocated in tenure. */
		return rts;
	}

	/* Attempts allocation in the nursery, collecting if necessary. */
	for (retry = 0; retry <= 2; retry++) {
		HEAP_LOCK(env);

		rts = nursery_alloc(env, sizeof(struct rt_string) + len);
		if (rts == NULL) {
			HEAP_UNLOCK(env);

			/* Retries after collecting the appropriate generations. */
			if (retry == 0) {
				/*
				 * "data" may point into the heap we are about
				 * to collect, so save it before collecting.
				 */
				if (saved == NULL) {
					saved = noct_malloc(len);
					if (saved == NULL) {
						rt_out_of_memory(env);
						return NULL;
					}

					memcpy(saved, data, len);
					data = saved;
				}

				rt_gc_young_gc(env);
				continue;
			} else if (retry == 1) {
				/*
				 * The young collection alone was not
				 * enough: the tenure region may be full of
				 * dead copies only the old GC can reclaim,
				 * which also starves the young GC's promote
				 * path (a full tenure demotes promotions
				 * into the tiny graduate space). Collect
				 * the old generation, compact, and give the
				 * young collection one more try -- from
				 * here, at top level, where nesting is not
				 * a concern.
				 */
				rt_gc_old_gc(env);
				rt_gc_compact_gc(env);
				rt_gc_young_gc(env);
				continue;
			} else {
				noct_free(saved);
				rt_out_of_memory(env);
				return NULL;
			}
		}

		/* Copies the string payload into the inline buffer. */
		s = (char *)rts + sizeof(struct rt_string);
		memcpy(s, data, len);
		noct_free(saved);
		saved = NULL;

		/* Initializes the GC object header and links it into the nursery. */
		memset(&rts->head, 0, sizeof(struct rt_gc_object));
		rts->head.type = RT_GC_TYPE_STRING;
		rts->head.region = RT_GC_REGION_NURSERY;
		rts->head.size = sizeof(struct rt_string) + len;
		INSERT_TO_LIST(&rts->head, env->vm->gc.nursery_list, prev, next);

		HEAP_UNLOCK(env);

		/* Initializes the string metadata fields. */
		rts->data = s;
		rts->len = len;
		rts->hash = hash;
		rts->cache_index = 0;
		rts->cache_ofs = 0;

		/* Succeeded: the string is allocated in the nursery. */
		return rts;
	}

	/* Reports allocation failure after all collection retries. */
	rt_out_of_memory(env);
	return NULL;
}

/*
 * Allocates an array object in the appropriate region.
 */
struct rt_array *
rt_gc_alloc_array(
	struct rt_env *env,
	size_t size)
{
	struct rt_array *arr;
	size_t len;
	struct rt_value *table;
	int retry;

	assert(env != NULL);

	/*
	 * An empty container still needs a backing block. Use the
	 * minimum allocation size rather than rejecting size 0.
	 */
	if (size < 2)
		size = 2;

	/* Rejects an element count that overflows the backing table size. */
	if (size >= SIZE_MAX / sizeof(struct rt_value)) {
		rt_out_of_memory(env);
		return NULL;
	}

	if (size > (SIZE_MAX - sizeof(struct rt_array)) / sizeof(struct rt_value)) {
		rt_out_of_memory(env);
		return NULL;
	}

	/* Routes large arrays directly to the tenure region. */
	len = size * sizeof(struct rt_value);
	if (len >= env->vm->config.gc_lop_threshold) {
		arr = rt_gc_alloc_array_tenure(env, size);
		if (arr == NULL)
			return NULL;

		/* Succeeded: large array allocated in tenure. */
		return arr;
	}

	/* Attempts allocation in the nursery, collecting if necessary. */
	for (retry = 0; retry <= 2; retry++) {
		HEAP_LOCK(env);

		arr = nursery_alloc(env, sizeof(struct rt_array) + size * sizeof(struct rt_value));
		if (arr == NULL) {
			HEAP_UNLOCK(env);

			/* Retries after collecting the appropriate generations. */
			if (retry == 0) {
				rt_gc_young_gc(env);
				continue;
			} else if (retry == 1) {
				/*
				 * Not enough: reclaim the old
				 * generation and retry once more. See
				 * rt_gc_alloc_string.
				 */
				rt_gc_old_gc(env);
				rt_gc_compact_gc(env);
				rt_gc_young_gc(env);
				continue;
			} else {
				rt_out_of_memory(env);
				return NULL;
			}
		}

		/* Initializes the GC header and links it into the nursery. */
		table = (struct rt_value *)((char *)arr + sizeof(struct rt_array));
		memset(&arr->head, 0, sizeof(struct rt_gc_object));
		arr->head.type = RT_GC_TYPE_ARRAY;
		arr->head.region = RT_GC_REGION_NURSERY;
		arr->head.size = sizeof(struct rt_array) + size * sizeof(struct rt_value);
		INSERT_TO_LIST(&arr->head, env->vm->gc.nursery_list, prev, next);

		HEAP_UNLOCK(env);

		/* Initializes the array metadata fields. */
		arr->alloc_size = size;
		arr->size = 0;
		arr->table = table;
		arr->newer = NULL;
#if defined(NOCT_USE_MULTITHREAD)
		arr->shared = 0;
		arr->write_lock = 0;
		arr->seqlock = 0;
		arr->creator = env;
#endif

		/* Succeeded: the array is allocated in the nursery. */
		return arr;
	}

	/* Reports allocation failure after all collection retries. */
	rt_out_of_memory(env);
	return NULL;
}

/*
 * Allocates a dictionary object in the appropriate region.
 */
struct rt_dict *
rt_gc_alloc_dict(
	struct rt_env *env,
	size_t size)
{
	struct rt_dict *dict;
	struct rt_value *key_table;
	struct rt_value *value_table;
	int retry;

	assert(env != NULL);

	/*
	 * An empty container still needs a backing block; use the
	 * minimum allocation size rather than rejecting size 0.
	 */
	if (size < 2)
		size = 2;

	/* Rejects a slot count that overflows the key and value tables. */
	if (size >= SIZE_MAX / 2 / sizeof(struct rt_value)) {
		rt_out_of_memory(env);
		return NULL;
	}

	if (size > (SIZE_MAX - sizeof(struct rt_dict)) / 2 / sizeof(struct rt_value)) {
		rt_out_of_memory(env);
		return NULL;
	}

	/* Routes large dictionaries directly to the tenure region. */
	if (2 * size * sizeof(struct rt_value) >= env->vm->config.gc_lop_threshold) {
		dict = rt_gc_alloc_dict_tenure(env, size);
		if (dict == NULL)
			return NULL;

		/* Succeeded: large dictionary allocated in tenure. */
		return dict;
	}

	/* Attempts allocation in the nursery, collecting if necessary. */
	for (retry = 0; retry <= 2; retry++) {
		HEAP_LOCK(env);

		dict = nursery_alloc(env, sizeof(struct rt_dict) + 2 * size * sizeof(struct rt_value));
		if (dict == NULL) {
			HEAP_UNLOCK(env);

			/* Retries after collecting the appropriate generations. */
			if (retry == 0) {
				rt_gc_young_gc(env);
				continue;
			} else if (retry == 1) {
				/*
				 * Not enough: reclaim the old
				 * generation and retry once more. See
				 * rt_gc_alloc_string.
				 */
				rt_gc_old_gc(env);
				rt_gc_compact_gc(env);
				rt_gc_young_gc(env);
				continue;
			} else {
				rt_out_of_memory(env);
				return NULL;
			}
		}

		/* Computes the inline key and value table pointers. */
		key_table = (struct rt_value *)((char *)dict + sizeof(struct rt_dict));
		value_table = (struct rt_value *)((char *)dict + sizeof(struct rt_dict) + size * sizeof(struct rt_value));

		/* Initializes the GC header and links it into the nursery. */
		memset(&dict->head, 0, sizeof(struct rt_gc_object));
		dict->head.type = RT_GC_TYPE_DICT;
		dict->head.region = RT_GC_REGION_NURSERY;
		dict->head.size = sizeof(struct rt_dict) + 2 * size * sizeof(struct rt_value);
		INSERT_TO_LIST(&dict->head, env->vm->gc.nursery_list, prev, next);

		HEAP_UNLOCK(env);

		/* Initializes the dictionary metadata fields. */
		dict->alloc_size = size;
		dict->size = 0;
		dict->key = key_table;
		dict->value = value_table;
		dict->newer = NULL;
		dict->native_pointer = NULL;
		dict->native_finalizer = NULL;
		dict->is_frozen = false;
#if defined(NOCT_USE_MULTITHREAD)
		dict->shared = 0;
		dict->write_lock = 0;
		dict->seqlock = 0;
		dict->creator = env;
#endif

		/* Succeeded: the dictionary is allocated in the nursery. */
		return dict;
	}

	/* Reports allocation failure after all collection retries. */
	rt_out_of_memory(env);
	return NULL;
}

/*
 * Allocates a packed object in the appropriate region.
 */
struct rt_packed *
rt_gc_alloc_packed(
	struct rt_env *env,
	int type,
	size_t size,
	size_t elem_size,
	void *preallocated,
	void *native_pointer,
	void (*native_finalizer)(void *native_pointer))
{
	struct rt_packed *packed;
	void *p;
	int retry;

	assert(env != NULL);
	assert(size > 0);
	assert(elem_size > 0);
	assert((native_pointer == NULL) == (native_finalizer == NULL));

	/* Omits inline payload storage when using a preallocated buffer. */
	if (preallocated != NULL)
		size = 0;

	/* Keeps owned external buffers in tenure so ownership is never duplicated. */
	if (native_finalizer != NULL) {
		packed = rt_gc_alloc_packed_tenure(env,
						   type,
						   size,
						   elem_size,
						   preallocated,
						   native_pointer,
						   native_finalizer);
		if (packed == NULL)
			return NULL;

		/* Succeeded: finalized packed object allocated in tenure. */
		return packed;
	}

	/* Routes large packed objects directly to the tenure region. */
	if (size >= env->vm->config.gc_lop_threshold) {
		packed = rt_gc_alloc_packed_tenure(env,
						   type,
						   size,
						   elem_size,
						   preallocated,
						   NULL,
						   NULL);
		if (packed == NULL)
			return NULL;

		/* Succeeded: large packed object allocated in tenure. */
		return packed;
	}

	/* Attempts allocation in the nursery, collecting if necessary. */
	for (retry = 0; retry <= 2; retry++) {
		HEAP_LOCK(env);

		packed = nursery_alloc(env, sizeof(struct rt_packed) + size);
		if (packed == NULL) {
			HEAP_UNLOCK(env);

			/* Retries after collecting the appropriate generations. */
			if (retry == 0) {
				rt_gc_young_gc(env);
				continue;
			} else if (retry == 1) {
				/*
				 * Not enough: reclaim the old
				 * generation and retry once more. See
				 * rt_gc_alloc_string.
				 */
				rt_gc_old_gc(env);
				rt_gc_compact_gc(env);
				rt_gc_young_gc(env);
				continue;
			} else {
				rt_out_of_memory(env);
				return NULL;
			}
		}

		/* Selects the inline payload buffer or caller-supplied storage. */
		if (preallocated == NULL) {
			p = (char *)packed + sizeof(struct rt_packed);
		} else {
			p = preallocated;
		}

		/* Initializes the GC header and links it into the nursery. */
		memset(&packed->head, 0, sizeof(struct rt_gc_object));
		packed->head.type = RT_GC_TYPE_PACKED;
		packed->head.region = RT_GC_REGION_NURSERY;
		packed->head.size = sizeof(struct rt_packed) + size;
		INSERT_TO_LIST(&packed->head, env->vm->gc.nursery_list, prev, next);

		HEAP_UNLOCK(env);

		/* Initializes the packed metadata fields. */
		packed->type = type;
		packed->size = size;
		packed->elem_size = elem_size;
		packed->packed_typed = false;
		packed->packed_buffer = p;
		packed->native_pointer = NULL;
		packed->native_finalizer = NULL;

		/* Succeeded: the packed object is allocated in the nursery. */
		return packed;
	}

	/* Reports allocation failure after all collection retries. */
	rt_out_of_memory(env);
	return NULL;
}

/*
 * Records an array in the remember set when it references a young object.
 */
void
rt_gc_array_write_barrier(
	struct rt_env *env,
	struct rt_array *arr,
	size_t index,
	struct rt_value *val)
{
	UNUSED_PARAMETER(index);

	/*
	 * Adds the tenured array to the remember set when it acquires a
	 * reference to a nursery or graduate object.
	 */
	if (arr->head.region == RT_GC_REGION_TENURE &&
	    IS_REF_VAL(val) &&
	    IS_YOUNG_OBJ(val->val.obj)) {
		HEAP_LOCK(env);

		if (!arr->head.rem_flg) {
			arr->head.rem_flg = true;
			INSERT_TO_LIST(&arr->head, env->vm->gc.remember_set, rem_prev, rem_next);
		}

		HEAP_UNLOCK(env);
	}
}

/*
 * Records a dictionary in the remember set when it references a young object.
 */
void
rt_gc_dict_write_barrier(
	struct rt_env *env,
	struct rt_dict *dict,
	struct rt_value *val)
{
	/*
	 * Adds the tenured dictionary to the remember set when it acquires
	 * a reference to a nursery or graduate object.
	 */
	if (dict->head.region == RT_GC_REGION_TENURE &&
	    IS_REF_VAL(val) &&
	    IS_YOUNG_OBJ(val->val.obj)) {
		HEAP_LOCK(env);

		if (!dict->head.rem_flg) {
			dict->head.rem_flg = true;
			INSERT_TO_LIST(&dict->head, env->vm->gc.remember_set, rem_prev, rem_next);
		}

		HEAP_UNLOCK(env);
	}
}

/*
 * Pins a C global variable as a GC root.
 */
bool
rt_gc_pin_global(
	struct rt_env *env,
	struct rt_value *val)
{
	assert(env != NULL);
	assert(val != NULL);

	/* Rejects pinning when the global pin table is full. */
	if (env->vm->pinned_count == RT_GLOBAL_PIN_MAX) {
		rt_error(env, N_TR("Too many pinned global variables."));
		return false;
	}

	/* Appends the global slot to the VM pin table. */
	env->vm->pinned[env->vm->pinned_count++] = val;

	/* Succeeded: the global slot is pinned. */
	return true;
}

/*
 * Unpins a C global variable from the GC roots.
 */
bool
rt_gc_unpin_global(
	struct rt_env *env,
	struct rt_value *val)
{
	int i;

	assert(env != NULL);
	assert(val != NULL);

	/* Scans from the top because global pins are usually LIFO. */
	for (i = (int)env->vm->pinned_count - 1; i >= 0; i--) {
		if (env->vm->pinned[i] == val) {
			if (i != (int)env->vm->pinned_count - 1) {
				memmove(&env->vm->pinned[i],
					&env->vm->pinned[i + 1],
					(size_t)(RT_GLOBAL_PIN_MAX - i - 1) * sizeof(struct rt_value *));
			}

			env->vm->pinned_count--;

			/* Succeeded: the global slot was unpinned. */
			return true;
		}
	}

	assert(PINNED_VAR_NOT_FOUND);

	/* Reports that the requested slot was not pinned. */
	return false;
}

/*
 * Pins a C local variable as a GC root in the current frame.
 */
bool
rt_gc_pin_local(
	struct rt_env *env,
	struct rt_value *val)
{
	assert(env != NULL);
	assert(val != NULL);

	/* Rejects pinning when the frame's local pin table is full. */
	if (env->frame->pinned_count == RT_LOCAL_PIN_MAX) {
		rt_error(env, N_TR("Too many pinned local variables."));
		return false;
	}

	/*
	 * Zero-clear the slot so it holds a GC-safe integer 0 until the
	 * caller fills in the real value.  Pinning makes this slot a GC
	 * root immediately, so an uninitialized NoctValue whose garbage
	 * type byte happens to pass IS_REF_VAL would be scanned as a wild
	 * pointer (heap corruption).  The intrinsic convention is
	 * pin-first, fill-after, so clearing here is always safe.
	 */
	val->type = NOCT_VALUE_INT;
	val->val.l = 0;

	/* Appends the local slot to the current frame's pin table. */
	env->frame->pinned[env->frame->pinned_count++] = val;

	/* Succeeded: the local slot is pinned. */
	return true;
}

/*
 * Unpins a C local variable from the current frame's GC roots.
 */
bool
rt_gc_unpin_local(
	struct rt_env *env,
	struct rt_value *val)
{
	uint32_t i;

	assert(env != NULL);
	assert(val != NULL);

	/* Removes the matching slot from the current frame's pin table. */
	for (i = 0; i < env->frame->pinned_count; i++) {
		if (env->frame->pinned[i] == val) {
			memmove(&env->frame->pinned[i],
				&env->frame->pinned[i + 1],
				(RT_LOCAL_PIN_MAX - i - 1) * sizeof(struct rt_value *));
			env->frame->pinned_count--;

			/* Succeeded: the local slot was unpinned. */
			return true;
		}
	}

	assert(PINNED_VAR_NOT_FOUND);

	/* Reports that the requested slot was not pinned. */
	return false;
}

/*
 * Retrieves the approximate heap usage in bytes.
 */
bool
rt_gc_get_heap_usage(
	struct rt_env *env,
	size_t *ret)
{
	UNUSED_PARAMETER(env);

	assert(env != NULL);
	assert(ret != NULL);

	/* Returns zero until heap accounting is implemented. */
	*ret = 0;

	/* Succeeded: the heap usage placeholder is stored in *ret. */
	return true;
}

/*
 * Manually triggers a young generation garbage collection.
 */
void
rt_gc_level1_gc(
	struct rt_env *env)
{
	rt_gc_young_gc(env);
}

/*
 * Manually triggers young and old generation garbage collections.
 */
void
rt_gc_level2_gc(
	struct rt_env *env)
{
	rt_gc_young_gc(env);
	rt_gc_old_gc(env);
}

/*
 * Manually triggers young, old, and compacting garbage collections.
 */
void
rt_gc_level3_gc(
	struct rt_env *env)
{
	rt_gc_young_gc(env);
	rt_gc_old_gc(env);
	rt_gc_compact_gc(env);
}

/*
 * Static Helpers
 */

/* Releases the garbage collector's traversal worklists and arenas. */
static void
env_gc_cleanup(
	struct rt_vm *vm)
{
	/* Frees the traversal worklists. */
	noct_free(vm->gc.work);
	noct_free(vm->gc.promoted);

	/* Releases the nursery arena. */
	arena_cleanup(&vm->gc.nursery_arena);

	/* Releases both graduate arenas. */
	arena_cleanup(&vm->gc.graduate_arena[0]);
	arena_cleanup(&vm->gc.graduate_arena[1]);

	/* Releases the tenure freelist region. */
	noct_free(vm->gc.tenure_freelist.top);
}

/* Allocates a string object in the graduate region. */
static struct rt_string *
rt_gc_alloc_string_graduate(
	struct rt_env *env,
	const char *data,
	size_t len,
	uint32_t hash)
{
	struct rt_string *rts;
	char *s;

	/* Rejects a string length that overflows the header size. */
	if (len > SIZE_MAX - sizeof(struct rt_string)) {
		rt_out_of_memory(env);
		return NULL;
	}

	/*
	 * This function is only called from the young GC,
	 * and thus, we don't use young GC for a retry here.
	 */

	/* Attempts allocation in the graduate arena first. */
	rts = graduate_alloc(env, sizeof(struct rt_string) + len);
	if (rts != NULL) {
		s = (char *)rts + sizeof(struct rt_string);
		memcpy(s, data, len);

		/* Initializes the GC header and links it into the new graduate list. */
		memset(&rts->head, 0, sizeof(struct rt_gc_object));
		rts->head.type = RT_GC_TYPE_STRING;
		rts->head.region = RT_GC_REGION_GRADUATE;
		rts->head.size = sizeof(struct rt_string) + len;
		INSERT_TO_LIST(&rts->head, env->vm->gc.graduate_new_list, prev, next);

		/* Initializes the string metadata fields. */
		rts->data = s;
		rts->len = len;
		rts->hash = hash;
		rts->cache_index = 0;
		rts->cache_ofs = 0;

		/* Succeeded: allocated in the graduate region. */
		return rts;
	}

	/* Falls back to the tenure region when the graduate arena is full. */
	rts = rt_gc_alloc_string_tenure(env, data, len, hash);
	if (rts == NULL)
		return NULL;

	/* Succeeded: allocated in the tenure region. */
	return rts;
}

/* Allocates a large string in the tenure region. */
static struct rt_string *
rt_gc_alloc_string_tenure(
	struct rt_env *env,
	const char *data,
	size_t len,
	uint32_t hash)
{
	struct rt_string *rts;
	char *s;
	char *saved;
	int retry;

	saved = NULL;

	/* Rejects a string length that overflows or exceeds the tenure region. */
	if (len > SIZE_MAX - sizeof(struct rt_string)) {
		rt_out_of_memory(env);
		return NULL;
	}

	if (sizeof(struct rt_string) + len >= env->vm->config.gc_tenure_size) {
		rt_out_of_memory(env);
		return NULL;
	}

	/* Attempts allocation in the tenure region, collecting if needed. */
	for (retry = 0; retry <= 2; retry++) {
		HEAP_LOCK(env);

		rts = rt_gc_tenure_alloc(env, sizeof(struct rt_string) + len);
		if (rts == NULL) {
			HEAP_UNLOCK(env);

			/*
			 * "data" may point into the heap we are about
			 * to collect or compact, so save it before
			 * doing so.
			 */
			if (retry <= 1 && saved == NULL) {
				saved = noct_malloc(len);
				if (saved == NULL) {
					rt_out_of_memory(env);
					return NULL;
				}

				memcpy(saved, data, len);
				data = saved;
			}

			/*
			 * Retry -- but never by running another
			 * collection from inside one. The young GC's
			 * promote path lands here when the tenure
			 * region is full, and an old GC or a
			 * compaction started at that point clears the
			 * is_marked/forward bookkeeping the young
			 * collection is standing on: objects lose
			 * their marks mid-copy, get evacuated twice,
			 * and the diverged copies leave slots
			 * pointing at memory the young GC then
			 * wipes. When nested, fail the allocation
			 * instead; the caller demotes the promotion
			 * to a graduate copy.
			 */
			if (env->vm->gc_in_progress_counter > 0) {
				noct_free(saved);
				return NULL;
			}

			/* Reclaims old objects or compacts before retrying. */
			if (retry == 0) {
				rt_gc_old_gc(env);
				continue;
			} else if (retry == 1) {
				rt_gc_compact_gc(env);
				continue;
			} else {
				noct_free(saved);
				rt_out_of_memory(env);
				return NULL;
			}
		}

		/* Copies the string payload into the inline buffer. */
		s = (char *)rts + sizeof(struct rt_string);
		memcpy(s, data, len);
		noct_free(saved);
		saved = NULL;

		/* Initializes the GC header and links it into the tenure list. */
		memset(&rts->head, 0, sizeof(struct rt_gc_object));
		rts->head.type = RT_GC_TYPE_STRING;
		rts->head.region = RT_GC_REGION_TENURE;
		rts->head.size = sizeof(struct rt_string) + len;
		INSERT_TO_LIST(&rts->head, env->vm->gc.tenure_list, prev, next);

		HEAP_UNLOCK(env);

		/* Initializes the string metadata fields. */
		rts->data = s;
		rts->len = len;
		rts->hash = hash;
		rts->cache_index = 0;
		rts->cache_ofs = 0;

		/* Succeeded: allocated in the tenure region. */
		return rts;
	}

	/* Reports allocation failure after all collection retries. */
	rt_out_of_memory(env);
	return NULL;
}

/* Allocates an array object in the graduate region. */
static struct rt_array *
rt_gc_alloc_array_graduate(
	struct rt_env *env,
	size_t size)
{
	struct rt_array *arr;
	struct rt_value *table;

	assert(env != NULL);

	/*
	 * An empty container still needs a backing block; use the
	 * minimum allocation size rather than rejecting size 0.
	 */
	if (size < 2)
		size = 2;

	/* Rejects an element count that overflows the backing table size. */
	if (size >= SIZE_MAX / sizeof(struct rt_value)) {
		rt_out_of_memory(env);
		return NULL;
	}

	if (size > (SIZE_MAX - sizeof(struct rt_array)) / sizeof(struct rt_value)) {
		rt_out_of_memory(env);
		return NULL;
	}

	/*
	 * This function is only called from the young GC, and thus,
	 * we don't use young GC for a retry here.
	 */

	/* Attempts allocation in the graduate arena first. */
	arr = graduate_alloc(env, sizeof(struct rt_array) + size * sizeof(struct rt_value));
	if (arr != NULL) {
		table = (struct rt_value *)((char *)arr + sizeof(struct rt_array));

		/* Initializes the GC header and links it into the new graduate list. */
		memset(&arr->head, 0, sizeof(struct rt_gc_object));
		arr->head.type = RT_GC_TYPE_ARRAY;
		arr->head.region = RT_GC_REGION_GRADUATE;
		arr->head.size = sizeof(struct rt_array) + size * sizeof(struct rt_value);
		INSERT_TO_LIST(&arr->head, env->vm->gc.graduate_new_list, prev, next);

		/* Initializes the array metadata fields. */
		arr->alloc_size = size;
		arr->size = 0;
		arr->table = table;
		arr->newer = NULL;
#if defined(NOCT_USE_MULTITHREAD)
		arr->shared = 0;
		arr->write_lock = 0;
		arr->seqlock = 0;
		arr->creator = env;
#endif

		/* Succeeded: allocated in the graduate region. */
		return arr;
	}

	/* Falls back to the tenure region when the graduate arena is full. */
	arr = rt_gc_alloc_array_tenure(env, size);
	if (arr == NULL)
		return NULL;

	/* Succeeded: allocated in the tenure region. */
	return arr;
}

/* Allocates a large array in the tenure region. */
static struct rt_array *
rt_gc_alloc_array_tenure(
	struct rt_env *env,
	size_t size)
{
	struct rt_array *arr;
	struct rt_value *table;
	int retry;

	assert(env != NULL);

	/*
	 * An empty container still needs a backing block; use the
	 * minimum allocation size rather than rejecting size 0.
	 */
	if (size < 2)
		size = 2;

	/* Rejects an element count that overflows the backing table size. */
	if (size >= SIZE_MAX / sizeof(struct rt_value)) {
		rt_out_of_memory(env);
		return NULL;
	}

	if (size > (SIZE_MAX - sizeof(struct rt_array)) / sizeof(struct rt_value)) {
		rt_out_of_memory(env);
		return NULL;
	}

	/* Attempts allocation in the tenure region, collecting if needed. */
	for (retry = 0; retry <= 2; retry++) {
		HEAP_LOCK(env);

		arr = rt_gc_tenure_alloc(env, sizeof(struct rt_array) + size * sizeof(struct rt_value));
		if (arr == NULL) {
			HEAP_UNLOCK(env);

			/*
			 * Retry -- but never by nesting a collection
			 * inside one (see rt_gc_alloc_string_tenure):
			 * when a GC is already running, fail so the
			 * caller can demote the promotion instead.
			 */
			if (env->vm->gc_in_progress_counter > 0)
				return NULL;

			/* Reclaims old objects or compacts before retrying. */
			if (retry == 0) {
				rt_gc_old_gc(env);
				continue;
			} else if (retry == 1) {
				rt_gc_compact_gc(env);
				continue;
			} else {
				rt_out_of_memory(env);
				return NULL;
			}
		}

		/* Clears the reused tenure table before linking the array. */
		table = (struct rt_value *)((char *)arr + sizeof(struct rt_array));
		memset(table, 0, size * sizeof(struct rt_value));

		/* Initializes the GC header and links it into the tenure list. */
		memset(&arr->head, 0, sizeof(struct rt_gc_object));
		arr->head.type = RT_GC_TYPE_ARRAY;
		arr->head.region = RT_GC_REGION_TENURE;
		arr->head.size = sizeof(struct rt_array) + size * sizeof(struct rt_value);
		INSERT_TO_LIST(&arr->head, env->vm->gc.tenure_list, prev, next);

		HEAP_UNLOCK(env);

		/* Initializes the array metadata fields. */
		arr->alloc_size = size;
		arr->size = 0;
		arr->table = table;
		arr->newer = NULL;
#if defined(NOCT_USE_MULTITHREAD)
		arr->shared = 0;
		arr->write_lock = 0;
		arr->seqlock = 0;
		arr->creator = env;
#endif

		/* Succeeded: allocated in the tenure region. */
		return arr;
	}

	/* Reports allocation failure after all collection retries. */
	rt_out_of_memory(env);
	return NULL;
}

/* Allocates a dictionary object in the graduate region. */
static struct rt_dict *
rt_gc_alloc_dict_graduate(
	struct rt_env *env,
	size_t size)
{
	struct rt_dict *dict;
	struct rt_value *key_table;
	struct rt_value *value_table;

	assert(env != NULL);

	/*
	 * An empty container still needs a backing block, use the
	 * minimum allocation size rather than rejecting size 0.
	 */
	if (size < 2)
		size = 2;

	/* Rejects a slot count that overflows the key and value tables. */
	if (size >= SIZE_MAX / 2 / sizeof(struct rt_value)) {
		rt_out_of_memory(env);
		return NULL;
	}

	if (size > (SIZE_MAX - sizeof(struct rt_dict)) / 2 / sizeof(struct rt_value)) {
		rt_out_of_memory(env);
		return NULL;
	}

	/*
	 * This function is only called from the young GC,
	 * and thus, we don't use young GC for a retry here.
	 */

	/* Attempts allocation in the graduate arena first. */
	dict = graduate_alloc(env, sizeof(struct rt_dict) + 2 * size * sizeof(struct rt_value));
	if (dict != NULL) {
		key_table = (struct rt_value *)((char *)dict + sizeof(struct rt_dict));
		value_table = (struct rt_value *)((char *)dict + sizeof(struct rt_dict) + size * sizeof(struct rt_value));

		/* Initializes the GC header and links it into the new graduate list. */
		memset(&dict->head, 0, sizeof(struct rt_gc_object));
		dict->head.type = RT_GC_TYPE_DICT;
		dict->head.region = RT_GC_REGION_GRADUATE;
		dict->head.size = sizeof(struct rt_dict) + 2 * size * sizeof(struct rt_value);
		INSERT_TO_LIST(&dict->head, env->vm->gc.graduate_new_list, prev, next);

		/* Initializes the dictionary metadata fields. */
		dict->alloc_size = size;
		dict->size = 0;
		dict->key = key_table;
		dict->value = value_table;
		dict->newer = NULL;
		dict->native_pointer = NULL;
		dict->native_finalizer = NULL;
		dict->is_frozen = false;
#if defined(NOCT_USE_MULTITHREAD)
		dict->shared = 0;
		dict->write_lock = 0;
		dict->seqlock = 0;
		dict->creator = env;
#endif

		/* Succeeded: allocated in the graduate region. */
		return dict;
	}

	/* Falls back to the tenure region when the graduate arena is full. */
	dict = rt_gc_alloc_dict_tenure(env, size);
	if (dict == NULL)
		return NULL;

	/* Succeeded: allocated in the tenure region. */
	return dict;
}

/* Allocates a dictionary object in the tenure region. */
static struct rt_dict *
rt_gc_alloc_dict_tenure(
	struct rt_env *env,
	size_t size)
{
	struct rt_dict *dict;
	struct rt_value *key_table;
	struct rt_value *value_table;
	int retry;

	assert(env != NULL);

	/*
	 * An empty container still needs a backing block, use the
	 * minimum allocation size rather than rejecting size 0.
	 */
	if (size < 2)
		size = 2;

	/* Rejects a slot count that overflows the key and value tables. */
	if (size >= SIZE_MAX / 2 / sizeof(struct rt_value)) {
		rt_out_of_memory(env);
		return NULL;
	}

	if (size > (SIZE_MAX - sizeof(struct rt_dict)) / 2 / sizeof(struct rt_value)) {
		rt_out_of_memory(env);
		return NULL;
	}

	/* Attempts allocation in the tenure region, collecting if needed. */
	for (retry = 0; retry <= 2; retry++) {
		HEAP_LOCK(env);

		dict = rt_gc_tenure_alloc(env, sizeof(struct rt_dict) + 2 * size * sizeof(struct rt_value));
		if (dict == NULL) {
			HEAP_UNLOCK(env);

			/*
			 * Retry -- but never by nesting a collection
			 * inside one (see rt_gc_alloc_string_tenure):
			 * when a GC is already running, fail so the
			 * caller can demote the promotion instead.
			 */
			if (env->vm->gc_in_progress_counter > 0)
				return NULL;

			/* Reclaims old objects or compacts before retrying. */
			if (retry == 0) {
				rt_gc_old_gc(env);
				continue;
			} else if (retry == 1) {
				rt_gc_compact_gc(env);
				continue;
			} else {
				rt_out_of_memory(env);
				return NULL;
			}
		}

		/* Clears the reused tenure tables before linking the dictionary. */
		key_table = (struct rt_value *)((char *)dict + sizeof(struct rt_dict));
		value_table = (struct rt_value *)((char *)dict + sizeof(struct rt_dict) + size * sizeof(struct rt_value));
		memset(key_table, 0, 2 * size * sizeof(struct rt_value));

		/* Initializes the GC header and links it into the tenure list. */
		memset(&dict->head, 0, sizeof(struct rt_gc_object));
		dict->head.type = RT_GC_TYPE_DICT;
		dict->head.region = RT_GC_REGION_TENURE;
		dict->head.size = sizeof(struct rt_dict) + 2 * size * sizeof(struct rt_value);
		INSERT_TO_LIST(&dict->head, env->vm->gc.tenure_list, prev, next);

		HEAP_UNLOCK(env);

		/* Initializes the dictionary metadata fields. */
		dict->alloc_size = size;
		dict->size = 0;
		dict->key = key_table;
		dict->value = value_table;
		dict->newer = NULL;
		dict->native_pointer = NULL;
		dict->native_finalizer = NULL;
		dict->is_frozen = false;
#if defined(NOCT_USE_MULTITHREAD)
		dict->shared = 0;
		dict->write_lock = 0;
		dict->seqlock = 0;
		dict->creator = env;
#endif

		/* Succeeded: allocated in the tenure region. */
		return dict;
	}

	/* Reports allocation failure after all collection retries. */
	rt_out_of_memory(env);
	return NULL;
}

/* Allocates a packed object in the graduate region. */
static struct rt_packed *
rt_gc_alloc_packed_graduate(
	struct rt_env *env,
	int type,
	size_t size,
	size_t elem_size,
	void *preallocated,
	void *native_pointer,
	void (*native_finalizer)(void *native_pointer))
{
	struct rt_packed *packed;
	void *p;

	assert(env != NULL);
	assert(elem_size > 0);
	assert((native_pointer == NULL) == (native_finalizer == NULL));

	/* Omits inline payload storage when using a preallocated buffer. */
	if (preallocated != NULL)
		size = 0;

	/*
	 * This function is only called from the young GC,
	 * and thus, we don't use young GC for a retry here.
	 */

	/* Attempts allocation in the graduate arena first. */
	packed = graduate_alloc(env, sizeof(struct rt_packed) + size);
	if (packed != NULL) {
		if (preallocated == NULL) {
			p = (char *)packed + sizeof(struct rt_packed);
		} else {
			p = preallocated;
		}

		/* Initializes the GC header and links it into the new graduate list. */
		memset(&packed->head, 0, sizeof(struct rt_gc_object));
		packed->head.type = RT_GC_TYPE_PACKED;
		packed->head.region = RT_GC_REGION_GRADUATE;
		packed->head.size = sizeof(struct rt_packed) + size;
		INSERT_TO_LIST(&packed->head, env->vm->gc.graduate_new_list, prev, next);

		/* Initializes the packed metadata fields. */
		packed->type = type;
		packed->size = size;
		packed->elem_size = elem_size;
		packed->packed_typed = false;
		packed->packed_buffer = p;
		packed->native_pointer = native_pointer;
		packed->native_finalizer = native_finalizer;

		/* Succeeded: allocated in the graduate region. */
		return packed;
	}

	/* Falls back to the tenure region when the graduate arena is full. */
	packed = rt_gc_alloc_packed_tenure(env,
					   type,
					   size,
					   elem_size,
					   preallocated,
					   native_pointer,
					   native_finalizer);
	if (packed == NULL)
		return NULL;

	/* Succeeded: allocated in the tenure region. */
	return packed;
}

/* Allocates a large packed object in the tenure region. */
static struct rt_packed *
rt_gc_alloc_packed_tenure(
	struct rt_env *env,
	int type,
	size_t size,
	size_t elem_size,
	void *preallocated,
	void *native_pointer,
	void (*native_finalizer)(void *native_pointer))
{
	struct rt_packed *packed;
	void *p;
	int retry;

	assert(env != NULL);
	assert((native_pointer == NULL) == (native_finalizer == NULL));

	/* Omits inline payload storage when using a preallocated buffer. */
	if (preallocated != NULL)
		size = 0;

	/* Attempts allocation in the tenure region, collecting if needed. */
	for (retry = 0; retry <= 2; retry++) {
		HEAP_LOCK(env);

		packed = rt_gc_tenure_alloc(env, sizeof(struct rt_packed) + size);
		if (packed == NULL) {
			HEAP_UNLOCK(env);

			/*
			 * Retry -- but never by nesting a collection
			 * inside one (see rt_gc_alloc_string_tenure):
			 * when a GC is already running, fail so the
			 * caller can demote the promotion instead.
			 */
			if (env->vm->gc_in_progress_counter > 0)
				return NULL;

			/* Reclaims old objects or compacts before retrying. */
			if (retry == 0) {
				rt_gc_old_gc(env);
				continue;
			} else if (retry == 1) {
				rt_gc_compact_gc(env);
				continue;
			} else {
				rt_out_of_memory(env);
				return NULL;
			}
		}

		/* Selects the inline payload buffer or caller-supplied storage. */
		if (preallocated == NULL) {
			p = (char *)packed + sizeof(struct rt_packed);
		} else {
			p = preallocated;
		}

		/* Initializes the GC header and links it into the tenure list. */
		memset(&packed->head, 0, sizeof(struct rt_gc_object));
		packed->head.type = RT_GC_TYPE_PACKED;
		packed->head.region = RT_GC_REGION_TENURE;
		packed->head.size = sizeof(struct rt_packed) + size;
		INSERT_TO_LIST(&packed->head, env->vm->gc.tenure_list, prev, next);

		HEAP_UNLOCK(env);

		/* Initializes the packed metadata fields. */
		packed->type = type;
		packed->size = size;
		packed->elem_size = elem_size;
		packed->packed_typed = false;
		packed->packed_buffer = p;
		packed->native_pointer = native_pointer;
		packed->native_finalizer = native_finalizer;

		/* Succeeded: allocated in the tenure region. */
		return packed;
	}

	/* Reports allocation failure after all collection retries. */
	rt_out_of_memory(env);
	return NULL;
}

/* Executes a young GC across all synchronized threads. */
static void
rt_gc_young_gc(
	struct rt_env *env)
{
	size_t headroom;
	size_t need;

	/* Ensures the tenure region has headroom before starting a young GC. */
	if (env->vm->gc_in_progress_counter == 0) {
		headroom = (size_t)(env->vm->gc.tenure_freelist.end -
				    env->vm->gc.tenure_frontier);
		need = env->vm->config.gc_nursery_size +
		       env->vm->config.gc_graduate_size;
		if (headroom < need) {
			rt_gc_old_gc(env);
			rt_gc_compact_gc(env);
		}
	}

	/* Returns immediately if another thread already ran this collection. */
	if (!om_enter_gc(env, RT_GC_LEVEL_0))
		return;

	rt_gc_young_gc_body(env);

	om_leave_gc(env);
}

/* Executes the young generation mark-and-evacuate pass. */
static void
rt_gc_young_gc_body(
	struct rt_env *env)
{
	struct rt_gc_object *obj;
	struct rt_gc_object *next;
	struct rt_gc_object *o;
	struct rt_frame *frame;
	struct gc_finalize_entry *finalize_table;
	struct rt_env *e;
	struct rt_array *arr;
	struct rt_dict *dict;
	struct rt_packed *packed;
	uint32_t i;
	int sp;
	uint32_t finalize_size;
	uint32_t finalize_count;
	bool has_cross_gen_ref;
	bool has_newer;

	env->vm->gc.graduate_new_list = NULL;

	finalize_table = NULL;
	finalize_size = 0;
	finalize_count = 0;

	/*
	 * Clear marks.
	 */

	/* Clears marks on nursery objects and counts potential finalizers. */
	obj = env->vm->gc.nursery_list;
	while (obj != NULL) {
		obj->is_marked = false;
		obj->forward = NULL;
		if (obj->type == RT_GC_TYPE_DICT) {
			if (((struct rt_dict *)obj)->native_finalizer != NULL)
				finalize_size++;
		} else if (obj->type == RT_GC_TYPE_PACKED) {
			if (((struct rt_packed *)obj)->native_finalizer != NULL)
				finalize_size++;
		}

		obj = obj->next;
	}

	/* Clears marks on graduate (from-space) objects. */
	obj = env->vm->gc.graduate_list;
	while (obj != NULL) {
		obj->is_marked = false;
		obj->forward = NULL;
		obj = obj->next;
	}

	/* Clears marks on tenure objects. */
	obj = env->vm->gc.tenure_list;
	while (obj != NULL) {
		obj->is_marked = false;
		obj->forward = NULL;
		obj = obj->next;
	}

	/* Clears marks on any evacuees from an aborted previous collection. */
	obj = env->vm->gc.graduate_new_list;
	while (obj != NULL) {
		obj->is_marked = false;
		obj->forward = NULL;
		obj = obj->next;
	}

	/*
	 * Mark and Copy objects.
	 *  - Recursively visit root objects.
	 *  - Copy nursery objects to the graduate region.
	 *  - Promote graduate objects that satisfy the criteria to the tenure region.
	 */

	/* Scans all active global variable slots. */
	for (i = 0; i < (uint32_t)env->vm->global_alloc_size; i++) {
		if (env->vm->global[i].name == NULL ||
		    env->vm->global[i].is_removed)
			continue;

		if (IS_REF_VAL(&env->vm->global[i].val)) {
			if (!rt_gc_copy_young_object(env, &env->vm->global[i].val.val.obj))
				return;
		}
	}

	/* Scans all call frames across every thread environment. */
	for (e = env->vm->env_list; e != NULL; e = e->next) {
		for (sp = (int)e->cur_frame_index; sp >= 0; sp--) {
			frame = &e->frame_alloc[sp];

			/* Scans all temporary variable slots in the frame. */
			for (i = 0; i < frame->tmpvar_size; i++) {
				if (IS_REF_VAL(&frame->tmpvar[i])) {
					if (!rt_gc_copy_young_object(env, &frame->tmpvar[i].val.obj))
						return;
				}
			}

			/* Scans all pinned C local variables in the frame. */
			for (i = 0; i < frame->pinned_count; i++) {
				if (IS_REF_VAL(frame->pinned[i])) {
					if (!rt_gc_copy_young_object(env, &frame->pinned[i]->val.obj))
						return;
				}
			}
		}
	}

	/* Scans all pinned C global variables. */
	for (i = 0; i < env->vm->pinned_count; i++) {
		if (IS_REF_VAL(env->vm->pinned[i])) {
			if (!rt_gc_copy_young_object(env, &env->vm->pinned[i]->val.obj))
				return;
		}
	}

	/* Scans all objects in the remember set. */
	obj = env->vm->gc.remember_set;
	while (obj != NULL) {
		/*
		 * Save the next link first: the copy call below may
		 * replace "o" with the newest structural generation,
		 * whose rem_next is not a valid list link.
		 */
		next = obj->rem_next;
		o = obj;
		if (!rt_gc_copy_young_object(env, &o))
			return;

		obj = next;
	}

	/*
	 * For each remember set object, update the addresses of the
	 * inner elements using the forwarding pointer technique.
	 *
	 * An object that has a newer structural generation is
	 * skipped: its own slots are stale (the live data is in the
	 * newest generation), so they must not be dereferenced.
	 */
	obj = env->vm->gc.remember_set;
	while (obj != NULL) {
		if (obj->type == RT_GC_TYPE_ARRAY) {
			arr = (struct rt_array *)obj;
			if (arr->newer != NULL) {
				obj = obj->rem_next;
				continue;
			}

			for (i = 0; i < arr->size; i++) {
				if (IS_REF_VAL(&arr->table[i]) &&
				    IS_YOUNG_OBJ(arr->table[i].val.obj) &&
				    arr->table[i].val.obj->forward != NULL) {
					arr->table[i].val.obj = arr->table[i].val.obj->forward;
				}
			}
		} else {
			dict = (struct rt_dict *)obj;
			if (dict->newer != NULL) {
				obj = obj->rem_next;
				continue;
			}

			for (i = 0; i < dict->alloc_size; i++) {
				if (dict->key[i].type != NOCT_VALUE_STRING)
					continue;

				if (IS_YOUNG_OBJ(dict->key[i].val.obj) &&
				    dict->key[i].val.obj->forward != NULL) {
					dict->key[i].val.obj = dict->key[i].val.obj->forward;
				}

				if (IS_REF_VAL(&dict->value[i]) &&
				    IS_YOUNG_OBJ(dict->value[i].val.obj) &&
				    dict->value[i].val.obj->forward != NULL) {
					dict->value[i].val.obj = dict->value[i].val.obj->forward;
				}
			}
		}

		obj = obj->rem_next;
	}

	/*
	 * Prunes remember-set entries that no longer hold cross-generation
	 * references or have been superseded by a newer generation.
	 */
	obj = env->vm->gc.remember_set;
	while (obj != NULL) {
		/* Saves the next link because UNLINK_FROM_LIST clears rem_next. */
		next = obj->rem_next;

		has_cross_gen_ref = false;
		has_newer = false;
		if (obj->type == RT_GC_TYPE_ARRAY) {
			arr = (struct rt_array *)obj;
			if (arr->newer != NULL) {
				has_newer = true;
			} else {
				for (i = 0; i < arr->size; i++) {
					if (IS_REF_VAL(&arr->table[i]) &&
					    IS_YOUNG_OBJ(arr->table[i].val.obj)) {
						has_cross_gen_ref = true;
						break;
					}
				}
			}
		} else {
			dict = (struct rt_dict *)obj;
			if (dict->newer != NULL) {
				has_newer = true;
			} else {
				for (i = 0; i < dict->alloc_size; i++) {
					if (dict->key[i].type != NOCT_VALUE_STRING)
						continue;

					if (IS_YOUNG_OBJ(dict->key[i].val.obj)) {
						has_cross_gen_ref = true;
						break;
					}

					if (IS_REF_VAL(&dict->value[i]) &&
					    IS_YOUNG_OBJ(dict->value[i].val.obj)) {
						has_cross_gen_ref = true;
						break;
					}
				}
			}
		}

		/* Unlinks entries with no remaining young references. */
		if (has_newer || !has_cross_gen_ref) {
			obj->rem_flg = false;
			UNLINK_FROM_LIST(obj, env->vm->gc.remember_set, rem_prev, rem_next);
		}

		obj = next;
	}

	/* Collects finalizers for unreachable nursery objects before unwinding. */
	if (finalize_size > 0) {
		finalize_table = noct_malloc(sizeof(struct gc_finalize_entry) * finalize_size);
		if (finalize_table == NULL)
			return;

		/* Scans nursery objects for unmarked entries with native finalizers. */
		obj = env->vm->gc.nursery_list;
		while (obj != NULL) {
			if (!obj->is_marked &&
			    obj->type == RT_GC_TYPE_DICT &&
			    ((struct rt_dict *)obj)->native_finalizer != NULL) {
				dict = (struct rt_dict *)obj;
				finalize_table[finalize_count].native_pointer = dict->native_pointer;
				finalize_table[finalize_count].native_finalizer = dict->native_finalizer;
				dict->native_pointer = NULL;
				dict->native_finalizer = NULL;
				finalize_count++;
			} else if (!obj->is_marked &&
				   obj->type == RT_GC_TYPE_PACKED &&
				   ((struct rt_packed *)obj)->native_finalizer != NULL) {
				packed = (struct rt_packed *)obj;
				finalize_table[finalize_count].native_pointer = packed->native_pointer;
				finalize_table[finalize_count].native_finalizer = packed->native_finalizer;
				packed->native_pointer = NULL;
				packed->native_finalizer = NULL;
				packed->packed_buffer = NULL;
				packed->elem_size = 0;
				finalize_count++;
			}

			obj = obj->next;
		}
	}

	/* Reclaims the nursery and the old graduate semi-space. */
	arena_unwind(&env->vm->gc.nursery_arena);
	arena_unwind(&env->vm->gc.graduate_arena[env->vm->gc.cur_grad_from]);
	env->vm->gc.nursery_list = NULL;

	/* Flips the graduate from/to semi-spaces. */
	if (env->vm->gc.cur_grad_from == 0) {
		env->vm->gc.cur_grad_from = 1;
		env->vm->gc.cur_grad_to = 0;
	} else {
		env->vm->gc.cur_grad_from = 0;
		env->vm->gc.cur_grad_to = 1;
	}

	env->vm->gc.graduate_list = env->vm->gc.graduate_new_list;
	env->vm->gc.graduate_new_list = NULL;

	/* Runs deferred native finalizers after arena reclamation. */
	for (i = 0; i < finalize_count; i++)
		finalize_table[i].native_finalizer(finalize_table[i].native_pointer);

	noct_free(finalize_table);
}

/* Pushes a slot onto the traversal worklist. */
static bool
rt_gc_work_push(
	struct rt_env *env,
	struct rt_gc_object **slot)
{
	struct rt_gc_info *gc;
	size_t cap;
	struct rt_gc_object ***w;

	gc = &env->vm->gc;

	/* Grows the worklist buffer when it reaches capacity. */
	if (gc->work_top == gc->work_cap) {
		cap = gc->work_cap == 0 ? 1024 : gc->work_cap * 2;
		w = noct_realloc(gc->work, cap * sizeof(*w));
		if (w == NULL) {
			rt_out_of_memory(env);
			return false;
		}

		gc->work = w;
		gc->work_cap = cap;
	}

	gc->work[gc->work_top++] = slot;

	/* Succeeded: the slot is queued for traversal. */
	return true;
}

/* Parks a freshly promoted object for the after-drain scan. */
static bool
rt_gc_promoted_push(
	struct rt_env *env,
	struct rt_gc_object *obj)
{
	struct rt_gc_info *gc;
	size_t cap;
	struct rt_gc_object **p;

	gc = &env->vm->gc;

	/* Grows the promoted list buffer when it reaches capacity. */
	if (gc->promoted_top == gc->promoted_cap) {
		cap = gc->promoted_cap == 0 ? 256 : gc->promoted_cap * 2;
		p = noct_realloc(gc->promoted, cap * sizeof(*p));
		if (p == NULL) {
			rt_out_of_memory(env);
			return false;
		}

		gc->promoted = p;
		gc->promoted_cap = cap;
	}

	gc->promoted[gc->promoted_top++] = obj;

	/* Succeeded: the promoted object is queued for post-order scanning. */
	return true;
}

/* Records cross-generation references from a newly promoted container. */
static void
rt_gc_note_promoted_cross_refs(
	struct rt_env *env,
	struct rt_gc_object *obj)
{
	struct rt_array *arr;
	struct rt_dict *dict;
	uint32_t i;

	/*
	 * A promoted object now lives in the tenure region. If it still
	 * points at young data, the next young collection has to know, so it
	 * goes on the remember set. Runs after the worklist drains, when
	 * every child slot holds its final address.
	 */
	if (obj->type == RT_GC_TYPE_ARRAY) {
		arr = (struct rt_array *)obj;
		if (arr->head.rem_flg)
			return;

		for (i = 0; i < arr->size; i++) {
			if (IS_REF_VAL(&arr->table[i]) &&
			    IS_YOUNG_OBJ(arr->table[i].val.obj)) {
				if (arr->table[i].val.obj->forward != NULL &&
				    arr->table[i].val.obj->forward->region == RT_GC_REGION_TENURE)
					continue;

				arr->head.rem_flg = true;
				INSERT_TO_LIST(&arr->head, env->vm->gc.remember_set, rem_prev, rem_next);
				break;
			}
		}
	} else if (obj->type == RT_GC_TYPE_DICT) {
		dict = (struct rt_dict *)obj;
		if (dict->head.rem_flg)
			return;

		for (i = 0; i < dict->alloc_size; i++) {
			if (dict->key[i].type != NOCT_VALUE_STRING)
				continue;

			if (IS_YOUNG_OBJ(dict->key[i].val.obj)) {
				if (dict->key[i].val.obj->forward != NULL &&
				    dict->key[i].val.obj->forward->region == RT_GC_REGION_TENURE)
					continue;

				dict->head.rem_flg = true;
				INSERT_TO_LIST(&dict->head, env->vm->gc.remember_set, rem_prev, rem_next);
				break;
			}

			if (IS_REF_VAL(&dict->value[i]) &&
			    IS_YOUNG_OBJ(dict->value[i].val.obj)) {
				if (dict->value[i].val.obj->forward != NULL &&
				    dict->value[i].val.obj->forward->region == RT_GC_REGION_TENURE)
					continue;

				dict->head.rem_flg = true;
				INSERT_TO_LIST(&dict->head, env->vm->gc.remember_set, rem_prev, rem_next);
				break;
			}
		}
	}
}

/* Marks and copies the object graph reachable from one root slot. */
static bool
rt_gc_copy_young_object(
	struct rt_env *env,
	struct rt_gc_object **root)
{
	struct rt_gc_info *gc;
	struct rt_gc_object *new_obj;
	struct rt_gc_object **obj;
	struct rt_array *arr;
	struct rt_dict *dict;
	uint32_t i;

	gc = &env->vm->gc;

	/* Seeds the iterative worklist with the root slot. */
	if (!rt_gc_work_push(env, root))
		goto fail;

	/* Drains the worklist, evacuating or promoting each reachable object. */
	while (gc->work_top > 0) {
		obj = gc->work[--gc->work_top];

		/* Follows structural forwarding pointers on arrays and dictionaries. */
		rt_gc_array_dict_follow_newer(env, obj);
		if (*obj == NULL)
			continue;

		/* Rewrites already-evacuated references without re-queuing children. */
		if ((*obj)->is_marked) {
			if (IS_YOUNG_OBJ(*obj) && (*obj)->forward != NULL)
				*obj = (*obj)->forward;

			continue;
		}

		/* Evacuates or promotes young objects to their target generation. */
		new_obj = NULL;
		if ((*obj)->region != RT_GC_REGION_TENURE) {
			if ((*obj)->promotion_count < env->vm->config.gc_promotion_threshold) {
				/* Copies the object to the graduate semi-space. */
				switch ((*obj)->type) {
				case RT_GC_TYPE_STRING:
					new_obj = rt_gc_copy_string_to_graduate(env, (struct rt_string *)*obj);
					break;
				case RT_GC_TYPE_ARRAY:
					new_obj = rt_gc_copy_array_to_graduate(env, (struct rt_array *)*obj);
					break;
				case RT_GC_TYPE_DICT:
					new_obj = rt_gc_copy_dict_to_graduate(env, (struct rt_dict *)*obj);
					break;
				case RT_GC_TYPE_PACKED:
					new_obj = rt_gc_copy_packed_to_graduate(env, (struct rt_packed *)*obj);
					break;
				default:
					assert(NEVER_COME_HERE);
					break;
				}

				if (new_obj == NULL)
					goto fail;

				(*obj)->forward = new_obj;
				new_obj->promotion_count = (*obj)->promotion_count + 1;
			} else {
				/* Promotes long-lived objects to the tenure region. */
				new_obj = rt_gc_promote_object(env, *obj);
				if (new_obj != NULL) {
					if (!rt_gc_promoted_push(env, new_obj))
						goto fail;
				} else {
					/*
					 * The tenure region is full, and collecting it from in
					 * here is what the allocator now refuses to do (a nested
					 * collection wrecks this one's own bookkeeping). Demote to an
					 * ordinary graduate copy, the promotion count is carried
					 * over unchanged, so the next collection simply tries
					 * again.
					 */
					switch ((*obj)->type) {
					case RT_GC_TYPE_STRING:
						new_obj = rt_gc_copy_string_to_graduate(env, (struct rt_string *)*obj);
						break;
					case RT_GC_TYPE_ARRAY:
						new_obj = rt_gc_copy_array_to_graduate(env, (struct rt_array *)*obj);
						break;
					case RT_GC_TYPE_DICT:
						new_obj = rt_gc_copy_dict_to_graduate(env, (struct rt_dict *)*obj);
						break;
					case RT_GC_TYPE_PACKED:
						new_obj = rt_gc_copy_packed_to_graduate(env, (struct rt_packed *)*obj);
						break;
					default:
						assert(NEVER_COME_HERE);
						break;
					}

					if (new_obj == NULL)
						goto fail;

					(*obj)->forward = new_obj;
					new_obj->promotion_count = (*obj)->promotion_count;
				}
			}

			(*obj)->is_marked = true;
			*obj = new_obj;
		}

		/*
		 * Marks the destination or reached tenure object so subsequent
		 * visits in this cycle do not evacuate or descend again.
		 */
		(*obj)->is_marked = true;

		/* Queues inner reference slots for traversal. */
		switch ((*obj)->type) {
		case RT_GC_TYPE_STRING:
		case RT_GC_TYPE_PACKED:
			break;
		case RT_GC_TYPE_ARRAY:
			arr = (struct rt_array *)*obj;
			for (i = 0; i < arr->size; i++) {
				if (IS_REF_VAL(&arr->table[i])) {
					if (!rt_gc_work_push(env, &arr->table[i].val.obj))
						goto fail;
				}
			}
			break;
		case RT_GC_TYPE_DICT:
			dict = (struct rt_dict *)*obj;
			for (i = 0; i < dict->alloc_size; i++) {
				if (dict->key[i].type != NOCT_VALUE_STRING)
					continue;

				if (!rt_gc_work_push(env, &dict->key[i].val.obj))
					goto fail;

				if (IS_REF_VAL(&dict->value[i])) {
					if (!rt_gc_work_push(env, &dict->value[i].val.obj))
						goto fail;
				}
			}
			break;
		default:
			assert(NEVER_COME_HERE);
			break;
		}
	}

	/* Records cross-generation references for all newly promoted containers. */
	for (i = 0; i < gc->promoted_top; i++)
		rt_gc_note_promoted_cross_refs(env, gc->promoted[i]);

	gc->promoted_top = 0;

	/* Succeeded: all reachable young objects from root are evacuated. */
	return true;

fail:
	/* Clears worklists so a failed collection leaves no stale state. */
	gc->work_top = 0;
	gc->promoted_top = 0;
	return false;
}

/* Follows structural forwarding pointers on arrays and dictionaries. */
static void
rt_gc_array_dict_follow_newer(
	struct rt_env *env,
	struct rt_gc_object **obj)
{
	struct rt_array *arr;
	struct rt_dict *dict;

	UNUSED_PARAMETER(env);

	/* Ignores null object slots. */
	if (obj == NULL || *obj == NULL)
		return;

	/* Advances to the latest resized version of an array or dictionary. */
	if ((*obj)->type == RT_GC_TYPE_ARRAY) {
		arr = (struct rt_array *)*obj;
		if (arr->newer == NULL)
			return;

		while (arr->newer != NULL)
			arr = arr->newer;

		*obj = &arr->head;
	} else if ((*obj)->type == RT_GC_TYPE_DICT) {
		dict = (struct rt_dict *)*obj;
		if (dict->newer == NULL)
			return;

		while (dict->newer != NULL)
			dict = dict->newer;

		*obj = &dict->head;
	}
}

/* Promotes a young object into the tenure region. */
static struct rt_gc_object *
rt_gc_promote_object(
	struct rt_env *env,
	struct rt_gc_object *obj)
{
	struct rt_gc_object *ret;

	/* Dispatches promotion by concrete GC object type. */
	switch (obj->type) {
	case RT_GC_TYPE_STRING:
		ret = rt_gc_promote_string(env, obj);
		if (ret == NULL)
			return NULL;
		break;
	case RT_GC_TYPE_ARRAY:
		ret = rt_gc_promote_array(env, obj);
		if (ret == NULL)
			return NULL;
		break;
	case RT_GC_TYPE_DICT:
		ret = rt_gc_promote_dict(env, obj);
		if (ret == NULL)
			return NULL;
		break;
	case RT_GC_TYPE_PACKED:
		ret = rt_gc_promote_packed(env, obj);
		if (ret == NULL)
			return NULL;
		break;
	default:
		assert(NEVER_COME_HERE);
		ret = NULL;
		break;
	}

	/* Succeeded: returns the promoted tenure object. */
	return ret;
}

/* Promotes a string object into the tenure region. */
static struct rt_gc_object *
rt_gc_promote_string(
	struct rt_env *env,
	struct rt_gc_object *obj)
{
	struct rt_string *old_rts;
	struct rt_string *new_rts;

	/* Allocates the promoted string in the tenure region. */
	old_rts = (struct rt_string *)obj;
	new_rts = rt_gc_alloc_string_tenure(env, old_rts->data, old_rts->len, old_rts->hash);
	if (new_rts == NULL)
		return NULL;

	/* Installs the forwarding pointer on the old object. */
	obj->forward = &new_rts->head;

	/* Succeeded: returns the promoted string header. */
	return &new_rts->head;
}

/* Promotes an array object into the tenure region. */
static struct rt_gc_object *
rt_gc_promote_array(
	struct rt_env *env,
	struct rt_gc_object *obj)
{
	struct rt_array *old_arr;
	struct rt_array *new_arr;
	size_t alloc_size;

	/* Computes the capacity to preserve for the promoted array. */
	old_arr = (struct rt_array *)obj;
	alloc_size = old_arr->size;
	if (alloc_size == 0)
		alloc_size = old_arr->alloc_size;

	/* Allocates the promoted array in the tenure region. */
	new_arr = rt_gc_alloc_array_tenure(env, alloc_size);
	if (new_arr == NULL)
		return NULL;

	/* Copies the active elements into the promoted table. */
	new_arr->size = old_arr->size;
	if (new_arr->size > 0)
		memcpy(new_arr->table, old_arr->table, new_arr->size * sizeof(struct rt_value));

	/* Installs the forwarding pointer on the old object. */
	obj->forward = &new_arr->head;

#if defined(NOCT_USE_MULTITHREAD)
	/* Preserves ownership and synchronization state across the move. */
	new_arr->shared = old_arr->shared;
	new_arr->creator = old_arr->creator;
	new_arr->write_lock = old_arr->write_lock;
	new_arr->seqlock = old_arr->seqlock;
#endif

	/* Succeeded: returns the promoted array header. */
	return &new_arr->head;
}

/* Promotes a dictionary object into the tenure region. */
static struct rt_gc_object *
rt_gc_promote_dict(
	struct rt_env *env,
	struct rt_gc_object *obj)
{
	struct rt_dict *old_dict;
	struct rt_dict *new_dict;
	size_t alloc_size;
	uint32_t index;
	uint32_t i;
	uint32_t j;

	/* Allocates the promoted dictionary in the tenure region. */
	old_dict = (struct rt_dict *)obj;
	alloc_size = old_dict->alloc_size;
	new_dict = rt_gc_alloc_dict_tenure(env, alloc_size);
	if (new_dict == NULL)
		return NULL;

	/* Rehashes active entries into the promoted dictionary. */
	for (i = 0; i < old_dict->alloc_size; i++) {
		if (old_dict->key[i].type != NOCT_VALUE_STRING)
			continue;

		index = rt_string_hash(old_dict->key[i].val.str->data) & ((uint32_t)new_dict->alloc_size - 1);
		for (j = index;
		     j != ((index - 1 + (uint32_t)new_dict->alloc_size) & (new_dict->alloc_size - 1));
		     j = (j + 1) & ((uint32_t)new_dict->alloc_size - 1)) {
			if (new_dict->key[j].type != NOCT_VALUE_STRING) {
				new_dict->key[j] = old_dict->key[i];
				new_dict->value[j] = old_dict->value[i];
				rt_gc_dict_write_barrier(env, new_dict, &new_dict->key[j]);
				rt_gc_dict_write_barrier(env, new_dict, &new_dict->value[j]);
				break;
			}
		}
	}

	new_dict->size = old_dict->size;

	/* Transfers native ownership and installs the forwarding pointer. */
	obj->forward = &new_dict->head;
	new_dict->native_pointer = old_dict->native_pointer;
	new_dict->native_finalizer = old_dict->native_finalizer;
	old_dict->native_pointer = NULL;
	old_dict->native_finalizer = NULL;
	new_dict->is_frozen = old_dict->is_frozen;

#if defined(NOCT_USE_MULTITHREAD)
	/* Preserves ownership and synchronization state across the move. */
	new_dict->shared = old_dict->shared;
	new_dict->creator = old_dict->creator;
	new_dict->write_lock = old_dict->write_lock;
	new_dict->seqlock = old_dict->seqlock;
#endif

	/* Succeeded: returns the promoted dictionary header. */
	return &new_dict->head;
}

/* Promotes a packed object into the tenure region. */
static struct rt_gc_object *
rt_gc_promote_packed(
	struct rt_env *env,
	struct rt_gc_object *obj)
{
	struct rt_packed *old_packed;
	struct rt_packed *new_packed;

	/* Allocates the promoted packed object in the tenure region. */
	old_packed = (struct rt_packed *)obj;
	new_packed = rt_gc_alloc_packed_tenure(env,
					       old_packed->type,
					       old_packed->size,
					       old_packed->elem_size,
					       (old_packed->size == 0) ? old_packed->packed_buffer : NULL,
					       old_packed->native_pointer,
					       old_packed->native_finalizer);
	if (new_packed == NULL)
		return NULL;

	/* Copies inline packed storage and transfers native ownership. */
	if (old_packed->size != 0)
		memcpy(new_packed->packed_buffer, old_packed->packed_buffer, old_packed->size);

	new_packed->packed_typed = old_packed->packed_typed;
	old_packed->native_pointer = NULL;
	old_packed->native_finalizer = NULL;

	/* Installs the forwarding pointer on the old object. */
	obj->forward = &new_packed->head;

	/* Succeeded: returns the promoted packed header. */
	return &new_packed->head;
}

/* Copies a string object to the graduate region. */
static struct rt_gc_object *
rt_gc_copy_string_to_graduate(
	struct rt_env *env,
	struct rt_string *old_obj)
{
	struct rt_string *new_obj;

	/*
	 * Strings larger than noct_conf_gc_lop_threshold must not be
	 * in the nursery or graduate regions.
	 */
	assert(old_obj->len < env->vm->config.gc_lop_threshold);

	/* Allocates the copy in the graduate region. */
	new_obj = rt_gc_alloc_string_graduate(env, old_obj->data, old_obj->len, old_obj->hash);
	if (new_obj == NULL)
		return NULL;

	/* Succeeded: returns the copied string header. */
	return &new_obj->head;
}

/* Copies an array object to the graduate region. */
static struct rt_gc_object *
rt_gc_copy_array_to_graduate(
	struct rt_env *env,
	struct rt_array *old_obj)
{
	struct rt_array *new_obj;
	uint32_t i;
	size_t size;

	assert(env != NULL);
	assert(old_obj != NULL);
	assert(old_obj->alloc_size > 0);

	size = old_obj->size;
	if (size == 0)
		size = old_obj->alloc_size;

	/*
	 * Arrays larger than this size must not be in the nursery or
	 * graduate regions.
	 */
	assert(size * sizeof(struct rt_value *) < env->vm->config.gc_lop_threshold);

	/* Allocates the copy in the graduate region, or tenure if full. */
	new_obj = rt_gc_alloc_array_graduate(env, size);
	if (new_obj == NULL)
		return NULL;

	/* Copies the active elements into the evacuated array. */
	new_obj->size = old_obj->size;
	memcpy(new_obj->table, old_obj->table, old_obj->size * sizeof(struct rt_value));

	/* Records cross-generation references if fallback placed it in tenure. */
	if (new_obj->head.region == RT_GC_REGION_TENURE) {
		for (i = 0; i < new_obj->size; i++) {
			if (IS_REF_VAL(&new_obj->table[i]) &&
			    IS_YOUNG_OBJ(new_obj->table[i].val.obj)) {
				new_obj->head.rem_flg = true;
				INSERT_TO_LIST(&new_obj->head, env->vm->gc.remember_set, rem_prev, rem_next);
				break;
			}
		}
	}

#if defined(NOCT_USE_MULTITHREAD)
	/* Preserves ownership and synchronization state across the move. */
	new_obj->shared = old_obj->shared;
	new_obj->creator = old_obj->creator;
	new_obj->write_lock = old_obj->write_lock;
	new_obj->seqlock = old_obj->seqlock;
#endif

	/* Succeeded: returns the copied array header. */
	return &new_obj->head;
}

/* Copies a dictionary object to the graduate region. */
static struct rt_gc_object *
rt_gc_copy_dict_to_graduate(
	struct rt_env *env,
	struct rt_dict *old_obj)
{
	struct rt_dict *new_obj;
	uint32_t i;
	size_t size;

	assert(env != NULL);
	assert(old_obj != NULL);
	assert(old_obj->alloc_size > 0);

	size = old_obj->alloc_size;

	/*
	 * Dictionaries larger than this value must not be in the
	 * nursery or graduate regions.
	 */
	assert(size * sizeof(struct rt_value *) * 2 < env->vm->config.gc_lop_threshold);

	/* Allocates the copy in the graduate region, or tenure if full. */
	new_obj = rt_gc_alloc_dict_graduate(env, size);
	if (new_obj == NULL)
		return NULL;

	/* Copies the key and value tables into the evacuated dictionary. */
	new_obj->size = old_obj->size;
	memcpy(new_obj->key, old_obj->key, old_obj->alloc_size * sizeof(struct rt_value));
	memcpy(new_obj->value, old_obj->value, old_obj->alloc_size * sizeof(struct rt_value));

	/*
	 * Checks for cross-generation references if fallback placed it in
	 * tenure, scanning every open-addressed slot and skipping empty ones.
	 */
	if (new_obj->head.region == RT_GC_REGION_TENURE) {
		for (i = 0; i < (uint32_t)new_obj->alloc_size; i++) {
			if (new_obj->key[i].type != NOCT_VALUE_STRING)
				continue;

			if (IS_YOUNG_OBJ(new_obj->key[i].val.obj)) {
				new_obj->head.rem_flg = true;
				INSERT_TO_LIST(&new_obj->head, env->vm->gc.remember_set, rem_prev, rem_next);
				break;
			}

			if (IS_REF_VAL(&new_obj->value[i]) &&
			    IS_YOUNG_OBJ(new_obj->value[i].val.obj)) {
				new_obj->head.rem_flg = true;
				INSERT_TO_LIST(&new_obj->head, env->vm->gc.remember_set, rem_prev, rem_next);
				break;
			}
		}
	}

	/* Transfers native ownership and frozen state. */
	new_obj->native_pointer = old_obj->native_pointer;
	new_obj->native_finalizer = old_obj->native_finalizer;
	old_obj->native_pointer = NULL;
	old_obj->native_finalizer = NULL;
	new_obj->is_frozen = old_obj->is_frozen;

#if defined(NOCT_USE_MULTITHREAD)
	/* Preserves ownership and synchronization state across the move. */
	new_obj->shared = old_obj->shared;
	new_obj->creator = old_obj->creator;
	new_obj->write_lock = old_obj->write_lock;
	new_obj->seqlock = old_obj->seqlock;
#endif

	/* Succeeded: returns the copied dictionary header. */
	return &new_obj->head;
}

/* Copies a packed object to the graduate region. */
static struct rt_gc_object *
rt_gc_copy_packed_to_graduate(
	struct rt_env *env,
	struct rt_packed *old_obj)
{
	struct rt_packed *new_obj;

	/*
	 * Packed larger than noct_conf_gc_lop_threshold must not be
	 * in the nursery or graduate regions.
	 */
	assert(old_obj->size < env->vm->config.gc_lop_threshold);

	/* Allocates the copy in the graduate region. */
	new_obj = rt_gc_alloc_packed_graduate(env,
					      old_obj->type,
					      old_obj->size,
					      old_obj->elem_size,
					      (old_obj->size == 0) ? old_obj->packed_buffer : NULL,
					      old_obj->native_pointer,
					      old_obj->native_finalizer);
	if (new_obj == NULL)
		return NULL;

	/* Copies inline packed storage and transfers native ownership. */
	if (old_obj->size != 0)
		memcpy(new_obj->packed_buffer, old_obj->packed_buffer, old_obj->size);

	new_obj->packed_typed = old_obj->packed_typed;
	old_obj->native_pointer = NULL;
	old_obj->native_finalizer = NULL;

	/* Succeeded: returns the copied packed header. */
	return &new_obj->head;
}

/* Executes an old GC across all synchronized threads. */
static void
rt_gc_old_gc(
	struct rt_env *env)
{
	/* Returns immediately if another thread already ran this collection. */
	if (!om_enter_gc(env, RT_GC_LEVEL_1))
		return;

	rt_gc_old_gc_body(env);

	om_leave_gc(env);
}

/* Executes the old generation mark-and-sweep pass. */
static void
rt_gc_old_gc_body(
	struct rt_env *env)
{
	struct rt_gc_object *obj;
	struct rt_gc_object *next_obj;
	struct rt_frame *frame;
	struct rt_env *e;
	uint32_t i;
	int sp;

	/*
	 * Clear marks.
	 */

	/* Clears marks on nursery objects. */
	obj = env->vm->gc.nursery_list;
	while (obj != NULL) {
		obj->is_marked = false;
		obj = obj->next;
	}

	/* Clears marks on graduate objects. */
	obj = env->vm->gc.graduate_list;
	while (obj != NULL) {
		obj->is_marked = false;
		obj = obj->next;
	}

	/* Clears marks on tenure objects. */
	obj = env->vm->gc.tenure_list;
	while (obj != NULL) {
		obj->is_marked = false;
		obj = obj->next;
	}

	/*
	 * Mark.
	 */

	/* Marks all objects reachable from global variables. */
	for (i = 0; i < (uint32_t)env->vm->global_alloc_size; i++) {
		if (env->vm->global[i].name == NULL ||
		    env->vm->global[i].is_removed)
			continue;

		if (IS_REF_VAL(&env->vm->global[i].val)) {
			if (!rt_gc_mark_old_object(env, &env->vm->global[i].val.val.obj))
				return;
		}
	}

	/* Marks all objects reachable from call frames across all threads. */
	for (e = env->vm->env_list; e != NULL; e = e->next) {
		for (sp = e->cur_frame_index; sp >= 0; sp--) {
			frame = &e->frame_alloc[sp];

			/* Scans all temporary variable slots in the frame. */
			for (i = 0; i < frame->tmpvar_size; i++) {
				if (IS_REF_VAL(&frame->tmpvar[i])) {
					if (!rt_gc_mark_old_object(env, &frame->tmpvar[i].val.obj))
						return;
				}
			}

			/* Scans all pinned C local variables in the frame. */
			for (i = 0; i < frame->pinned_count; i++) {
				if (IS_REF_VAL(frame->pinned[i])) {
					if (!rt_gc_mark_old_object(env, &frame->pinned[i]->val.obj))
						return;
				}
			}
		}
	}

	/* Marks all objects reachable from pinned C global variables. */
	for (i = 0; i < env->vm->pinned_count; i++) {
		if (IS_REF_VAL(env->vm->pinned[i])) {
			if (!rt_gc_mark_old_object(env, &env->vm->pinned[i]->val.obj))
				return;
		}
	}

	/*
	 * Sweep.
	 *
	 * Reached only when the mark completed: an aborted mark (the
	 * worklist could not grow) returns above instead, because
	 * sweeping an incompletely marked heap frees live objects.
	 * Skipping a whole old-GC cycle merely delays reclamation.
	 */

	/* Frees all unmarked objects in the tenure list. */
	obj = env->vm->gc.tenure_list;
	while (obj != NULL) {
		next_obj = obj->next;

		if (!obj->is_marked)
			rt_gc_free_old_object(env, obj);

		obj = next_obj;
	}
}

/* Marks the object graph reachable from one root slot for the old GC. */
static bool
rt_gc_mark_old_object(
	struct rt_env *env,
	struct rt_gc_object **obj)
{
	struct rt_gc_info *gc;
	struct rt_array *arr;
	struct rt_dict *dict;
	uint32_t i;

	gc = &env->vm->gc;

	/* Seeds the iterative worklist with the root slot. */
	if (!rt_gc_work_push(env, obj))
		goto fail;

	/* Drains the worklist, marking each reachable object once. */
	while (gc->work_top > 0) {
		obj = gc->work[--gc->work_top];

		/* Follows structural forwarding pointers on arrays and dictionaries. */
		rt_gc_array_dict_follow_newer(env, obj);
		if (*obj == NULL)
			continue;

		if ((*obj)->is_marked)
			continue;

		(*obj)->is_marked = true;

		/* Queues inner reference slots for traversal. */
		if ((*obj)->type == RT_GC_TYPE_ARRAY) {
			arr = (struct rt_array *)*obj;
			for (i = 0; i < arr->size; i++) {
				if (IS_REF_VAL(&arr->table[i])) {
					if (!rt_gc_work_push(env, &arr->table[i].val.obj))
						goto fail;
				}
			}
		} else if ((*obj)->type == RT_GC_TYPE_DICT) {
			dict = (struct rt_dict *)*obj;
			for (i = 0; i < dict->alloc_size; i++) {
				if (dict->key[i].type != NOCT_VALUE_STRING)
					continue;

				if (!rt_gc_work_push(env, &dict->key[i].val.obj))
					goto fail;

				if (IS_REF_VAL(&dict->value[i])) {
					if (!rt_gc_work_push(env, &dict->value[i].val.obj))
						goto fail;
				}
			}
		}
	}

	/* Succeeded: all reachable objects from the root slot are marked. */
	return true;

fail:
	/* Clears the worklist so an aborted mark never leaves stale entries. */
	gc->work_top = 0;
	return false;
}

/* Finalizes a native owner, detaching it before invoking foreign code. */
static void
rt_gc_finalize_object(
	struct rt_gc_object *obj)
{
	void *native_pointer;
	void (*native_finalizer)(void *native_pointer);
	struct rt_dict *dict;
	struct rt_packed *packed;

	native_pointer = NULL;
	native_finalizer = NULL;

	/* Extracts and detaches the native handle and finalizer. */
	if (obj->type == RT_GC_TYPE_DICT) {
		dict = (struct rt_dict *)obj;
		native_pointer = dict->native_pointer;
		native_finalizer = dict->native_finalizer;
		dict->native_pointer = NULL;
		dict->native_finalizer = NULL;
	} else if (obj->type == RT_GC_TYPE_PACKED) {
		packed = (struct rt_packed *)obj;
		native_pointer = packed->native_pointer;
		native_finalizer = packed->native_finalizer;
		packed->native_pointer = NULL;
		packed->native_finalizer = NULL;
		if (native_finalizer != NULL) {
			packed->packed_buffer = NULL;
			packed->elem_size = 0;
		}
	}

	/* Invokes the finalizer after clearing all object fields. */
	if (native_finalizer != NULL)
		native_finalizer(native_pointer);
}

/* Frees an unreachable object from the tenure region. */
static void
rt_gc_free_old_object(
	struct rt_env *env,
	struct rt_gc_object *obj)
{
	struct rt_string *str;
	struct rt_array *arr;
	struct rt_dict *dict;
	struct rt_packed *packed;

	assert(obj->region == RT_GC_REGION_TENURE);

	/* Skips non-tenure objects because arenas are freed in bulk. */
	if (obj->region != RT_GC_REGION_TENURE)
		return;

	/* Finalizes any attached native resource before returning storage. */
	rt_gc_finalize_object(obj);

	/* Unlinks the object from the tenure list and remember set. */
	UNLINK_FROM_LIST(obj, env->vm->gc.tenure_list, prev, next);
	if (obj->rem_flg)
		UNLINK_FROM_LIST(obj, env->vm->gc.remember_set, rem_prev, rem_next);

	/* Returns the tenure block to the freelist. */
	if (obj->type == RT_GC_TYPE_STRING) {
		str = (struct rt_string *)obj;
		rt_gc_tenure_free(env, str);
	} else if (obj->type == RT_GC_TYPE_ARRAY) {
		arr = (struct rt_array *)obj;
		rt_gc_tenure_free(env, arr);
	} else if (obj->type == RT_GC_TYPE_DICT) {
		dict = (struct rt_dict *)obj;
		rt_gc_tenure_free(env, dict);
	} else if (obj->type == RT_GC_TYPE_PACKED) {
		packed = (struct rt_packed *)obj;
		rt_gc_tenure_free(env, packed);
	}
}

/* Remaps an old tenure object address to its compacted address. */
static struct rt_gc_object *
rt_gc_compact_remap(
	struct rt_env *env,
	struct rt_gc_object *obj)
{
	uint32_t lo;
	uint32_t hi;
	uint32_t mid;

	/*
	 * Binary searches the compact_before table, which is built in
	 * ascending address order.
	 */
	lo = 0;
	hi = (uint32_t)env->vm->gc.compact_count;
	while (lo < hi) {
		mid = lo + (hi - lo) / 2;
		if ((char *)env->vm->gc.compact_before[mid] < (char *)obj) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}

	/* Returns the remapped address when found in the compaction table. */
	if (lo < (uint32_t)env->vm->gc.compact_count &&
	    env->vm->gc.compact_before[lo] == (void *)obj)
		return (struct rt_gc_object *)env->vm->gc.compact_after[lo];

	/* Leaves non-moving objects unchanged. */
	return obj;
}

/* Remaps a value slot if it references a moving tenure object. */
static void
rt_gc_compact_update_value(
	struct rt_env *env,
	struct rt_value *v)
{
	/* Updates reference slots through the compaction table. */
	if (IS_REF_VAL(v))
		v->val.obj = rt_gc_compact_remap(env, v->val.obj);
}

/* Updates all outgoing pointers stored in an object during compaction. */
static void
rt_gc_compact_update_object(
	struct rt_env *env,
	struct rt_gc_object *obj)
{
	struct rt_array *arr;
	struct rt_dict *dict;
	uint32_t i;

	/* Remaps GC list and remember-set links. */
	if (obj->prev != NULL)
		obj->prev = rt_gc_compact_remap(env, obj->prev);

	if (obj->next != NULL)
		obj->next = rt_gc_compact_remap(env, obj->next);

	if (obj->rem_prev != NULL)
		obj->rem_prev = rt_gc_compact_remap(env, obj->rem_prev);

	if (obj->rem_next != NULL)
		obj->rem_next = rt_gc_compact_remap(env, obj->rem_next);

	/* Remaps interior object references. */
	if (obj->type == RT_GC_TYPE_ARRAY) {
		arr = (struct rt_array *)obj;
		for (i = 0; i < arr->size; i++)
			rt_gc_compact_update_value(env, &arr->table[i]);

		if (arr->newer != NULL)
			arr->newer = (struct rt_array *)rt_gc_compact_remap(env, (struct rt_gc_object *)arr->newer);
	} else if (obj->type == RT_GC_TYPE_DICT) {
		dict = (struct rt_dict *)obj;
		for (i = 0; i < dict->alloc_size; i++) {
			if (dict->key[i].type == NOCT_VALUE_STRING)
				dict->key[i].val.obj = rt_gc_compact_remap(env, dict->key[i].val.obj);

			rt_gc_compact_update_value(env, &dict->value[i]);
		}

		if (dict->newer != NULL)
			dict->newer = (struct rt_dict *)rt_gc_compact_remap(env, (struct rt_gc_object *)dict->newer);
	}
}

/* Executes the tenure compaction pass. */
static bool
rt_gc_compact_gc_body(
	struct rt_env *env)
{
	struct rt_gc_object *obj;
	struct rt_gc_object *next;
	struct rt_gc_object *blk_obj;
	struct rt_frame *frame;
	struct rt_env *e;
	struct rt_string *str;
	struct rt_array *arr;
	struct rt_dict *dict;
	struct rt_packed *packed;
	char *cur_blk;
	char *remap_top;
	size_t blk_size;
	size_t obj_size;
	uint32_t index;
	uint32_t i;
	int sp;
	bool blk_used;

	/* Counts all live objects in the tenure region. */
	env->vm->gc.compact_count = 0;
	obj = env->vm->gc.tenure_list;
	while (obj != NULL) {
		env->vm->gc.compact_count++;
		obj = obj->next;
	}

	if (env->vm->gc.compact_count == 0)
		return true;

	/* Allocates the before/after address mapping tables. */
	env->vm->gc.compact_before = noct_malloc(env->vm->gc.compact_count * sizeof(void *));
	if (env->vm->gc.compact_before == NULL) {
		rt_out_of_memory(env);
		return false;
	}

	env->vm->gc.compact_after = noct_malloc(env->vm->gc.compact_count * sizeof(void *));
	if (env->vm->gc.compact_after == NULL) {
		noct_free(env->vm->gc.compact_before);
		env->vm->gc.compact_before = NULL;
		rt_out_of_memory(env);
		return false;
	}

	/* Traverses the tenure region in ascending address order to plan moves. */
	cur_blk = env->vm->gc.tenure_freelist.top;
	remap_top = env->vm->gc.tenure_freelist.top;
	index = 0;
	while (cur_blk < env->vm->gc.tenure_freelist.end) {
		blk_size = *(size_t *)cur_blk;
		blk_used = blk_size & RT_GC_FREELIST_USED_BIT ? true : false;
		blk_size &= RT_GC_FREELIST_SIZE_MASK;
		blk_obj = (struct rt_gc_object *)(cur_blk + sizeof(size_t));

		if (blk_size == 0)
			break;

		if (!blk_used) {
			cur_blk += sizeof(size_t) + blk_size;
			continue;
		}

		env->vm->gc.compact_before[index] = blk_obj;
		env->vm->gc.compact_after[index] = remap_top + sizeof(size_t);
		remap_top += sizeof(size_t) +
			((blk_obj->size + RT_GC_FREELIST_ALIGN - 1) & ~(RT_GC_FREELIST_ALIGN - 1));
		index++;

		cur_blk += sizeof(size_t) + blk_size;
	}

	assert(index == env->vm->gc.compact_count);

	/*
	 * Phase 1: Rewrite all references while every object is still at
	 * its old address.
	 */

	/* Updates outgoing pointers for all nursery objects. */
	obj = env->vm->gc.nursery_list;
	while (obj != NULL) {
		next = obj->next;
		rt_gc_compact_update_object(env, obj);
		obj = next;
	}

	/* Updates outgoing pointers for all graduate objects. */
	obj = env->vm->gc.graduate_list;
	while (obj != NULL) {
		next = obj->next;
		rt_gc_compact_update_object(env, obj);
		obj = next;
	}

	/* Updates outgoing pointers for all tenure objects. */
	obj = env->vm->gc.tenure_list;
	while (obj != NULL) {
		next = obj->next;
		rt_gc_compact_update_object(env, obj);
		obj = next;
	}

	/* Remaps the tenure list and remember-set heads. */
	if (env->vm->gc.tenure_list != NULL)
		env->vm->gc.tenure_list = rt_gc_compact_remap(env, env->vm->gc.tenure_list);

	if (env->vm->gc.remember_set != NULL)
		env->vm->gc.remember_set = rt_gc_compact_remap(env, env->vm->gc.remember_set);

	/* Updates all global variable slots. */
	for (i = 0; i < (uint32_t)env->vm->global_alloc_size; i++) {
		if (env->vm->global[i].name == NULL ||
		    env->vm->global[i].is_removed)
			continue;

		rt_gc_compact_update_value(env, &env->vm->global[i].val);
	}

	/* Updates all call frames across all thread environments. */
	for (e = env->vm->env_list; e != NULL; e = e->next) {
		for (sp = e->cur_frame_index; sp >= 0; sp--) {
			frame = &e->frame_alloc[sp];

			for (i = 0; i < frame->tmpvar_size; i++)
				rt_gc_compact_update_value(env, &frame->tmpvar[i]);

			for (i = 0; i < frame->pinned_count; i++)
				rt_gc_compact_update_value(env, frame->pinned[i]);
		}
	}

	/* Updates all pinned C global variables. */
	for (i = 0; i < env->vm->pinned_count; i++)
		rt_gc_compact_update_value(env, env->vm->pinned[i]);

	/*
	 * Phase 2: Slide tenure objects in ascending address order.
	 * Destinations never overlap a not-yet-moved source ahead of the
	 * current one, so the region stays consistent during the slide.
	 */
	for (i = 0; i < env->vm->gc.compact_count; i++) {
		obj_size = ((struct rt_gc_object *)env->vm->gc.compact_before[i])->size;
		blk_size = (obj_size + RT_GC_FREELIST_ALIGN - 1) & ~(RT_GC_FREELIST_ALIGN - 1);

		memmove(env->vm->gc.compact_after[i],
			env->vm->gc.compact_before[i],
			obj_size);

		*(size_t *)((char *)env->vm->gc.compact_after[i] - sizeof(size_t)) = blk_size | RT_GC_FREELIST_USED_BIT;

		if (i == env->vm->gc.compact_count - 1) {
			memset((char *)env->vm->gc.compact_after[i] + blk_size,
			       0,
			       (size_t)(env->vm->gc.tenure_freelist.end - ((char *)env->vm->gc.compact_after[i] + blk_size)));
		}
	}

	/*
	 * Phase 3: Fix the interior self-pointers of the moved objects.
	 */
	for (i = 0; i < env->vm->gc.compact_count; i++) {
		obj = (struct rt_gc_object *)env->vm->gc.compact_after[i];
		if (obj->type == RT_GC_TYPE_STRING) {
			str = (struct rt_string *)obj;
			str->data = (char *)str + sizeof(struct rt_string);
		} else if (obj->type == RT_GC_TYPE_ARRAY) {
			arr = (struct rt_array *)obj;
			arr->table = (struct rt_value *)((char *)arr + sizeof(struct rt_array));
		} else if (obj->type == RT_GC_TYPE_DICT) {
			dict = (struct rt_dict *)obj;
			dict->key = (struct rt_value *)((char *)dict + sizeof(struct rt_dict));
			dict->value = (struct rt_value *)((char *)dict + sizeof(struct rt_dict) + dict->alloc_size * sizeof(struct rt_value));
		} else if (obj->type == RT_GC_TYPE_PACKED) {
			packed = (struct rt_packed *)obj;
			if (packed->size != 0)
				packed->packed_buffer = ((char *)packed + sizeof(struct rt_packed));
		}
	}

	/* Releases the compaction mapping tables. */
	if (env->vm->gc.compact_before != NULL) {
		noct_free(env->vm->gc.compact_before);
		env->vm->gc.compact_before = NULL;
	}

	if (env->vm->gc.compact_after != NULL) {
		noct_free(env->vm->gc.compact_after);
		env->vm->gc.compact_after = NULL;
	}

	env->vm->gc.compact_count = 0;

	/* Succeeded: tenure region compaction completed. */
	return true;
}

/* Executes a compaction GC inside a stop-the-world section. */
static bool
rt_gc_compact_gc(
	struct rt_env *env)
{
	bool ret;

	/* Returns immediately if another thread already ran this collection. */
	if (!om_enter_gc(env, RT_GC_LEVEL_2))
		return true;

	/* Compacts live tenure objects to the bottom of the region. */
	ret = rt_gc_compact_gc_body(env);

	/*
	 * Compaction rewrote the block layout: every free bin entry and
	 * the frontier now point at moved memory. One walk over the
	 * compacted heap rebuilds both.
	 */
	rt_gc_tenure_rebuild_bins(env);

	om_leave_gc(env);

	/* Reports whether compaction failed. */
	if (!ret)
		return false;

	/* Succeeded: compaction and freelist rebuild completed. */
	return true;
}

/* Allocates a block from the nursery arena. */
static void *
nursery_alloc(
	struct rt_env *env,
	size_t size)
{
	void *p;

	/* Allocates from the nursery arena. */
	p = arena_alloc(&env->vm->gc.nursery_arena, size);
	if (p == NULL)
		return NULL;

	/* Succeeded: returns the nursery block. */
	return p;
}

/* Allocates a block from the active graduate arena. */
static void *
graduate_alloc(
	struct rt_env *env,
	size_t size)
{
	void *p;

	/* Allocates from the active graduate to-space arena. */
	p = arena_alloc(&env->vm->gc.graduate_arena[env->vm->gc.cur_grad_to], size);
	if (p == NULL)
		return NULL;

	/* Succeeded: returns the graduate block. */
	return p;
}

/* Returns the size class bin index for a tenure block. */
static int
rt_gc_tenure_bin(
	size_t size)
{
	int bin;

	/* Bin 0 holds sizes below 16; bin b holds [2^(b+3), 2^(b+4)). */
	bin = 0;
	size >>= 4;
	while (size != 0 && bin < RT_GC_TENURE_BIN_COUNT - 1) {
		size >>= 1;
		bin++;
	}

	/* Succeeded: returns the computed size class index. */
	return bin;
}

/* Re-derives the tenure frontier and free bins from the header chain. */
static void
rt_gc_tenure_rebuild_bins(
	struct rt_env *env)
{
	struct rt_gc_info *gc;
	char *cur;
	size_t blk_size;
	bool is_used;
	int b;
	int i;

	gc = &env->vm->gc;

	/* Clears every segregated free bin head. */
	for (i = 0; i < RT_GC_TENURE_BIN_COUNT; i++)
		gc->tenure_bins[i] = NULL;

	/* Walks the tenure block headers up to the zero terminator. */
	cur = gc->tenure_freelist.top;
	while (*(size_t *)cur) {
		blk_size = *(size_t *)cur;
		is_used = (blk_size & RT_GC_FREELIST_USED_BIT) != 0;

		blk_size &= RT_GC_FREELIST_SIZE_MASK;
		if (!is_used) {
			b = rt_gc_tenure_bin(blk_size);
			*(char **)(cur + sizeof(size_t)) = gc->tenure_bins[b];
			gc->tenure_bins[b] = cur;
		}

		cur += sizeof(size_t) + blk_size;
		assert(cur < gc->tenure_freelist.end);
	}

	gc->tenure_frontier = cur;
}

/* Allocates a block from the tenure region's segregated freelist or frontier. */
static void *
rt_gc_tenure_alloc(
	struct rt_env *env,
	size_t size)
{
	struct rt_gc_info *gc;
	int b;
	int bb;
	int probe;
	char *blk;
	char *prev;
	char *cur;
	size_t blk_size;
	char *next;

	assert(size > 0);
	if (size == 0)
		return NULL;

	gc = &env->vm->gc;

	/* Aligns the requested payload size and selects its starting bin. */
	size = (size + RT_GC_FREELIST_ALIGN - 1) & ~(RT_GC_FREELIST_ALIGN - 1);
	b = rt_gc_tenure_bin(size);

	/* Probes the request's own size-class bin for a first-fit block. */
	prev = NULL;
	blk = gc->tenure_bins[b];
	for (probe = 0; blk != NULL && probe < 8; probe++) {
		blk_size = *(size_t *)blk & RT_GC_FREELIST_SIZE_MASK;
		next = *(char **)(blk + sizeof(size_t));

		if (blk_size >= size) {
			if (prev == NULL) {
				gc->tenure_bins[b] = next;
			} else {
				*(char **)(prev + sizeof(size_t)) = next;
			}

			*(size_t *)blk = blk_size | RT_GC_FREELIST_USED_BIT;
			return blk + sizeof(size_t);
		}

		prev = blk;
		blk = next;
	}

	/* Pops the head block from the first non-empty larger bin. */
	for (bb = b + 1; bb < RT_GC_TENURE_BIN_COUNT; bb++) {
		blk = gc->tenure_bins[bb];
		if (blk == NULL)
			continue;

		gc->tenure_bins[bb] = *(char **)(blk + sizeof(size_t));
		*(size_t *)blk |= RT_GC_FREELIST_USED_BIT;
		return blk + sizeof(size_t);
	}

	/* Verifies that the frontier has room for the block header and payload. */
	cur = gc->tenure_frontier;
	if ((uintptr_t)cur + sizeof(size_t) > (uintptr_t)env->vm->gc.tenure_freelist.end ||
	    size > (size_t)((uintptr_t)env->vm->gc.tenure_freelist.end - (uintptr_t)cur - sizeof(size_t)))
		return NULL;

	/* Bumps the tenure frontier and marks the new block as used. */
	*(size_t *)cur = size | RT_GC_FREELIST_USED_BIT;
	env->vm->gc.tenure_frontier = cur + sizeof(size_t) + size;

	/* Succeeded: returns the newly allocated tenure block. */
	return cur + sizeof(size_t);
}

/* Returns a tenure block to its size-class free bin. */
static void
rt_gc_tenure_free(
	struct rt_env *env,
	void *p)
{
	size_t *header;
	size_t size;
	int b;

	/* Reads the block header and verifies that it is currently in use. */
	header = (size_t *)((char *)p - sizeof(size_t));
	size = *header;
	assert(size & RT_GC_FREELIST_USED_BIT);

	/* Clears the used bit in the block header. */
	size &= RT_GC_FREELIST_SIZE_MASK;
	*header = size;

	/* Pushes the freed block onto its size-class bin using the dead body. */
	b = rt_gc_tenure_bin(size);
	*(char **)p = env->vm->gc.tenure_bins[b];
	env->vm->gc.tenure_bins[b] = (char *)header;
}
