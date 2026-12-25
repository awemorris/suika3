/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * Garbage Collector
 *
 * The heap is divided into three regions, with an additional remember set:
 *
 * - Nursery Region:
 *   For newly allocated small objects.
 *   Managed in a dedicated 2MB memory region.
 *   Collected via copying GC along with the graduate generation.
 *
 * - Graduate Region:
 *   For surviving nursery objects.
 *   Uses semi-space copying GC with two 256KB regions (from and to spaces).
 *
 * - Tenure Region:
 *   For long-lived, or large objects. Collected using Mark-Sweep GC,
 *   and compacted using Slide Compaction.
 *   A young collection starts only when all of its survivors fit here and in
 *   the graduate region.  Otherwise it is skipped, and new objects are
 *   allocated here until an old collection makes room.
 *
 * - Remember Set:
 *   Tracks tenure-region arrays or dictionaries that reference
 *   young-generation objects (in the nursery or graduate region).
 *   It also holds every superseded generation of a container in tenure,
 *   until the old collection frees it.  The young collection redirects its
 *   link to the newest generation each time.
 *   Maintained via a write barrier triggered on container updates.
 *   The young collection does not trace tenure objects.  It scans the
 *   objects in the remember set as roots, so a missing entry loses the
 *   young objects behind it.  Build with NOCT_ENABLE_GC_CHECK to check
 *   the set at every collection.
 */

#ifndef NOCT_GC_H
#define NOCT_GC_H

#include <noct/noct.h>
#include "arena.h"

/*
 * Region Size Defaults
 */
#if defined(NOCT_MEMORY_SMALL)
/* Small configuration for DOS */
#define RT_GC_DEFAULT_NURSERY_SIZE		(256 * 1024)
#define RT_GC_DEFAULT_GRADUATE_SIZE		(64 * 1024)
#define RT_GC_DEFAULT_TENURE_SIZE		(1 * 1024 * 1024)
#elif defined(NOCT_TARGET_WASM)
/* Mediam configuration for Wasm */
#define RT_GC_DEFAULT_NURSERY_SIZE		(2 * 1024 * 1024)
#define RT_GC_DEFAULT_GRADUATE_SIZE		(256 * 1024)
#define RT_GC_DEFAULT_TENURE_SIZE		(64 * 1024 * 1024)
#else
/* Normal configuration for POSIX */
#define RT_GC_DEFAULT_NURSERY_SIZE		(2 * 1024 * 1024)
#define RT_GC_DEFAULT_GRADUATE_SIZE		(256 * 1024)
#define RT_GC_DEFAULT_TENURE_SIZE		(256 * 1024 * 1024)
#endif

/*
 * Region Sizes Chosen by the Build
 */
#if defined(NOCT_GC_NURSERY_SIZE)
#undef RT_GC_DEFAULT_NURSERY_SIZE
#define RT_GC_DEFAULT_NURSERY_SIZE		(NOCT_GC_NURSERY_SIZE)
#endif
#if defined(NOCT_GC_GRADUATE_SIZE)
#undef RT_GC_DEFAULT_GRADUATE_SIZE
#define RT_GC_DEFAULT_GRADUATE_SIZE		(NOCT_GC_GRADUATE_SIZE)
#endif
#if defined(NOCT_GC_TENURE_SIZE)
#undef RT_GC_DEFAULT_TENURE_SIZE
#define RT_GC_DEFAULT_TENURE_SIZE		(NOCT_GC_TENURE_SIZE)
#endif

/*
 * Large Object Promotion Threshold: A new object that has a size
 * beyond this value will be allocated directly in the tenure region.
 */
#define RT_GC_DEFAULT_LOP_THRESHOLD		(32 * 1024)

/*
 * Survivor Promotion Threshold: A graduate object that survived the
 * young GC beyond this value will be promoted to the tenure region.
 */
#define RT_GC_DEFAULT_PROMOTION_THRESHOLD	(2)

/*
 * Regions.
 */
enum gt_gc_generation {
	RT_GC_REGION_NURSERY,
	RT_GC_REGION_GRADUATE,
	RT_GC_REGION_TENURE,
};

/*
 * Object Types.
 */
enum rt_gc_object_type {
	RT_GC_TYPE_STRING,
	RT_GC_TYPE_ARRAY,
	RT_GC_TYPE_DICT,
	RT_GC_TYPE_PACKED,
	RT_GC_TYPE_FUNC,
};

