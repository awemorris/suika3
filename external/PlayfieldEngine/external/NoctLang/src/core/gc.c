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
#include <time.h>
#include <assert.h>

#if defined(NOCT_TARGET_WINDOWS)
#include <windows.h>
#endif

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
 * Checks whether a value refers to a young object.  The address may be NULL,
 * because a value gets its type before its object is allocated.
 */
#define IS_YOUNG_REF_VAL(v)							\
	(IS_REF_VAL(v) &&							\
	 (v)->val.obj != NULL &&						\
	 IS_YOUNG_OBJ((v)->val.obj))

/*
 * Amount of work for superseded tenure objects that never triggers an old
 * collection.  A checking build uses a small one, so that small tests get
 * there.
 */
#if defined(NOCT_USE_GC_CHECK)
#define SUPERSEDED_WORK_MIN	256
#else
#define SUPERSEDED_WORK_MIN	4096
#endif

/*
 * Numbers of container slots that cost an old collection as much as one visit
 * to an object.
 *
 * The mark reads the type of every slot.  A slot that refers to an object also
 * goes through the worklist, and the mark reads the header behind it, so it
 * costs more.  Both values come from the run time of programs that hold large
 * arrays of integers or of references.  They need not be exact, because they
 * only move the start of an old collection.
 */
#define SLOTS_PER_VISIT		16
#define REF_SLOTS_PER_VISIT	4

/*
 * Collections that one failed open may run.  With threads, another one can
 * take the freed descriptors before the open is tried again.  Without threads,
 * a second collection would find nothing new.
 */
#if defined(NOCT_USE_MULTITHREAD)
#define RECLAIM_COUNT_MAX	3
#else
#define RECLAIM_COUNT_MAX	1
#endif

/*
 * The longest pause after a collection that did not help, and the longest
 * that one open keeps collecting, in nanoseconds.  A collection can wait long
 * for a thread that blocks outside a safepoint, and this bounds the time that
 * a silent function may then answer as it does for a missing file.
 */
#define RECLAIM_TIME_MAX	((uint64_t)1000000000)

/*
 * Number of slots that the worklist of the young collection may hold.  A
 * checking build uses a small one, so that every test runs the path for a
 * worklist that cannot grow.
 */
#if defined(NOCT_USE_GC_CHECK)
#define YOUNG_WORK_MAX		64
#else
#define YOUNG_WORK_MAX		(SIZE_MAX / 2 / sizeof(struct rt_gc_object **))
#endif

/* Checks the heap in a build that enables the GC heap check. */
#if defined(NOCT_USE_GC_CHECK)
#define CHECK_HEAP(env, when)							\
	do {									\
		rt_gc_check_heap(env, when);					\
	} while (0)
#else
#define CHECK_HEAP(env, when)	do {} while (0)
#endif

/*
 * Notes the work for superseded objects at the start of a young collection,
 * and the copies made for them, in a build that checks the count.
 */
#if defined(NOCT_USE_GC_CHECK)
#define CHECK_WORK_START(env)							\
	do {									\
		(env)->vm->gc.check_work_start = (env)->vm->gc.superseded_work;	\
		(env)->vm->gc.check_work_copied = 0;				\
	} while (0)
#define CHECK_WORK_COPIED(env, count)						\
	do {									\
		(env)->vm->gc.check_work_copied += (count);			\
	} while (0)
#else
#define CHECK_WORK_START(env)		do {} while (0)
#define CHECK_WORK_COPIED(env, count)	do {} while (0)
#endif

/*
 * Pending native finalizer entry deferred until after a young collection
 * finishes unwinding the nursery arena.
 */
struct gc_finalize_entry {
	void *native_pointer;
	void (*native_finalizer)(void *native_pointer);
};

#if defined(NOCT_USE_GC_CHECK)

/*
 * Points of time at which the heap is checked.
 */
enum gc_check_when {
	/* Before a young collection: finds a mistake of the mutator side. */
	GC_CHECK_BEFORE_YOUNG,

	/* After a young collection that reached its end. */
	GC_CHECK_AFTER_YOUNG,

	/* After an old collection that reached its end. */
	GC_CHECK_AFTER_OLD,

	/* After a compaction that reached its end. */
	GC_CHECK_AFTER_COMPACT,
};

/*
 * State of one heap check.
 */
struct gc_check {
	struct rt_env *env;
	enum gc_check_when when;

	/* Open-addressing set of the objects in the tenure list. */
	struct rt_gc_object **tenure_set;
	size_t tenure_set_size;

	/* Number of tenure objects whose remember flag is set. */
	size_t remembered_count;

	/* Number of superseded tenure objects. */
	size_t superseded_count;
};

#endif /* defined(NOCT_USE_GC_CHECK) */

