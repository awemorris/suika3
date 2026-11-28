/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * Arena Allocator
 */

#ifndef NOCT_ARENA_H
#define NOCT_ARENA_H

#include <noct/noct.h>

#include <stdlib.h>
#include <string.h>

#define ARENA_ALIGN	(8UL)
#define HEADER_SIZE	((sizeof(size_t) + ARENA_ALIGN - 1UL) & ~(ARENA_ALIGN - 1UL))

/*
 * Bump-pointer memory arena used for fast sequential allocations.
 */
struct arena_info {
	char *top;
	char *cur;
	size_t size;
};

/*
 * Initialize the arena allocator.
 */
static INLINE bool
arena_init(
	struct arena_info *arena,
	size_t size)
{
	/* Allocates the backing buffer for the arena. */
	arena->top = noct_calloc(1, size);
	if (arena->top == NULL)
		return false;

	/* Records the initial cursor and total capacity. */
	arena->cur = arena->top;
	arena->size = size;

	/* Succeeded: the arena is ready for allocations. */
	return true;
}

/*
 * Cleanup the arena allocator.
 */
static INLINE void
arena_cleanup(
	struct arena_info *arena)
{
	/* Releases the backing buffer of the arena. */
	noct_free(arena->top);
}

/*
 * Allocate a block.
 */
static INLINE void *
arena_alloc(
	struct arena_info *arena,
	size_t size)
{
	void *p;

	/* Aligns the requested block size up to the arena boundary. */
	size = (size + ARENA_ALIGN - 1UL) & ~(ARENA_ALIGN - 1UL);

	/* Refuses the allocation if the arena lacks enough space. */
	if (arena->cur + HEADER_SIZE + size >= arena->top + arena->size)
		return NULL;

	/* Reserves the block, stores its size header, and advances the cursor. */
	p = arena->cur + HEADER_SIZE;
	*(size_t *)arena->cur = size;
	arena->cur += HEADER_SIZE + size;

	/* Succeeded: returns the aligned payload pointer. */
	return p;
}

/*
 * Get the size of a block.
 */
static INLINE size_t
arena_get_block_size(
	const void *p)
{
	/* Returns the payload size stored in the block header. */
	return *(size_t *)((const char *)p - HEADER_SIZE);
}

/*
 * Unwind the arena.
 */
static INLINE void
arena_unwind(
	struct arena_info *arena)
{
	/* Resets the cursor and clears the arena backing buffer. */
	arena->cur = arena->top;
	memset(arena->top, 0, arena->size);
}

#endif /* NOCT_ARENA_H */