/*
 * GC Levels.
 */
enum gt_gc_level {
	RT_GC_LEVEL_0,
	RT_GC_LEVEL_1,
	RT_GC_LEVEL_2,
};

/*
 * Free List Constants.
 */
#define RT_GC_FREELIST_ALIGN		(sizeof(void *))
#define RT_GC_FREELIST_USED_BIT		0x1
#define RT_GC_FREELIST_SIZE_MASK	(~(size_t)1)

/*
 * Tenure bin count.
 */
#define RT_GC_TENURE_BIN_COUNT	24

/*
 * Garbage Collector state structure that is embedded to struct rt_vm.
 */
struct rt_gc_info {
	/* Memory region for the nursery generation (2MB). */
	struct arena_info nursery_arena;

	/*
	 * Memory regions for the graduate generation:
	 * [0] = from-space, [1] = to-space (256KB each).
	 */
	struct arena_info graduate_arena[2];
	int cur_grad_from;
	int cur_grad_to;

	/* Memory region for the tenure generation. */
	struct freelist {
		char *top;
		char *end;
	} tenure_freelist;

	/* Tenure allocation state. */
	char *tenure_frontier;
	char *tenure_bins[RT_GC_TENURE_BIN_COUNT];

	/* Linked list of objects in the nursery generation. */
	struct rt_gc_object *nursery_list;

	/* Linked list of objects in the graduate generation. */
	struct rt_gc_object *graduate_list;
	struct rt_gc_object *graduate_new_list;

	/* Linked list of objects in the tenure generation. */
	struct rt_gc_object *tenure_list;

	/* Linked list of the remember set. */
	struct rt_gc_object *remember_set;

	/* Compaction address tables. */
	uint32_t compact_count;
	void **compact_before;
	void **compact_after;

	/* Explicit traversal worklist. */
	struct rt_gc_object ***work;
	size_t work_cap;
	size_t work_top;

	/*
	 * Set when the worklist of the current young collection could not
	 * grow and dropped a slot.  The collection scans its copies again.
	 */
	bool work_overflow;

	/*
	 * Set when the live young objects do not fit in the free space.  The
	 * young collections are skipped until an old collection completes.
	 */
	bool young_gc_deferred;

	/*
	 * Work of the young collections for superseded tenure objects since
	 * the last old collection, and the cost of the mark of that one.  The
	 * old collection runs again when the former exceeds the latter.
	 */
	size_t superseded_work;
	size_t tenure_live_cost;

	/* References that the current old collection has queued to mark. */
	size_t marked_ref_count;

	/* Objects that the current young collection has copied. */
	size_t copied_count;

	/*
	 * Time in nanoseconds until which a collection for a failed open is
	 * skipped, because the last open that collected still failed at the
	 * limit of open files.  Zero skips none.  The heap lock guards it and
	 * the flag below.
	 */
	uint64_t reclaim_resume_time;

	/*
	 * Set when a function that reports an error still failed at the limit
	 * after its collections.  An open that a collection helped clears it.
	 */
	bool reclaim_has_raised;

#if defined(NOCT_USE_GC_CHECK)
	/*
	 * Value of superseded_work at the start of the last young collection,
	 * and the copies that this one has made for superseded objects.
	 */
	size_t check_work_start;
	size_t check_work_copied;
#endif
};

/*
 * GC-managed object header for strings, arrays, and dictionaries.
 * This struct is embedded at the beginning of each managed object.
 */
struct rt_gc_object {
	/*
	 * Object type: one of RT_GC_TYPE_STRING, RT_GC_TYPE_ARRAY, or
	 * RT_GC_TYPE_DICT.
	 */
	int type;

	/*
	 * Region tag: indicates which GC generation this object
	 * belongs to.
	 */
	int region;

	/* Object size. (for compaction) */
	size_t size;

	/*
	 * Intrusive doubly-linked list for the corresponding region's
	 * list (nursery, graduate, or tenure).
	 */
	struct rt_gc_object *prev;
	struct rt_gc_object *next;

	/*
	 * Intrusive doubly-linked list for the remember set.
	 */
	struct rt_gc_object *rem_prev;
	struct rt_gc_object *rem_next;
	bool rem_flg;