/* Forward declarations. */
static void env_gc_cleanup(struct rt_vm *vm);
static uint64_t rt_gc_read_clock(void);
static struct rt_string *rt_gc_alloc_string_graduate(struct rt_env *env, const char *data, size_t len, uint32_t hash);
static struct rt_string *rt_gc_alloc_string_tenure(struct rt_env *env, const char *data, size_t len, uint32_t hash);
static struct rt_array *rt_gc_alloc_array_graduate(struct rt_env *env, size_t size);
static struct rt_array *rt_gc_alloc_array_tenure(struct rt_env *env, size_t size);
static struct rt_dict *rt_gc_alloc_dict_graduate(struct rt_env *env, size_t size);
static struct rt_dict *rt_gc_alloc_dict_tenure(struct rt_env *env, size_t size);
static struct rt_packed *rt_gc_alloc_packed_graduate(struct rt_env *env, int type, size_t size, size_t elem_size, void *preallocated, void *native_pointer, void (*native_finalizer)(void *native_pointer));
static struct rt_packed *rt_gc_alloc_packed_tenure(struct rt_env *env, int type, size_t size, size_t elem_size, void *preallocated, void *native_pointer, void (*native_finalizer)(void *native_pointer));
static bool rt_gc_young_gc(struct rt_env *env);
static bool rt_gc_young_gc_make_room(struct rt_env *env, bool is_marked);
static bool rt_gc_young_gc_fits(struct rt_env *env, bool is_marked);
static bool rt_gc_young_gc_body(struct rt_env *env);
static uint32_t rt_gc_clear_young_marks(struct rt_gc_object *list);
static uint32_t rt_gc_detach_finalizers(struct rt_gc_object *list, struct gc_finalize_entry *table);
static size_t rt_gc_superseded_work_max(struct rt_env *env);
static void rt_gc_remember(struct rt_env *env, struct rt_gc_object *obj);
static size_t rt_gc_get_mark_cost(const struct rt_gc_object *obj);
static bool rt_gc_is_superseded(const struct rt_gc_object *obj);
static bool rt_gc_has_young_reference(struct rt_gc_object *obj);
static void rt_gc_scan_container(struct rt_env *env, struct rt_gc_object *obj);
static void rt_gc_rescan_copies(struct rt_env *env, struct rt_gc_object *tenure_end);
static bool rt_gc_work_push(struct rt_env *env, struct rt_gc_object **slot);
static void rt_gc_young_work_push(struct rt_env *env, struct rt_gc_object **slot);
static void rt_gc_note_cross_refs(struct rt_env *env, struct rt_gc_object *obj);
static void rt_gc_copy_young_object(struct rt_env *env, struct rt_gc_object **root);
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
static bool rt_gc_old_gc_body(struct rt_env *env);
static bool rt_gc_mark_old_object(struct rt_env *env, struct rt_gc_object **obj);
static void rt_gc_redirect_old_slot(struct rt_env *env, struct rt_gc_object *owner, struct rt_gc_object **slot);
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
#if defined(NOCT_USE_GC_CHECK)
static void rt_gc_check_heap(struct rt_env *env, enum gc_check_when when);
static void rt_gc_check_superseded_work(const struct gc_check *check);
static bool rt_gc_check_build_tenure_set(struct gc_check *check);
static size_t rt_gc_check_tenure_slot(const struct gc_check *check, const struct rt_gc_object *obj);
static bool rt_gc_check_is_in_arena(const struct arena_info *arena, const void *p);
static void rt_gc_check_remember_set(struct gc_check *check);
static void rt_gc_check_young_objects(struct gc_check *check, struct rt_gc_object *list);
static void rt_gc_check_roots(struct gc_check *check);
static void rt_gc_check_object(struct gc_check *check, struct rt_gc_object *obj);
static void rt_gc_check_value(struct gc_check *check, struct rt_gc_object *owner, const char *place, size_t index, const struct rt_value *val);
static void rt_gc_check_superseded(struct gc_check *check, struct rt_gc_object *obj, const struct rt_gc_object *newer);
static void rt_gc_check_reference(struct gc_check *check, struct rt_gc_object *owner, const char *place, size_t index, const struct rt_gc_object *target);
static void rt_gc_check_fail(const struct gc_check *check, const char *message, const struct rt_gc_object *owner, const char *place, size_t index, const struct rt_gc_object *target);
#endif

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

	/*
	 * Blocks are made of whole words, and a walk over them reads one
	 * word at a time. Drops a rest at the end that is less than a word.
	 */
	vm->config.gc_tenure_size &= ~(RT_GC_FREELIST_ALIGN - 1);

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

				if (!rt_gc_young_gc(env)) {
					/*
					 * The young collection was skipped, so
					 * the nursery is still full.  Goes to
					 * the tenure region.
					 */
					retry = 1;
				}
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
				(void)rt_gc_young_gc(env);
				continue;
			} else {
				/*
				 * Either each collection emptied the nursery,
				 * but other threads filled it again before
				 * this one took its share, or the collections
				 * were skipped because the survivors would
				 * not fit. Allocate in the tenure region
				 * instead: failing there, after an old
				 * collection and a compaction, is a real
				 * out-of-memory.
				 */
				rts = rt_gc_alloc_string_tenure(env, data, len, hash);
				noct_free(saved);
				return rts;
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
				if (!rt_gc_young_gc(env)) {
					/*
					 * The young collection was skipped, so
					 * the nursery is still full.  Goes to
					 * the tenure region.
					 */
					retry = 1;
				}
				continue;
			} else if (retry == 1) {
				/*
				 * Not enough: reclaim the old
				 * generation and retry once more. See
				 * rt_gc_alloc_string.
				 */
				rt_gc_old_gc(env);
				rt_gc_compact_gc(env);
				(void)rt_gc_young_gc(env);
				continue;
			} else {
				/* The nursery is still full: see rt_gc_alloc_string(). */
				return rt_gc_alloc_array_tenure(env, size);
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
				if (!rt_gc_young_gc(env)) {
					/*
					 * The young collection was skipped, so
					 * the nursery is still full.  Goes to
					 * the tenure region.
					 */
					retry = 1;
				}
				continue;
			} else if (retry == 1) {
				/*
				 * Not enough: reclaim the old
				 * generation and retry once more. See
				 * rt_gc_alloc_string.
				 */
				rt_gc_old_gc(env);
				rt_gc_compact_gc(env);
				(void)rt_gc_young_gc(env);
				continue;
			} else {
				/* The nursery is still full: see rt_gc_alloc_string(). */
				return rt_gc_alloc_dict_tenure(env, size);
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
				if (!rt_gc_young_gc(env)) {
					/*
					 * The young collection was skipped, so
					 * the nursery is still full.  Goes to
					 * the tenure region.
					 */
					retry = 1;
				}
				continue;
			} else if (retry == 1) {
				/*
				 * Not enough: reclaim the old
				 * generation and retry once more. See
				 * rt_gc_alloc_string.
				 */
				rt_gc_old_gc(env);
				rt_gc_compact_gc(env);
				(void)rt_gc_young_gc(env);
				continue;
			} else {
				/* The nursery is still full: see rt_gc_alloc_string(). */
				return rt_gc_alloc_packed_tenure(env,
								 type,
								 size,
								 elem_size,
								 preallocated,
								 NULL,
								 NULL);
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
	    IS_YOUNG_REF_VAL(val)) {
		HEAP_LOCK(env);
		rt_gc_remember(env, &arr->head);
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
	    IS_YOUNG_REF_VAL(val)) {
		HEAP_LOCK(env);
		rt_gc_remember(env, &dict->head);
		HEAP_UNLOCK(env);
	}
}

/*
 * Records a superseded container in the remember set.
 */
void
rt_gc_newer_write_barrier(
	struct rt_env *env,
	struct rt_gc_object *older)
{
	/*
	 * A tenure slot may still refer to the older generation, so the link
	 * is a reference like an element.  It is recorded also when the new
	 * generation is in tenure, because the young collection keeps the
	 * chain short only for the objects in the remember set.
	 */
	if (older->region == RT_GC_REGION_TENURE) {
		HEAP_LOCK(env);
		rt_gc_remember(env, older);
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
	(void)rt_gc_young_gc(env);
}

/*
 * Manually triggers young and old generation garbage collections.
 */
void
rt_gc_level2_gc(
	struct rt_env *env)
{
	(void)rt_gc_young_gc(env);
	rt_gc_old_gc(env);
}

/*
 * Manually triggers young, old, and compacting garbage collections.
 */
void
rt_gc_level3_gc(
	struct rt_env *env)
{
	(void)rt_gc_young_gc(env);
	rt_gc_old_gc(env);
	rt_gc_compact_gc(env);
}

/*
 * Tells whether an open that was just tried should be tried again, after
 * collecting to give back the descriptors of dead handles.
 */
NOCT_DLL
bool
rt_gc_retry_open(
	struct rt_env *env,
	struct rt_gc_reclaim *reclaim,
	bool is_silent,
	bool is_at_limit)
{
	uint64_t start_time;
	uint64_t end_time;
	uint64_t resume_time;
	uint64_t pause_time;
	bool has_raised;
	bool may_skip;
	bool is_spent;

	assert(env != NULL);
	assert(reclaim != NULL);

	/* The open succeeded, or failed for a reason that no collection helps. */
	if (!is_at_limit) {
		if (reclaim->count == 0)
			return false;

		/*
		 * The collections freed a descriptor, so the next open need not
		 * wait, even when this one found no file to open.
		 */
		HEAP_LOCK(env);
		env->vm->gc.reclaim_resume_time = 0;
		env->vm->gc.reclaim_has_raised = false;
		HEAP_UNLOCK(env);
		return false;
	}

	/* Notes when this request arrived. */
	start_time = rt_gc_read_clock();

	/* Stops after the most collections, or the most time, for one open. */
	is_spent = false;
	if (reclaim->count >= RECLAIM_COUNT_MAX)
		is_spent = true;
	if (reclaim->elapsed >= RECLAIM_TIME_MAX)
		is_spent = true;
	if (is_spent) {
		/*
		 * The collections did not help.  Only now is that known, so
		 * another thread does not give up while they still ran.
		 */
		pause_time = reclaim->elapsed;
		if (pause_time > RECLAIM_TIME_MAX)
			pause_time = RECLAIM_TIME_MAX;
		HEAP_LOCK(env);
		if (start_time != 0)
			env->vm->gc.reclaim_resume_time = start_time + pause_time;
		if (!is_silent)
			env->vm->gc.reclaim_has_raised = true;
		HEAP_UNLOCK(env);
		return false;
	}

	/* Reads the state that the last useless collections left. */
	HEAP_LOCK(env);
	resume_time = env->vm->gc.reclaim_resume_time;
	has_raised = env->vm->gc.reclaim_has_raised;
	HEAP_UNLOCK(env);

	/*
	 * A silent caller can always wait.  A caller that reports errors can
	 * wait only when an error was reported before, because the program
	 * has survived one.
	 */
	may_skip = is_silent;
	if (has_raised)
		may_skip = true;

	/*
	 * Gives up while the pause lasts, without another try.  No collection
	 * can run between the last try and here, so it would find nothing new.
	 */
	if (may_skip && start_time != 0) {
		if (start_time < resume_time)
			return false;
	}

	/*
	 * The full collection runs a young one first, so the young handles
	 * that only the dead old containers held live until another one.
	 */
	rt_gc_level2_gc(env);
	(void)rt_gc_young_gc(env);

	/* Adds the time of the collections, when the clock can be read. */
	end_time = rt_gc_read_clock();
	if (start_time != 0 && end_time != 0)
		reclaim->elapsed += end_time - start_time;
	reclaim->count++;

	/* Succeeded: the open is worth another try. */
	return true;
}

/*
 * Static Helpers
 */

/* Releases the garbage collector's traversal worklists and arenas. */
static void
env_gc_cleanup(
	struct rt_vm *vm)
{
	/* Frees the traversal worklist. */
	noct_free(vm->gc.work);

	/* Releases the nursery arena. */
	arena_cleanup(&vm->gc.nursery_arena);

	/* Releases both graduate arenas. */
	arena_cleanup(&vm->gc.graduate_arena[0]);
	arena_cleanup(&vm->gc.graduate_arena[1]);

	/* Releases the tenure freelist region. */
	noct_free(vm->gc.tenure_freelist.top);
}

/*
 * Reads a clock that only goes forward, in nanoseconds.  Returns zero when
 * no clock can be read.
 */
static uint64_t
rt_gc_read_clock(void)
{
#if defined(NOCT_TARGET_POSIX)
	struct timespec now;

	/* Reads the monotonic clock. */
	if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
		return 0;

	/* Succeeded: returns the time in nanoseconds. */
	return (uint64_t)now.tv_sec * (uint64_t)1000000000 +
		(uint64_t)now.tv_nsec;
#elif defined(NOCT_TARGET_WINDOWS)
	LARGE_INTEGER frequency;
	LARGE_INTEGER counter;
	uint64_t seconds;
	uint64_t rest;

	/* Reads the rate of the performance counter. */
	if (!QueryPerformanceFrequency(&frequency))
		return 0;
	if (frequency.QuadPart <= 0)
		return 0;

	/* Reads the performance counter. */
	if (!QueryPerformanceCounter(&counter))
		return 0;

	/* Converts in two parts, so that the product does not overflow. */
	seconds = (uint64_t)(counter.QuadPart / frequency.QuadPart);
	rest = (uint64_t)(counter.QuadPart % frequency.QuadPart);

	/* Succeeded: returns the time in nanoseconds. */
	return seconds * (uint64_t)1000000000 +
		rest * (uint64_t)1000000000 / (uint64_t)frequency.QuadPart;
#elif defined(NOCT_TARGET_UNITY)
	/* The Unity player does not promise the C library's clock(). */
	return 0;
#else
	clock_t ticks;
	uint64_t seconds;
	uint64_t rest;

	/*
	 * Reads the processor time, the only portable clock left.  A clock
	 * that failed or wrapped below zero is not used.
	 */
	ticks = clock();
	if (ticks == (clock_t)-1)
		return 0;
	if (ticks < 0)
		return 0;

	/* Converts in two parts, so that the product does not overflow. */
	seconds = (uint64_t)ticks / (uint64_t)CLOCKS_PER_SEC;
	rest = (uint64_t)ticks % (uint64_t)CLOCKS_PER_SEC;

	/* Succeeded: returns the time in nanoseconds. */
	return seconds * (uint64_t)1000000000 +
		rest * (uint64_t)1000000000 / (uint64_t)CLOCKS_PER_SEC;
#endif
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
			 * to a graduate copy. This comes before
			 * saving "data", so that a collection never
			 * calls malloc here.
			 */
			if (env->vm->gc_in_progress_counter > 0) {
				noct_free(saved);
				return NULL;
			}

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

			/* A reused block still has the contents of its last owner. */
			memset(p, 0, size);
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

/*
 * Executes a young GC across all synchronized threads.
 *
 * Returns false when the collection was skipped.  The nursery is then as full
 * as before.
 */
static bool
rt_gc_young_gc(
	struct rt_env *env)
{
	bool is_marked;
	bool has_room;
	bool completed;

	/* Stops all threads, or returns when already inside a collection. */
	if (!om_enter_gc(env, RT_GC_LEVEL_0))
		return false;

	/*
	 * Refuses a nested collection here as well, because the
	 * single-threaded model only counts it.  Also returns when the last
	 * attempt found no room, and no old collection has run since.
	 */
	if (env->vm->gc_in_progress_counter > 1 ||
	    env->vm->gc.young_gc_deferred) {
		om_leave_gc(env);
		return false;
	}

	CHECK_HEAP(env, GC_CHECK_BEFORE_YOUNG);

	/*
	 * Runs an old collection first when the superseded tenure objects
	 * have cost the young collections as much as one.  All threads are
	 * stopped here, and this collection has no state yet.
	 */
	is_marked = false;
	if (env->vm->gc.superseded_work > rt_gc_superseded_work_max(env)) {
		is_marked = rt_gc_old_gc_body(env);
		if (is_marked)
			CHECK_HEAP(env, GC_CHECK_AFTER_OLD);
	}

	/*
	 * Starts only when every survivor has a destination, because a
	 * collection cannot be undone halfway.  Tries the cheap test first.
	 */
	has_room = rt_gc_young_gc_fits(env, false);
	if (!has_room)
		has_room = rt_gc_young_gc_make_room(env, is_marked);

	/* Collects, and checks the heap unless the collection was given up. */
	completed = false;
	if (has_room)
		completed = rt_gc_young_gc_body(env);
	if (completed)
		CHECK_HEAP(env, GC_CHECK_AFTER_YOUNG);

	om_leave_gc(env);

	return completed;
}

/*
 * Collects and compacts the tenure region for a young collection that may not
 * fit.  All threads must be stopped.  is_marked tells that an old collection
 * has completed since then.
 *
 * Returns false when the young collection must not run.
 */
static bool
rt_gc_young_gc_make_room(
	struct rt_env *env,
	bool is_marked)
{
	bool completed;
	bool has_room;

	/* Frees the dead tenure objects, and leaves marks on the live ones. */
	if (!is_marked) {
		completed = rt_gc_old_gc_body(env);
		if (!completed)
			return false;

		CHECK_HEAP(env, GC_CHECK_AFTER_OLD);
	}

	/*
	 * Moves the free space to the end of the region.  The marks stay, and
	 * a compaction that is given up leaves the heap as it was.
	 */
	completed = rt_gc_compact_gc_body(env);
	rt_gc_tenure_rebuild_bins(env);
	if (completed)
		CHECK_HEAP(env, GC_CHECK_AFTER_COMPACT);

	/* Measures the live young objects by the marks. */
	has_room = rt_gc_young_gc_fits(env, true);
	if (has_room)
		return true;

	/*
	 * Skips the young collections until an old one has run.  Meanwhile
	 * the allocations take tenure space, and an old collection runs when
	 * that is used up.
	 */
	env->vm->gc.young_gc_deferred = true;
	return false;
}

/*
 * Tells whether every survivor of a young collection has room.
 *
 * Without marks, this is a cheap upper bound: every block in the nursery and
 * in the graduate from-space may survive.  A copy is never larger than its
 * source, because an array shrinks to its elements and the other objects keep
 * their size.  A tenure block is never larger than an arena block for the
 * same object, either.  So the survivors fit when the used part of both
 * arenas fits behind the last tenure block.  A block that a free bin supplies
 * only saves space there.
 *
 * With marks, this adds up the blocks of the marked young objects.  It must
 * follow a completed old collection while all threads are still stopped.  The
 * marks then cover all that the young collection can reach:  it starts from
 * the same roots and from the remember set, and the old collection removed the
 * dead objects from that set.  This holds only as long as the old collection
 * frees every superseded generation, whose link would be a root as well.
 *
 * A promoted object tries the tenure region first and then the graduate
 * to-space, and any other object the other way round.  When an object X finds
 * room in neither, the earlier copies use more than (G - X) + (H - X), where G
 * is the size of the to-space and H the space behind the last tenure block.
 * So no copy can fail when the total does not exceed that for the largest X.
 *
 * A change to the size of a copy has to be made here, too.
 */
static bool
rt_gc_young_gc_fits(
	struct rt_env *env,
	bool is_marked)
{
	struct rt_gc_info *gc;
	struct rt_gc_object *obj;
	struct arena_info *from;
	struct rt_array *arr;
	size_t headroom;
	size_t used;
	size_t total;
	size_t largest;
	size_t size;
	size_t count;
	size_t room;
	int pass;

	gc = &env->vm->gc;

	/* Finds the free space behind the last tenure block. */
	headroom = (size_t)(gc->tenure_freelist.end - gc->tenure_frontier);

	/* Bounds the survivors by the used part of the young arenas. */
	if (!is_marked) {
		from = &gc->graduate_arena[gc->cur_grad_from];
		used = (size_t)(gc->nursery_arena.cur - gc->nursery_arena.top) +
		       (size_t)(from->cur - from->top);
		return used <= headroom;
	}

	/* Adds up the arena blocks that the copies of the live objects need. */
	total = 0;
	largest = 0;
	for (pass = 0; pass < 2; pass++) {
		obj = pass == 0 ? gc->nursery_list : gc->graduate_list;
		for (; obj != NULL; obj = obj->next) {
			/* Skips the objects that the old collection did not reach. */
			if (!obj->is_marked)
				continue;

			/* Finds the size of the copy; an array shrinks to its elements. */
			size = obj->size;
			if (obj->type == RT_GC_TYPE_ARRAY) {
				arr = (struct rt_array *)obj;
				count = arr->size;
				if (count == 0)
					count = arr->alloc_size;
				if (count < 2)
					count = 2;
				size = sizeof(struct rt_array) + count * sizeof(struct rt_value);
			}
			size = ((size + ARENA_ALIGN - 1) & ~(ARENA_ALIGN - 1)) + HEADER_SIZE;

			/* Adds the block, and keeps the largest one. */
			total += size;
			if (size > largest)
				largest = size;
		}
	}

	/* Adds up what both regions offer to the largest object. */
	room = 0;
	if (env->vm->config.gc_graduate_size > largest + ARENA_ALIGN)
		room += env->vm->config.gc_graduate_size - largest - ARENA_ALIGN;
	if (headroom > largest)
		room += headroom - largest;

	return total <= room;
}

/*
 * Executes the young generation mark-and-evacuate pass.
 *
 * Returns false only before the first copy, with the heap as it was.  After
 * that the pass always reaches its end: the caller has checked that every
 * survivor has a destination, and the slots that a full worklist drops are
 * visited again.
 */
static bool
rt_gc_young_gc_body(
	struct rt_env *env)
{
	struct rt_gc_object *obj;
	struct rt_gc_object *next;
	struct rt_frame *frame;
	struct rt_gc_object *tenure_end;
	struct rt_gc_object ***work;
	struct gc_finalize_entry *finalize_table;
	struct rt_env *e;
	uint32_t i;
	int sp;
	uint32_t finalize_size;
	uint32_t finalize_count;
	size_t copied_count;

	/* Makes sure that the worklist can always take a root slot. */
	if (env->vm->gc.work_cap == 0) {
		work = noct_malloc(1024 * sizeof(*work));
		if (work == NULL)
			return false;

		env->vm->gc.work = work;
		env->vm->gc.work_cap = 1024;
	}

	env->vm->gc.graduate_new_list = NULL;

	finalize_table = NULL;
	finalize_size = 0;
	finalize_count = 0;

	/*
	 * Clear marks.
	 *
	 * The marks of tenure objects stay as they are.  The trace stops at
	 * such an object without a look at its mark, and the old collection
	 * clears them before it uses them.
	 */

	/* Clears marks on nursery and graduate (from-space) objects. */
	finalize_size += rt_gc_clear_young_marks(env->vm->gc.nursery_list);
	finalize_size += rt_gc_clear_young_marks(env->vm->gc.graduate_list);

	/* Allocates the table of the finalizers before the first copy. */
	if (finalize_size > 0) {
		finalize_table = noct_malloc(sizeof(struct gc_finalize_entry) * finalize_size);
		if (finalize_table == NULL)
			return false;
	}

	/*
	 * Remembers the head of the tenure list.  The objects that this
	 * collection places in tenure come before it, because nothing leaves
	 * the list meanwhile.
	 */
	tenure_end = env->vm->gc.tenure_list;
	env->vm->gc.work_overflow = false;
	env->vm->gc.copied_count = 0;
	CHECK_WORK_START(env);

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

		if (IS_REF_VAL(&env->vm->global[i].val))
			rt_gc_copy_young_object(env, &env->vm->global[i].val.val.obj);
	}

	/* Scans all call frames across every thread environment. */
	for (e = env->vm->env_list; e != NULL; e = e->next) {
		for (sp = (int)e->cur_frame_index; sp >= 0; sp--) {
			frame = &e->frame_alloc[sp];

			/* Scans all temporary variable slots in the frame. */
			for (i = 0; i < frame->tmpvar_size; i++) {
				if (IS_REF_VAL(&frame->tmpvar[i]))
					rt_gc_copy_young_object(env, &frame->tmpvar[i].val.obj);
			}

			/* Scans all pinned C local variables in the frame. */
			for (i = 0; i < frame->pinned_count; i++) {
				if (IS_REF_VAL(frame->pinned[i]))
					rt_gc_copy_young_object(env, &frame->pinned[i]->val.obj);
			}
		}
	}

	/* Scans all pinned C global variables. */
	for (i = 0; i < env->vm->pinned_count; i++) {
		if (IS_REF_VAL(env->vm->pinned[i]))
			rt_gc_copy_young_object(env, &env->vm->pinned[i]->val.obj);
	}

	/*
	 * Scans the objects in the remember set.  An object that is promoted
	 * meanwhile goes to the head of the list, and needs no scan.
	 */
	obj = env->vm->gc.remember_set;
	while (obj != NULL) {
		next = obj->rem_next;
		copied_count = env->vm->gc.copied_count;
		rt_gc_scan_container(env, obj);

		/*
		 * Counts the copies made for a superseded object.  A live
		 * owner may reach some of them, too, and the old collection
		 * then only runs a little earlier.
		 */
		if (rt_gc_is_superseded(obj)) {
			env->vm->gc.superseded_work += env->vm->gc.copied_count - copied_count;
			CHECK_WORK_COPIED(env, env->vm->gc.copied_count - copied_count);
		}

		obj = next;
	}

	/* Visits the slots that a full worklist has dropped. */
	while (env->vm->gc.work_overflow)
		rt_gc_rescan_copies(env, tenure_end);

	/* Remembers the new tenure objects that refer to young ones. */
	for (obj = env->vm->gc.tenure_list; obj != tenure_end; obj = obj->next)
		rt_gc_note_cross_refs(env, obj);

	/*
	 * Prunes the entries that no longer hold a young reference.  A
	 * superseded object stays until the old collection frees it, so that
	 * every young collection redirects its link to the newest generation.
	 * Without that, a container that grows and is promoted again and again
	 * leaves a chain that every read from an old slot has to follow.
	 */
	obj = env->vm->gc.remember_set;
	while (obj != NULL) {
		/* Saves the next link because UNLINK_FROM_LIST clears rem_next. */
		next = obj->rem_next;

		/* Counts the visits, which the old collection has to pay off. */
		if (rt_gc_is_superseded(obj)) {
			env->vm->gc.superseded_work++;
		} else if (!rt_gc_has_young_reference(obj)) {
			obj->rem_flg = false;
			UNLINK_FROM_LIST(obj, env->vm->gc.remember_set, rem_prev, rem_next);
		}

		obj = next;
	}

	/* Collects finalizers for unreachable young objects before unwinding. */
	if (finalize_size > 0) {
		/* An object may die in either of the two spaces that are unwound. */
		finalize_count += rt_gc_detach_finalizers(env->vm->gc.nursery_list,
							  finalize_table);
		finalize_count += rt_gc_detach_finalizers(env->vm->gc.graduate_list,
							  finalize_table + finalize_count);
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

	/* Succeeded: every reachable young object was evacuated. */
	return true;
}

/*
 * Clears the marks of a young list.  Returns the number of the objects that
 * have a native finalizer.
 */
static uint32_t
rt_gc_clear_young_marks(
	struct rt_gc_object *list)
{
	struct rt_gc_object *obj;
	uint32_t count;

	/* Clears every object, and counts the possible finalizers. */
	count = 0;
	for (obj = list; obj != NULL; obj = obj->next) {
		obj->is_marked = false;
		obj->forward = NULL;
		if (obj->type == RT_GC_TYPE_DICT) {
			if (((struct rt_dict *)obj)->native_finalizer != NULL)
				count++;
		} else if (obj->type == RT_GC_TYPE_PACKED) {
			if (((struct rt_packed *)obj)->native_finalizer != NULL)
				count++;
		}
	}

	/* Succeeded: returns the number of finalizers. */
	return count;
}

/*
 * Moves the native handles of the unmarked objects of a young list to a table.
 * Returns the number of the entries written.
 */
static uint32_t
rt_gc_detach_finalizers(
	struct rt_gc_object *list,
	struct gc_finalize_entry *table)
{
	struct rt_gc_object *obj;
	struct rt_dict *dict;
	struct rt_packed *packed;
	uint32_t count;

	/* Looks for dead objects that own a native handle. */
	count = 0;
	for (obj = list; obj != NULL; obj = obj->next) {
		if (obj->is_marked)
			continue;

		if (obj->type == RT_GC_TYPE_DICT) {
			dict = (struct rt_dict *)obj;
			if (dict->native_finalizer == NULL)
				continue;

			table[count].native_pointer = dict->native_pointer;
			table[count].native_finalizer = dict->native_finalizer;
			dict->native_pointer = NULL;
			dict->native_finalizer = NULL;
			count++;
		} else if (obj->type == RT_GC_TYPE_PACKED) {
			packed = (struct rt_packed *)obj;
			if (packed->native_finalizer == NULL)
				continue;

			table[count].native_pointer = packed->native_pointer;
			table[count].native_finalizer = packed->native_finalizer;
			packed->native_pointer = NULL;
			packed->native_finalizer = NULL;
			packed->packed_buffer = NULL;
			packed->elem_size = 0;
			count++;
		}
	}

	/* Succeeded: returns the number of the entries. */
	return count;
}

/*
 * Returns the work that the young collections may do for superseded tenure
 * objects before an old collection:  the visits to them, and the copies of
 * what they refer to.
 *
 * With this limit, neither the work nor the old collections cost more than a
 * constant times the other.
 */
static size_t
rt_gc_superseded_work_max(
	struct rt_env *env)
{
	/* Keeps a small heap from collecting too often. */
	if (env->vm->gc.tenure_live_cost < SUPERSEDED_WORK_MIN)
		return SUPERSEDED_WORK_MIN;

	return env->vm->gc.tenure_live_cost;
}

/*
 * Returns the cost for an old collection to mark an object, in visits.
 *
 * The mark also looks at every slot of a container.  A large container would
 * otherwise count as little as a string, and the old collections would run far
 * too often.  The additional cost of the slots that refer to an object is not
 * included, because the mark counts them for the whole heap.
 */
static size_t
rt_gc_get_mark_cost(
	const struct rt_gc_object *obj)
{
	size_t slot_count;

	/* Gets the number of slots that the mark looks at. */
	slot_count = 0;
	if (obj->type == RT_GC_TYPE_ARRAY)
		slot_count = ((const struct rt_array *)obj)->size;
	else if (obj->type == RT_GC_TYPE_DICT)
		slot_count = ((const struct rt_dict *)obj)->alloc_size;

	return 1 + slot_count / SLOTS_PER_VISIT;
}

/*
 * Adds a tenure object to the remember set.  The caller holds the heap lock
 * or has stopped all threads.
 */
static void
rt_gc_remember(
	struct rt_env *env,
	struct rt_gc_object *obj)
{
	assert(obj->region == RT_GC_REGION_TENURE);

	/* Skips an object that is already listed. */
	if (obj->rem_flg)
		return;

	obj->rem_flg = true;
	INSERT_TO_LIST(obj, env->vm->gc.remember_set, rem_prev, rem_next);
}

/* Tells whether an object is an old generation of a container. */
static bool
rt_gc_is_superseded(
	const struct rt_gc_object *obj)
{
	/* Only arrays and dictionaries have generations. */
	if (obj->type == RT_GC_TYPE_ARRAY) {
		if (((const struct rt_array *)obj)->newer != NULL)
			return true;
	} else if (obj->type == RT_GC_TYPE_DICT) {
		if (((const struct rt_dict *)obj)->newer != NULL)
			return true;
	}

	/* Reports that the object is current. */
	return false;
}

/*
 * Tells whether a container refers to a young object.  It must not be a
 * superseded one, whose slots are stale.
 */
static bool
rt_gc_has_young_reference(
	struct rt_gc_object *obj)
{
	struct rt_array *arr;
	struct rt_dict *dict;
	size_t i;

	assert(!rt_gc_is_superseded(obj));

	/* Looks at every slot of an array or a dictionary. */
	if (obj->type == RT_GC_TYPE_ARRAY) {
		/* Looks for a young element. */
		arr = (struct rt_array *)obj;
		for (i = 0; i < arr->size; i++) {
			if (IS_YOUNG_REF_VAL(&arr->table[i]))
				return true;
		}
	} else if (obj->type == RT_GC_TYPE_DICT) {
		/* Looks for a young key or value. */
		dict = (struct rt_dict *)obj;
		for (i = 0; i < dict->alloc_size; i++) {
			if (dict->key[i].type != NOCT_VALUE_STRING)
				continue;
			if (IS_YOUNG_REF_VAL(&dict->key[i]))
				return true;
			if (IS_YOUNG_REF_VAL(&dict->value[i]))
				return true;
		}
	}

	/* Reports that no reference is young. */
	return false;
}

/*
 * Evacuates the young objects that a container refers to.
 *
 * Each slot is given to the trace as a root, and the worklist never drops a
 * root.
 */
static void
rt_gc_scan_container(
	struct rt_env *env,
	struct rt_gc_object *obj)
{
	struct rt_gc_object *newer;
	struct rt_array *arr;
	struct rt_dict *dict;
	size_t i;

	/*
	 * Scans only the link of a superseded generation, because its slots
	 * are stale.  The link then refers to the newest generation.
	 */
	if (obj->type == RT_GC_TYPE_ARRAY) {
		arr = (struct rt_array *)obj;
		if (arr->newer != NULL) {
			newer = &arr->newer->head;
			rt_gc_copy_young_object(env, &newer);
			arr->newer = (struct rt_array *)newer;
			return;
		}

		/* Scans every element. */
		for (i = 0; i < arr->size; i++) {
			if (IS_REF_VAL(&arr->table[i]))
				rt_gc_copy_young_object(env, &arr->table[i].val.obj);
		}
	} else if (obj->type == RT_GC_TYPE_DICT) {
		dict = (struct rt_dict *)obj;
		if (dict->newer != NULL) {
			newer = &dict->newer->head;
			rt_gc_copy_young_object(env, &newer);
			dict->newer = (struct rt_dict *)newer;
			return;
		}

		/* Scans every used slot. */
		for (i = 0; i < dict->alloc_size; i++) {
			if (dict->key[i].type != NOCT_VALUE_STRING)
				continue;

			rt_gc_copy_young_object(env, &dict->key[i].val.obj);
			if (IS_REF_VAL(&dict->value[i]))
				rt_gc_copy_young_object(env, &dict->value[i].val.obj);
		}
	}
}

/*
 * Scans the containers that the current young collection has copied, after the
 * worklist dropped a slot.  The tenure objects before tenure_end are among
 * them.
 *
 * The owner of a dropped slot is always one of these copies.  An older tenure
 * object must not be scanned, although it may have a mark of the old
 * collection:  a slot there may refer to a superseded generation, whose link
 * would lead it to a young object, and the owner would not be remembered.
 *
 * Scanning a slot twice does no harm.  Each round copies at least one more
 * object, or drops nothing, so the rounds come to an end.
 */
static void
rt_gc_rescan_copies(
	struct rt_env *env,
	struct rt_gc_object *tenure_end)
{
	struct rt_gc_object *obj;

	/* Starts a round, which may drop slots again. */
	env->vm->gc.work_overflow = false;

	/* Scans the copies in the graduate space. */
	for (obj = env->vm->gc.graduate_new_list; obj != NULL; obj = obj->next)
		rt_gc_scan_container(env, obj);

	/* Scans the copies in tenure. */
	for (obj = env->vm->gc.tenure_list; obj != tenure_end; obj = obj->next)
		rt_gc_scan_container(env, obj);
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

	/* Counts the reference as a part of the cost of this mark. */
	gc->marked_ref_count++;

	/* Succeeded: the slot is queued for traversal. */
	return true;
}

/*
 * Pushes a slot onto the worklist of the young collection.
 *
 * A slot is dropped when the worklist cannot grow, and the collection scans
 * its copies again.  That is not an out-of-memory error, because the
 * collection still reaches its end.
 */
static void
rt_gc_young_work_push(
	struct rt_env *env,
	struct rt_gc_object **slot)
{
	struct rt_gc_info *gc;
	size_t cap;
	struct rt_gc_object ***w;

	gc = &env->vm->gc;

	/* Drops the slot when the worklist may not grow any more. */
	if (gc->work_top >= YOUNG_WORK_MAX) {
		gc->work_overflow = true;
		return;
	}

	/* Grows the worklist buffer when it reaches capacity. */
	if (gc->work_top == gc->work_cap) {
		cap = gc->work_cap == 0 ? 1024 : gc->work_cap * 2;
		w = noct_realloc(gc->work, cap * sizeof(*w));
		if (w == NULL) {
			gc->work_overflow = true;
			return;
		}

		gc->work = w;
		gc->work_cap = cap;
	}

	/* Queues the slot for traversal. */
	gc->work[gc->work_top++] = slot;
}

/* Remembers an object placed in tenure that refers to a young object. */
static void
rt_gc_note_cross_refs(
	struct rt_env *env,
	struct rt_gc_object *obj)
{
	/*
	 * The next young collection has to find the young objects that this
	 * one refers to.  This runs after the last scan, when every slot
	 * holds its final address.
	 */
	if (!obj->rem_flg && rt_gc_has_young_reference(obj))
		rt_gc_remember(env, obj);
}

/* Marks and copies the object graph reachable from one root slot. */
static void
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

	assert(gc->work_top == 0);
	assert(gc->work_cap > 0);

	/* Seeds the worklist with the root slot, for which it has room. */
	rt_gc_young_work_push(env, root);

	/* Drains the worklist, evacuating or promoting each reachable object. */
	while (gc->work_top > 0) {
		obj = gc->work[--gc->work_top];

		/* Follows structural forwarding pointers on arrays and dictionaries. */
		rt_gc_array_dict_follow_newer(env, obj);
		if (*obj == NULL)
			continue;

		/*
		 * Stops at a tenure object.  The remember set lists every one
		 * that refers to a young object, and its slots are scanned as
		 * roots.  This comes after the link above was followed, or a
		 * root would keep a superseded generation, and before the mark
		 * is read, because that of a tenure object belongs to the old
		 * collection.
		 */
		if ((*obj)->region == RT_GC_REGION_TENURE)
			continue;

		/* Rewrites already-evacuated references without re-queuing children. */
		if ((*obj)->is_marked) {
			if ((*obj)->forward != NULL)
				*obj = (*obj)->forward;

			continue;
		}

		/* Evacuates or promotes young objects to their target generation. */
		new_obj = NULL;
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

			/*
			 * The copy goes to tenure when the graduate space is
			 * full, and one of them has room for it.  The heap is
			 * beyond repair otherwise.
			 */
			if (new_obj == NULL) {
				assert(NEVER_COME_HERE);
				abort();
			}

			(*obj)->forward = new_obj;
			new_obj->promotion_count = (*obj)->promotion_count + 1;
		} else {
			/* Promotes long-lived objects to the tenure region. */
			new_obj = rt_gc_promote_object(env, *obj);
			if (new_obj == NULL) {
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

				/* One of the two regions has room, as above. */
				if (new_obj == NULL) {
					assert(NEVER_COME_HERE);
					abort();
				}

				(*obj)->forward = new_obj;
				new_obj->promotion_count = (*obj)->promotion_count;
			}
		}

		(*obj)->is_marked = true;
		*obj = new_obj;

		/* Marks the copy, so another visit neither copies nor descends. */
		(*obj)->is_marked = true;
		gc->copied_count++;

		/* Queues inner reference slots for traversal. */
		switch ((*obj)->type) {
		case RT_GC_TYPE_STRING:
		case RT_GC_TYPE_PACKED:
			break;
		case RT_GC_TYPE_ARRAY:
			arr = (struct rt_array *)*obj;
			for (i = 0; i < arr->size; i++) {
				if (IS_REF_VAL(&arr->table[i]))
					rt_gc_young_work_push(env, &arr->table[i].val.obj);
			}
			break;
		case RT_GC_TYPE_DICT:
			dict = (struct rt_dict *)*obj;
			for (i = 0; i < dict->alloc_size; i++) {
				if (dict->key[i].type != NOCT_VALUE_STRING)
					continue;

				rt_gc_young_work_push(env, &dict->key[i].val.obj);
				if (IS_REF_VAL(&dict->value[i]))
					rt_gc_young_work_push(env, &dict->value[i].val.obj);
			}
			break;
		default:
			assert(NEVER_COME_HERE);
			break;
		}
	}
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
	uint32_t n;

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