	/*
	 * Mark bit.  Every collection clears those it uses before it starts:
	 * the young collection only those of young objects, and the old
	 * collection those of all objects.  Only the old collection reads the
	 * mark of a tenure object.
	 */
	bool is_marked;

	/* Promotion count. */
	uint32_t promotion_count;

	/* Forwarding pointer. */
	struct rt_gc_object *forward;
};

/*
 * The following functions are part of the GC interface used by runtime.c.
 */

/* Initializes the garbage collector and allocate memory regions. */
bool rt_gc_init(struct rt_vm *vm);

/* Cleanups the garbage collector and deallocate memory regions. */
void rt_gc_cleanup(struct rt_vm *vm);

/* Allocates a string object in the appropriate region. */
struct rt_string *rt_gc_alloc_string(struct rt_env *env, const char *data, size_t len, uint32_t hash);

/* Allocates an array object in the appropriate region. */
struct rt_array *rt_gc_alloc_array(struct rt_env *env, size_t size);

/* Allocates a dictionary object in the appropriate region. */
struct rt_dict *rt_gc_alloc_dict(struct rt_env *env, size_t size);

/* Allocates a packed object in the appropriate region. */
struct rt_packed *rt_gc_alloc_packed(struct rt_env *env, int type, size_t size, size_t elem_size, void *preallocated, void *native_pointer, void (*native_finalizer)(void *native_pointer));

/* Write barrier: registers a container in the remember set if it references a young object. */
void rt_gc_array_write_barrier(struct rt_env *env, struct rt_array *arr, size_t index, struct rt_value *val);

/* Write barrier: registers a container in the remember set if it references a young object. */
void rt_gc_dict_write_barrier(struct rt_env *env, struct rt_dict *dict, struct rt_value *val);

/* Write barrier: registers a superseded container in the remember set. */
void rt_gc_newer_write_barrier(struct rt_env *env, struct rt_gc_object *older);

/* Pins a C global variable. */
bool rt_gc_pin_global(struct rt_env *env, struct rt_value *val);

/* Unpins a C global variable. */
bool rt_gc_unpin_global(struct rt_env *env, struct rt_value *val);

/* Pins a C local variable. */
bool rt_gc_pin_local(struct rt_env *env, struct rt_value *val);

/* Unpins a C local variable. */
bool rt_gc_unpin_local(struct rt_env *env, struct rt_value *val);

/* Retrieves the approximate memory usage, in bytes. */
bool rt_gc_get_heap_usage(struct rt_env *env, size_t *ret);

/* Manually triggers a young GC. (nursery + graduate, copying GC) */
void rt_gc_level1_gc(struct rt_env *env);

/* Manually triggers an old GC. (tenure, mark-and-sweep) */
void rt_gc_level2_gc(struct rt_env *env);

/* Manually triggers a full GC. (tenure, nursery + graduate) */
void rt_gc_level3_gc(struct rt_env *env);

/*
 * Reclaiming native resources
 */

/* What one failed open has spent on collections.  All zero before the first try. */
struct rt_gc_reclaim {
	/* Time that the collections have taken, in nanoseconds. */
	uint64_t elapsed;

	/* Number of collections run. */
	int count;
};

/*
 * Tells whether an open that was just tried should be tried again.  The caller
 * calls this after every try, with is_at_limit true when that try failed
 * because too many files are open.  The function then collects, so that the
 * finalizers give back the descriptors of dead handles, and returns true.
 *
 * It returns false when the open did not hit the limit, when this open has
 * collected as often or as long as it may, and while a pause lasts.  A pause
 * starts when an open still fails at the limit after its collections, and
 * lasts as long as they took, so a program that stays at the limit does not
 * collect at every call.  is_silent is true when the caller reports no error
 * for a failed open; such a caller always waits out a pause, and any other
 * caller only after an error was reported before.
 *
 * The caller must hold no heap lock.  After a true result, every string data
 * pointer that it holds is stale.  The API library calls this, so a shared
 * build exports it.
 */
NOCT_DLL bool rt_gc_retry_open(struct rt_env *env, struct rt_gc_reclaim *reclaim, bool is_silent, bool is_at_limit);

/*
 * Multithread Support
 */

/* Initialize an environment. */
void rt_gc_init_env(struct rt_env *env);

/* Make a GC safe point. */
void rt_gc_safepoint(struct rt_env *env);

#endif