		/*
		 * Probes every slot, because a dictionary of two slots may
		 * have no empty one, and the last slot is then needed too.
		 */
		index = rt_string_hash(old_dict->key[i].val.str->data) & ((uint32_t)new_dict->alloc_size - 1);
		for (n = 0, j = index;
		     n < new_dict->alloc_size;
		     n++, j = (j + 1) & ((uint32_t)new_dict->alloc_size - 1)) {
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
	bool completed;

	/* Returns immediately if another thread already ran this collection. */
	if (!om_enter_gc(env, RT_GC_LEVEL_1))
		return;

	/* Collects, and checks the heap unless the collection was given up. */
	completed = rt_gc_old_gc_body(env);
	if (completed)
		CHECK_HEAP(env, GC_CHECK_AFTER_OLD);

	om_leave_gc(env);
}

/* Executes the old generation mark-and-sweep pass. */
static bool
rt_gc_old_gc_body(
	struct rt_env *env)
{
	struct rt_gc_object *obj;
	struct rt_gc_object *next_obj;
	struct rt_frame *frame;
	struct rt_env *e;
	size_t live_cost;
	uint32_t i;
	int sp;

	/*
	 * Starts to count the work for superseded objects again.  This holds
	 * for a mark that is given up, too, or each of the next young
	 * collections would try it again.
	 */
	env->vm->gc.superseded_work = 0;

	/* Starts to count the references again.  A mark that was given up leaves some. */
	env->vm->gc.marked_ref_count = 0;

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
				return false;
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
						return false;
				}
			}

			/* Scans all pinned C local variables in the frame. */
			for (i = 0; i < frame->pinned_count; i++) {
				if (IS_REF_VAL(frame->pinned[i])) {
					if (!rt_gc_mark_old_object(env, &frame->pinned[i]->val.obj))
						return false;
				}
			}
		}
	}

	/* Marks all objects reachable from pinned C global variables. */
	for (i = 0; i < env->vm->pinned_count; i++) {
		if (IS_REF_VAL(env->vm->pinned[i])) {
			if (!rt_gc_mark_old_object(env, &env->vm->pinned[i]->val.obj))
				return false;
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

	/* Frees all unmarked tenure objects, and adds up the cost of the mark. */
	live_cost = env->vm->gc.marked_ref_count / REF_SLOTS_PER_VISIT;
	obj = env->vm->gc.tenure_list;
	while (obj != NULL) {
		next_obj = obj->next;

		if (!obj->is_marked) {
			rt_gc_free_old_object(env, obj);
		} else {
			live_cost += rt_gc_get_mark_cost(obj);
		}

		obj = next_obj;
	}

	env->vm->gc.tenure_live_cost = live_cost;

	/* Lets the young collections try again, as there may be room now. */
	env->vm->gc.young_gc_deferred = false;

	/* Succeeded: every unreachable tenure object was freed. */
	return true;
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
					rt_gc_redirect_old_slot(env, &arr->head, &arr->table[i].val.obj);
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
					rt_gc_redirect_old_slot(env, &dict->head, &dict->value[i].val.obj);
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

/*
 * Redirects a slot to the newest generation, and remembers its owner in tenure
 * when that generation is young.
 *
 * The older generation is freed by the sweep, and its entry in the remember
 * set goes with it, so the owner has to take the entry over.
 */
static void
rt_gc_redirect_old_slot(
	struct rt_env *env,
	struct rt_gc_object *owner,
	struct rt_gc_object **slot)
{
	rt_gc_array_dict_follow_newer(env, slot);

	/* Remembers the owner of a young reference. */
	if (owner->region == RT_GC_REGION_TENURE &&
	    *slot != NULL &&
	    IS_YOUNG_OBJ(*slot))
		rt_gc_remember(env, owner);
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

	/*
	 * Clears the used part of an empty region.  That joins its free
	 * blocks, because the region has no block then.
	 */
	if (env->vm->gc.compact_count == 0) {
		memset(env->vm->gc.tenure_freelist.top,
		       0,
		       (size_t)(env->vm->gc.tenure_frontier - env->vm->gc.tenure_freelist.top));

		/* Succeeded: there is nothing to move. */
		return true;
	}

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

	/* Checks the addresses that the compaction rewrote. */
	if (ret)
		CHECK_HEAP(env, GC_CHECK_AFTER_COMPACT);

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

	/*
	 * Walks the tenure block headers up to the zero terminator, or to
	 * the end of the region when the last block fills it exactly.
	 */
	cur = gc->tenure_freelist.top;
	while (cur < gc->tenure_freelist.end && *(size_t *)cur != 0) {
		blk_size = *(size_t *)cur;
		is_used = (blk_size & RT_GC_FREELIST_USED_BIT) != 0;

		blk_size &= RT_GC_FREELIST_SIZE_MASK;
		if (!is_used) {
			b = rt_gc_tenure_bin(blk_size);
			*(char **)(cur + sizeof(size_t)) = gc->tenure_bins[b];
			gc->tenure_bins[b] = cur;
		}

		cur += sizeof(size_t) + blk_size;
		assert(cur <= gc->tenure_freelist.end);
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

#if defined(NOCT_USE_GC_CHECK)

/*
 * Checks the references of the whole heap, and aborts on a mistake.
 *
 * The young collection finds the young objects that the tenure space holds
 * only by the remember set.  A tenure object that is missing there loses its
 * young objects, and that shows up much later, if at all.  This walks every
 * tenure object instead, and reports the missing entry at the collection
 * where it appears.  All threads must be stopped.
 */
static void
rt_gc_check_heap(
	struct rt_env *env,
	enum gc_check_when when)
{
	struct gc_check check;
	struct rt_gc_object *obj;
	bool ok;

	/* Collects the addresses of the live tenure blocks. */
	memset(&check, 0, sizeof(check));
	check.env = env;
	check.when = when;
	ok = rt_gc_check_build_tenure_set(&check);
	if (!ok) {
		fprintf(stderr, "noct: GC heap check skipped: out of memory.\n");
		return;
	}

	/* Checks the remember set before its flags are relied on. */
	rt_gc_check_remember_set(&check);

	/* Checks the references that tenure objects hold. */
	for (obj = env->vm->gc.tenure_list; obj != NULL; obj = obj->next)
		rt_gc_check_object(&check, obj);

	/* Checks the counter that triggers the old collection. */
	rt_gc_check_superseded_work(&check);

	/* Checks the slots that a collection has rewritten. */
	if (when != GC_CHECK_BEFORE_YOUNG) {
		rt_gc_check_young_objects(&check, env->vm->gc.nursery_list);
		rt_gc_check_young_objects(&check, env->vm->gc.graduate_list);
		rt_gc_check_roots(&check);
	}

	free(check.tenure_set);
}

/*
 * Checks the count of the work for superseded objects.
 *
 * A mistake there leaves every value right.  The program only becomes slow,
 * by long chains or by an old collection at every young one.
 */
static void
rt_gc_check_superseded_work(
	const struct gc_check *check)
{
	const struct rt_gc_info *gc;
	size_t work;
	size_t expected_work;

	gc = &check->env->vm->gc;
	work = gc->superseded_work;

	/* Checks that the old collection started the count again. */
	if (check->when == GC_CHECK_AFTER_OLD && work != 0)
		rt_gc_check_fail(check, "work for superseded objects is not cleared", NULL, "superseded_work", work, NULL);

	/*
	 * Checks that the young collection started within the limit, and added
	 * one visit for each superseded object and the copies made for them.
	 */
	if (check->when == GC_CHECK_AFTER_YOUNG) {
		if (gc->check_work_start > rt_gc_superseded_work_max(check->env))
			rt_gc_check_fail(check, "old collection is overdue", NULL, "superseded_work", gc->check_work_start, NULL);

		expected_work = gc->check_work_start + check->superseded_count + gc->check_work_copied;
		if (work != expected_work)
			rt_gc_check_fail(check, "visits and copies for superseded objects are not counted", NULL, "superseded_work", work, NULL);
	}
}

/* Builds the set of the objects in the tenure list. */
static bool
rt_gc_check_build_tenure_set(
	struct gc_check *check)
{
	struct rt_gc_object *list;
	struct rt_gc_object *obj;
	size_t count;
	size_t size;

	/* Counts the tenure objects. */
	list = check->env->vm->gc.tenure_list;
	count = 0;
	for (obj = list; obj != NULL; obj = obj->next)
		count++;

	/* Chooses a power of two that keeps half of the set empty. */
	size = 1024;
	while (size < count * 2)
		size *= 2;

	/*
	 * Allocates the set by the C library, so that a check does not count
	 * as an allocation of the runtime.
	 */
	check->tenure_set = calloc(size, sizeof(*check->tenure_set));
	if (check->tenure_set == NULL)
		return false;

	check->tenure_set_size = size;

	/* Adds every tenure object. */
	for (obj = list; obj != NULL; obj = obj->next) {
		check->tenure_set[rt_gc_check_tenure_slot(check, obj)] = obj;
		if (obj->rem_flg)
			check->remembered_count++;
	}

	/* Succeeded: the set holds every tenure object. */
	return true;
}

/* Returns the slot that holds an address, or the empty slot for it. */
static size_t
rt_gc_check_tenure_slot(
	const struct gc_check *check,
	const struct rt_gc_object *obj)
{
	size_t slot;

	/* Probes from the hashed slot; half of the slots are empty. */
	slot = (((size_t)obj >> 4) * 2654435761U) & (check->tenure_set_size - 1);
	while (check->tenure_set[slot] != NULL && check->tenure_set[slot] != obj)
		slot = (slot + 1) & (check->tenure_set_size - 1);

	/* Succeeded: returns the slot of the address. */
	return slot;
}

/* Tells whether an address is inside an arena. */
static bool
rt_gc_check_is_in_arena(
	const struct arena_info *arena,
	const void *p)
{
	/* Compares the address with both ends of the arena. */
	if ((const char *)p < arena->top)
		return false;
	if ((const char *)p >= arena->top + arena->size)
		return false;

	return true;
}

/* Checks that the remember set lists exactly the flagged tenure objects. */
static void
rt_gc_check_remember_set(
	struct gc_check *check)
{
	struct rt_gc_object *obj;
	struct rt_gc_object *prev;
	size_t count;

	/* Follows the list; the count stops a list that became a ring. */
	prev = NULL;
	count = 0;
	for (obj = check->env->vm->gc.remember_set;
	     obj != NULL;
	     obj = obj->rem_next) {
		if (check->tenure_set[rt_gc_check_tenure_slot(check, obj)] == NULL)
			rt_gc_check_fail(check, "remember set lists an object outside tenure", prev, "rem_next", count, obj);
		if (obj->region != RT_GC_REGION_TENURE)
			rt_gc_check_fail(check, "remember set lists a young object", prev, "rem_next", count, obj);
		if (!obj->rem_flg)
			rt_gc_check_fail(check, "remember set lists an object without the flag", prev, "rem_next", count, obj);
		if (obj->rem_prev != prev)
			rt_gc_check_fail(check, "remember set has a wrong backward link", obj, "rem_prev", count, obj->rem_prev);

		/*
		 * Checks that the young collection dropped the entries that
		 * it does not need.  They would leave every value right, and
		 * only cost a scan at each collection.
		 */
		if (check->when == GC_CHECK_AFTER_YOUNG &&
		    !rt_gc_is_superseded(obj) &&
		    !rt_gc_has_young_reference(obj))
			rt_gc_check_fail(check, "remember set keeps an object without a young reference", obj, "rem_next", count, obj->rem_next);

		count++;
		if (count > check->remembered_count)
			break;

		prev = obj;
	}

	/* Compares the length with the number of the flags. */
	if (count != check->remembered_count)
		rt_gc_check_fail(check, "remember set and the flags do not agree", NULL, "length", count, NULL);
}

/* Checks the references held by the live objects of a young list. */
static void
rt_gc_check_young_objects(
	struct gc_check *check,
	struct rt_gc_object *list)
{
	struct rt_gc_object *obj;

	/*
	 * Checks the marked objects only.  A young object that the last
	 * collection did not reach stays in its list until the next young
	 * collection, and may point at a tenure object that was freed.
	 *
	 * An object that another thread allocated between an old collection
	 * and a compaction has no mark, either, so it is not checked after
	 * the compaction.
	 */
	for (obj = list; obj != NULL; obj = obj->next) {
		if (obj->is_marked)
			rt_gc_check_object(check, obj);
	}
}

/* Checks the references held by the roots. */
static void
rt_gc_check_roots(
	struct gc_check *check)
{
	struct rt_vm *vm;
	struct rt_env *e;
	struct rt_frame *frame;
	uint32_t i;
	int sp;

	vm = check->env->vm;

	/* Checks the global variables. */
	for (i = 0; i < (uint32_t)vm->global_alloc_size; i++) {
		if (vm->global[i].name == NULL ||
		    vm->global[i].is_removed)
			continue;

		rt_gc_check_value(check, NULL, "global", i, &vm->global[i].val);
	}

	/* Checks every frame of every thread. */
	for (e = vm->env_list; e != NULL; e = e->next) {
		for (sp = (int)e->cur_frame_index; sp >= 0; sp--) {
			frame = &e->frame_alloc[sp];

			/* Checks the temporary variables of the frame. */
			for (i = 0; i < frame->tmpvar_size; i++)
				rt_gc_check_value(check, NULL, "tmpvar", i, &frame->tmpvar[i]);

			/* Checks the pinned C local variables of the frame. */
			for (i = 0; i < frame->pinned_count; i++)
				rt_gc_check_value(check, NULL, "pinned local", i, frame->pinned[i]);
		}
	}

	/* Checks the pinned C global variables. */
	for (i = 0; i < vm->pinned_count; i++)
		rt_gc_check_value(check, NULL, "pinned global", i, vm->pinned[i]);
}

/* Checks the references held by an object. */
static void
rt_gc_check_object(
	struct gc_check *check,
	struct rt_gc_object *obj)
{
	struct rt_array *arr;
	struct rt_dict *dict;
	size_t i;

	/*
	 * Checks only the link of a superseded generation, because its slots
	 * are stale and nothing reads them.
	 */
	if (obj->type == RT_GC_TYPE_ARRAY) {
		arr = (struct rt_array *)obj;
		if (arr->newer != NULL) {
			rt_gc_check_superseded(check, obj, &arr->newer->head);
			return;
		}

		/* Checks every element of the current generation. */
		for (i = 0; i < arr->size; i++)
			rt_gc_check_value(check, obj, "element", i, &arr->table[i]);
	} else if (obj->type == RT_GC_TYPE_DICT) {
		dict = (struct rt_dict *)obj;
		if (dict->newer != NULL) {
			rt_gc_check_superseded(check, obj, &dict->newer->head);
			return;
		}

		/* Checks every used slot of the current generation. */
		for (i = 0; i < dict->alloc_size; i++) {
			if (dict->key[i].type != NOCT_VALUE_STRING)
				continue;

			rt_gc_check_value(check, obj, "key", i, &dict->key[i]);
			rt_gc_check_value(check, obj, "value", i, &dict->value[i]);
		}
	}
}

/* Checks an old generation of a container. */
static void
rt_gc_check_superseded(
	struct gc_check *check,
	struct rt_gc_object *obj,
	const struct rt_gc_object *newer)
{
	/* Checks the address first, because the header is read below. */
	rt_gc_check_reference(check, obj, "newer", 0, newer);

	/* Skips a young one, which the next young collection drops. */
	if (obj->region != RT_GC_REGION_TENURE)
		return;

	check->superseded_count++;

	/* Checks that the young collection keeps the link up to date. */
	if (!obj->rem_flg)
		rt_gc_check_fail(check, "superseded object is not in the remember set", obj, "newer", 0, newer);
	if (check->when == GC_CHECK_AFTER_YOUNG && rt_gc_is_superseded(newer))
		rt_gc_check_fail(check, "link stops before the newest generation", obj, "newer", 0, newer);

	/* Checks that the old collection dropped all of them. */
	if (check->when == GC_CHECK_AFTER_OLD)
		rt_gc_check_fail(check, "superseded object outlived the old collection", obj, "newer", 0, newer);
}

/* Checks a value slot. */
static void
rt_gc_check_value(
	struct gc_check *check,
	struct rt_gc_object *owner,
	const char *place,
	size_t index,
	const struct rt_value *val)
{
	/* Checks a slot that refers to a heap object. */
	if (IS_REF_VAL(val))
		rt_gc_check_reference(check, owner, place, index, val->val.obj);
}

/* Checks a reference.  The owner is NULL for a root. */
static void
rt_gc_check_reference(
	struct gc_check *check,
	struct rt_gc_object *owner,
	const char *place,
	size_t index,
	const struct rt_gc_object *target)
{
	struct rt_gc_info *gc;
	bool is_nursery;
	bool is_graduate;
	bool is_young;

	gc = &check->env->vm->gc;

	/* Skips a value whose type was set before its object was allocated. */
	if (target == NULL)
		return;

	/*
	 * Finds the region by the address.  The header is not read, because
	 * a wrong address does not point at one.
	 */
	is_nursery = rt_gc_check_is_in_arena(&gc->nursery_arena, target);
	is_graduate = rt_gc_check_is_in_arena(&gc->graduate_arena[gc->cur_grad_from], target);
	is_young = is_nursery || is_graduate;

	/* Checks that the block is in use. */
	if (is_nursery && check->when == GC_CHECK_AFTER_YOUNG)
		rt_gc_check_fail(check, "reference to the evacuated nursery", owner, place, index, target);
	if (rt_gc_check_is_in_arena(&gc->graduate_arena[gc->cur_grad_to], target))
		rt_gc_check_fail(check, "reference to the unused graduate space", owner, place, index, target);
	if (!is_young && check->tenure_set[rt_gc_check_tenure_slot(check, target)] == NULL)
		rt_gc_check_fail(check, "reference to a freed object", owner, place, index, target);

	/* Checks that the young collection will find the reference. */
	if (is_young &&
	    owner != NULL &&
	    owner->region == RT_GC_REGION_TENURE &&
	    !owner->rem_flg)
		rt_gc_check_fail(check, "tenure object is not in the remember set", owner, place, index, target);
}

/* Reports a mistake in the heap and aborts. */
static void
rt_gc_check_fail(
	const struct gc_check *check,
	const char *message,
	const struct rt_gc_object *owner,
	const char *place,
	size_t index,
	const struct rt_gc_object *target)
{
	static const char *const when_name[] = {
		"before a young GC",
		"after a young GC",
		"after an old GC",
		"after a compaction",
	};

	/* Names the slot by its owner, its place and its number. */
	fprintf(stderr,
		"noct: GC heap check failed %s: %s: owner %p (type %d) %s[%lu] -> %p\n",
		when_name[check->when],
		message,
		(const void *)owner,
		owner != NULL ? owner->type : -1,
		place,
		(unsigned long)index,
		(const void *)target);
	fflush(stderr);

	abort();
}

#endif /* defined(NOCT_USE_GC_CHECK) */
