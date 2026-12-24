/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * Object Model (Single Thread Implementation)
 */

#include <noct/noct.h>
#include "objectmodel.h"
#include "runtime.h"
#include "gc.h"
#include "atomic.h"

#include <assert.h>
#include <stdio.h>

/* False Assertion */
#define NO_SPACE_FOR_DICTIONARY		(0)

/* Forward Declarations */
static INLINE bool expand_array(struct rt_env *env, struct rt_value *arr_val, struct rt_array *arr, size_t size);
static INLINE bool expand_dict(struct rt_env *env, struct rt_value *dict_val, struct rt_dict *dict, size_t size);

/*
 * ===========================================================================
 *  Array
 * ===========================================================================
 */

/*
 * Makes an empty array.
 */
bool
om_make_array(
	struct rt_env *env,
	struct rt_value *val)
{
	struct rt_array *arr;
	const uint32_t START_SIZE = 16;

	/* Allocates an array; this may trigger GC. */
	arr = rt_gc_alloc_array(env, START_SIZE);
	if (arr == NULL) {
		rt_out_of_memory(env);
		return false;
	}

	/* Initializes the output array value. */
	val->type = NOCT_VALUE_ARRAY;
	val->val.arr = arr;

	/* Succeeded. */
	return true;
}

/*
 * Gets the size of an array.
 */
bool
om_get_array_size(
	struct rt_env *env,
	struct rt_value *arr_val,
	size_t *size)
{
	struct rt_array *arr;

	UNUSED_PARAMETER(env);

	/* Follows the forwarding chain to the newest array generation. */
	arr = arr_val->val.arr;
	while (arr->newer != NULL)
		arr = arr->newer;

	/* Stores the current element count. */
	*size = arr->size;

	/* Succeeded. */
	return true;
}

/*
 * Reads an array element.
 */
bool
om_read_array(
	struct rt_env *env,
	struct rt_value *arr_val,
	size_t index,
	struct rt_value *val)
{
	struct rt_array *arr;

	/* Follows the forwarding chain to the newest array generation. */
	arr = arr_val->val.arr;
	while (arr->newer != NULL)
		arr = arr->newer;

	/* Rejects an out-of-range array index. */
	if (index >= arr->size) {
		rt_error(env, N_TR("Array index %ld is out-of-range."), index);
		return false;
	}

	/* Reads the requested element. */
	*val = arr->table[index];

	/* Succeeded. */
	return true;
}

/*
 * Writes an array element.
 */
bool
om_write_array(
	struct rt_env *env,
	struct rt_value *arr_val,
	size_t index,
	struct rt_value *val)
{
	struct rt_array *arr;
	size_t new_size;
	bool expanded;

	/* Follows the forwarding chain to the newest array generation. */
	arr = arr_val->val.arr;
	while (arr->newer != NULL)
		arr = arr->newer;

	/* Expands the array when the target index exceeds allocated capacity. */
	if (index >= arr->alloc_size) {
		/* Doubles capacity until it covers the target index. */
		new_size = arr->alloc_size * 2;
		while (new_size <= index) {
			/* Refuses a capacity that would overflow size_t. */
			if (new_size > SIZE_MAX / 2) {
				rt_out_of_memory(env);
				return false;
			}

			new_size *= 2;
		}

		/* Expands the backing storage to the new capacity. */
		expanded = expand_array(env, arr_val, arr, new_size);
		if (!expanded) {
			rt_out_of_memory(env);
			return false;
		}

		/* Re-resolves the newest array generation after expansion. */
		arr = arr_val->val.arr;
		while (arr->newer != NULL)
			arr = arr->newer;
	}

	/* Writes the element and updates the logical size if extended. */
	arr->table[index] = *val;
	if (index >= arr->size)
		arr->size = index + 1;

	/* Notifies the GC write barrier for the remembered set. */
	rt_gc_array_write_barrier(env, arr, index, val);

	/* Succeeded. */
	return true;
}

/*
 * Resizes an array.
 */
bool
om_resize_array(
	struct rt_env *env,
	struct rt_value *arr_val,
	size_t req_size)
{
	struct rt_array *arr;
	bool expanded;

	/* Follows the forwarding chain to the newest array generation. */
	arr = arr_val->val.arr;
	while (arr->newer != NULL)
		arr = arr->newer;

	/* Reallocates the array to the requested size (including shrinking). */
	expanded = expand_array(env, arr_val, arr, req_size);
	if (!expanded) {
		rt_out_of_memory(env);
		return false;
	}

	/* Re-resolves the newest array generation and sets its logical size. */
	arr = arr_val->val.arr;
	while (arr->newer != NULL)
		arr = arr->newer;
	arr->size = req_size;

	/* Succeeded. */
	return true;
}

/*
 * Makes a shallow copy of an array.
 */
bool
om_copy_array(
	struct rt_env *env,
	struct rt_value *dst,
	struct rt_value *src)
{
	struct rt_array *d;
	struct rt_array *s;
	size_t size;
	size_t i;

	/* Follows the forwarding chain for the source array. */
	s = src->val.arr;
	while (s->newer != NULL)
		s = s->newer;

	/* Allocates the destination array with the source capacity. */
	size = s->alloc_size;
	d = rt_gc_alloc_array(env, size);
	if (d == NULL) {
		rt_out_of_memory(env);
		return false;
	}

	/* Publishes the destination array value. */
	dst->type = NOCT_VALUE_ARRAY;
	dst->val.arr = d;

	/* Re-resolves the source array in case GC moved it. */
	s = src->val.arr;
	while (s->newer != NULL)
		s = s->newer;

	/* Copies every element and records GC write barriers. */
	for (i = 0; i < s->size; i++) {
		/* Copies one element into the destination array. */
		d->table[i] = s->table[i];
		d->size++;

		/* Notifies the GC write barrier for the copied slot. */
		rt_gc_array_write_barrier(env, d, i, &d->table[i]);
	}

	/* Succeeded. */
	return true;
}

/*
 * ===========================================================================
 *  Dictionary
 * ===========================================================================
 */

/*
 * Makes an empty dictionary.
 */
bool
om_make_dict(
	struct rt_env *env,
	struct rt_value *val)
{
	struct rt_dict *dict;
	const uint32_t START_SIZE = 16;

	/* Allocates a dictionary; this may trigger GC. */
	dict = rt_gc_alloc_dict(env, START_SIZE);
	if (dict == NULL) {
		rt_out_of_memory(env);
		return false;
	}

	/* Initializes the output dictionary value. */
	val->type = NOCT_VALUE_DICT;
	val->val.dict = dict;

	/* Succeeded. */
	return true;
}

/*
 * Gets the size of a dictionary.
 */
bool
om_get_dict_size(
	struct rt_env *env,
	struct rt_value *val,
	size_t *size)
{
	struct rt_dict *dict;

	UNUSED_PARAMETER(env);

	/* Follows the forwarding chain to the newest dictionary generation. */
	dict = val->val.dict;
	while (dict->newer != NULL)
		dict = dict->newer;

	/* Stores the active entry count. */
	*size = dict->size;

	/* Succeeded. */
	return true;
}

/*
 * Gets the allocation size of a dictionary.
 */
bool
om_get_dict_alloc_size(
	struct rt_env *env,
	struct rt_value *val,
	size_t *size)
{
	struct rt_dict *dict;

	UNUSED_PARAMETER(env);

	/* Follows the forwarding chain to the newest dictionary generation. */
	dict = val->val.dict;
	while (dict->newer != NULL)
		dict = dict->newer;

	/* Stores the allocated slot count. */
	*size = dict->alloc_size;

	/* Succeeded. */
	return true;
}

/*
 * Checks if a key exists in a dictionary.
 */
bool
om_check_dict_key(
	struct rt_env *env,
	struct rt_value *dict_val,
	struct rt_value *key,
	bool *ret)
{
	struct rt_dict *dict;
	size_t size;
	size_t index;
	size_t i;
	size_t n;

	UNUSED_PARAMETER(env);

	/* Ensures the key string has a cached hash. */
	rt_cache_string_hash(key->val.str);

	/* Follows the forwarding chain to the newest dictionary generation. */
	dict = dict_val->val.dict;
	while (dict->newer != NULL)
		dict = dict->newer;

	/* Probes every slot at most once starting at the hashed index. */
	size = dict->alloc_size;
	index = key->val.str->hash & (uint32_t)(size - 1);
	*ret = false;
	i = index;
	for (n = 0; n < size; n++, i = (i + 1) & ((uint32_t)size - 1)) {
		/* Skips tombstone slots left by erased entries. */
		if (dict->key[i].type == NOCT_VALUE_FLOAT)
			continue;

		/* Stops on an empty slot since the key cannot appear later. */
		if (dict->key[i].type == NOCT_VALUE_INT) {
			/* Key not found. */
			break;
		}

		/* Reports a match when length, hash, and bytes all match. */
		if (dict->key[i].val.str->len == key->val.str->len &&
		    dict->key[i].val.str->hash == key->val.str->hash &&
		    strcmp(dict->key[i].val.str->data, key->val.str->data) == 0) {
			*ret = true;
			break;
		}
	}

	/* Succeeded. */
	return true;
}

/*
 * Reads a dictionary element.
 */
bool
om_read_dict(
	struct rt_env *env,
	struct rt_value *dict_val,
	struct rt_value *key,
	struct rt_value *val)
{
	bool ok;

	/* Ensures the key string has a cached hash. */
	rt_cache_string_hash(key->val.str);

	/* Looks up the key using its cached hash. */
	ok = om_read_dict_with_hash(env,
				    dict_val,
				    key->val.str->data,
				    key->val.str->len,
				    key->val.str->hash,
				    val);
	if (!ok)
		return false;

	/* Succeeded. */
	return true;
}

/*
 * Reads a dictionary element using a precomputed hash.
 */
bool
om_read_dict_with_hash(
	struct rt_env *env,
	struct rt_value *dict_val,
	const char *key,
	size_t key_len,
	uint32_t key_hash,
	struct rt_value *val)
{
	struct rt_dict *dict;
	size_t index;
	size_t i;
	size_t n;
	bool found;

	/* Follows the forwarding chain to the newest dictionary generation. */
	dict = dict_val->val.dict;
	while (dict->newer != NULL)
		dict = dict->newer;

	/* Probes every slot at most once starting at the hashed index. */
	index = key_hash & (uint32_t)(dict->alloc_size - 1);
	found = false;
	i = index;
	for (n = 0;
	     n < dict->alloc_size;
	     n++, i = (i + 1) & ((uint32_t)dict->alloc_size - 1)) {
		/* Skips tombstone slots left by erased entries. */
		if (dict->key[i].type == NOCT_VALUE_FLOAT)
			continue;

		/* Stops on an empty slot since the key cannot appear later. */
		if (dict->key[i].type == NOCT_VALUE_INT) {
			/* Key not found. */
			break;
		}

		/* Copies the value when the key matches. */
		if (dict->key[i].val.str->len == key_len &&
		    dict->key[i].val.str->hash == key_hash &&
		    strcmp(dict->key[i].val.str->data, key) == 0) {
			*val = dict->value[i];
			found = true;
			break;
		}
	}

	/* Reports an error if the key does not exist. */
	if (!found) {
		rt_error(env, N_TR("Dictionary key \"%s\" not found."), key);
		return false;
	}

	/* Succeeded. */
	return true;
}

/*
 * Reads a dictionary element by slot index for traversal.
 */
bool
om_read_dict_index(
	struct rt_env *env,
	struct rt_value *dict_val,
	size_t index,
	struct rt_value *key,
	struct rt_value *val)
{
	struct rt_dict *dict;
	size_t i;
	size_t items;

	/* Follows the forwarding chain to the newest dictionary generation. */
	dict = dict_val->val.dict;
	while (dict->newer != NULL)
		dict = dict->newer;

	/* Rejects an out-of-range traversal index. */
	if (index >= dict->size) {
		rt_error(env, N_TR("Dictionary index %ld is out-of-range."), index);
		return false;
	}

	/* Scans slots until the requested active entry index is reached. */
	items = 0;
	for (i = 0; i < dict->alloc_size; i++) {
		/* Skips empty and tombstone slots. */
		if (dict->key[i].type != NOCT_VALUE_STRING)
			continue;

		/* Captures the matching entry and stops scanning. */
		if (items == index) {
			*val = dict->value[i];
			*key = dict->key[i];
			break;
		}

		items++;
	}

	/* Reports an error if the entry could not be located. */
	if (i == dict->alloc_size) {
		rt_error(env, N_TR("Dictionary index %ld is out-of-range."), index);
		return false;
	}

	/* Succeeded. */
	return true;
}

/*
 * Writes a dictionary element.
 */
bool
om_write_dict(
	struct rt_env *env,
	struct rt_value *dict_val,
	struct rt_value *key,
	struct rt_value *val)
{
	struct rt_dict *frz;
	struct rt_dict *dict;
	size_t new_size;
	size_t index;
	size_t i;
	size_t n;
	bool is_insertion;
	bool found_tombstone;
	bool found_slot;
	size_t first_tombstone_index;
	bool expanded;

	/* Rejects writes to a frozen dictionary. */
	frz = dict_val->val.dict;
	while (frz->newer != NULL)
		frz = frz->newer;
	if (frz->is_frozen) {
		rt_error(env, N_TR("Dictionary is frozen."));
		return false;
	}

	/* Ensures the key string has a cached hash. */
	rt_cache_string_hash(key->val.str);

retry:
	/* Follows the forwarding chain to the newest dictionary generation. */
	dict = dict_val->val.dict;
	while (dict->newer != NULL)
		dict = dict->newer;

	/* Expands the table once load reaches 75%. */
	if (dict->size >= dict->alloc_size / 4 * 3)
		goto expand_phase;

	/* Ensures at least one free slot remains. */
	if (dict->size == dict->alloc_size) {
		assert(NO_SPACE_FOR_DICTIONARY);
		goto expand_phase;
	}

	/* Probes every slot at most once for an existing key or insertion slot. */
	index = key->val.str->hash & (uint32_t)(dict->alloc_size - 1);
	found_tombstone = false;
	found_slot = false;
	is_insertion = false;
	i = index;
	for (n = 0;
	     n < dict->alloc_size;
	     n++, i = (i + 1) & ((uint32_t)dict->alloc_size - 1)) {
		/* Records the first tombstone so a new key can reuse it later. */
		if (dict->key[i].type == NOCT_VALUE_FLOAT) {
			if (!found_tombstone) {
				found_tombstone = true;
				first_tombstone_index = i;
			}

			continue;
		}

		/* Stops on an empty slot and marks this write as an insertion. */
		if (dict->key[i].type == NOCT_VALUE_INT) {
			is_insertion = true;
			found_slot = true;
			break;
		}

		/* Stops on a matching key and marks this write as an update. */
		if (dict->key[i].val.str->len == key->val.str->len &&
		    dict->key[i].val.str->hash == key->val.str->hash &&
		    strcmp(dict->key[i].val.str->data, key->val.str->data) == 0) {
			is_insertion = false;
			found_slot = true;
			break;
		}
	}

	/* Resolves the final target slot, reusing a tombstone only for insertions. */
	if (found_slot && is_insertion && found_tombstone) {
		/*
		 * Insert into the first tombstone slot instead of the empty
		 * slot. (An update of an existing key must not be redirected
		 * to a tombstone; that would duplicate the key.)
		 */
		i = first_tombstone_index;
	} else if (!found_slot) {
		if (found_tombstone) {
			/* Reuses the first tombstone slot for insertion. */
			i = first_tombstone_index;
			is_insertion = true;
		} else {
			/* Expands and retries when the table is completely full. */
			goto expand_phase;
		}
	}

	/* Executes the in-place write. */
	dict->value[i] = *val;
	if (is_insertion) {
		dict->key[i] = *key;
		dict->size++;
	}

	/* Notifies the GC write barrier for the updated value and inserted key. */
	rt_gc_dict_write_barrier(env, dict, val);
	if (is_insertion)
		rt_gc_dict_write_barrier(env, dict, key);

	/* Succeeded. */
	return true;

expand_phase:
	/* Doubles the dictionary capacity and retries the write. */
	new_size = dict->alloc_size * 2;
	expanded = expand_dict(env, dict_val, dict, new_size);
	if (!expanded) {
		rt_out_of_memory(env);
		return false;
	}

	goto retry;
}

/*
 * Writes a dictionary element using a precomputed hash.
 */
bool
om_write_dict_with_hash(
	struct rt_env *env,
	struct rt_value *dict_val,
	const char *key,
	size_t len,
	uint32_t hash,
	struct rt_value *val)
{
	struct rt_value s;
	bool ok;

	/* Pins a local string value for the key. */
	s.type = NOCT_VALUE_INT;
	s.val.i = 0;
	rt_pin_local(env, &s);

	/* Allocates the key string using the precomputed hash. */
	ok = rt_make_string_with_hash(env, &s, key, len, hash);
	if (!ok) {
		rt_unpin_local(env, &s);
		return false;
	}

	/* Writes the entry into the dictionary. */
	ok = om_write_dict(env, dict_val, &s, val);
	if (!ok) {
		rt_unpin_local(env, &s);
		return false;
	}

	/* Unpins the temporary local key value. */
	rt_unpin_local(env, &s);

	/* Succeeded. */
	return true;
}

/*
 * Erases a dictionary entry.
 */
bool
om_erase_dict_entry(
	struct rt_env *env,
	struct rt_value *dict_val,
	struct rt_value *key)
{
	struct rt_dict *frz;
	struct rt_dict *dict;
	size_t index;
	size_t i;
	size_t n;
	bool is_not_found;

	/* Rejects removal from a frozen dictionary. */
	frz = dict_val->val.dict;
	while (frz->newer != NULL)
		frz = frz->newer;
	if (frz->is_frozen) {
		rt_error(env, N_TR("Dictionary is frozen."));
		return false;
	}

	/* Ensures the key string has a cached hash. */
	rt_cache_string_hash(key->val.str);

	/* Follows the forwarding chain to the newest dictionary generation. */
	dict = dict_val->val.dict;
	while (dict->newer != NULL)
		dict = dict->newer;

	/* Probes every slot at most once to locate the entry. */
	index = key->val.str->hash & (uint32_t)(dict->alloc_size - 1);
	is_not_found = true;
	i = index;
	for (n = 0;
	     n < dict->alloc_size;
	     n++, i = (i + 1) & ((uint32_t)dict->alloc_size - 1)) {
		/* Skips tombstone slots left by earlier removals. */
		if (dict->key[i].type == NOCT_VALUE_FLOAT)
			continue;

		/* Stops on an empty slot since the key cannot appear later. */
		if (dict->key[i].type == NOCT_VALUE_INT)
			break;

		/* Marks the matching slot for erasure. */
		if (dict->key[i].val.str->len == key->val.str->len &&
		    dict->key[i].val.str->hash == key->val.str->hash &&
		    strcmp(dict->key[i].val.str->data, key->val.str->data) == 0) {
			is_not_found = false;
			break;
		}
	}

	/* Reports an error if the key was not found. */
	if (is_not_found) {
		rt_error(env, N_TR("Dictionary key \"%s\" not found."), key);
		return false;
	}

	/* Replaces the erased key with a float tombstone and clears the value. */
	dict->key[i].type = NOCT_VALUE_FLOAT;
	dict->key[i].val.f = 0.0f;
	dict->value[i].type = NOCT_VALUE_INT;
	dict->value[i].val.i = 0;
	dict->size--;

	/* Succeeded. */
	return true;
}

/*
 * Makes a shallow copy of a dictionary.
 */
bool
om_copy_dict(
	struct rt_env *env,
	struct rt_value *dst,
	struct rt_value *src)
{
	struct rt_dict *d;
	struct rt_dict *s;
	size_t size;
	size_t i;

	/* Follows the forwarding chain for the source dictionary. */
	s = src->val.dict;
	while (s->newer != NULL)
		s = s->newer;

	/* Allocates the destination dictionary with the source capacity. */
	size = s->alloc_size;
	d = rt_gc_alloc_dict(env, size);
	if (d == NULL) {
		rt_out_of_memory(env);
		return false;
	}

	/* Publishes the destination dictionary value. */
	dst->type = NOCT_VALUE_DICT;
	dst->val.dict = d;

	/* Re-resolves the source dictionary in case GC moved it. */
	s = src->val.dict;
	while (s->newer != NULL)
		s = s->newer;

	/* Copies every active entry and records GC write barriers. */
	for (i = 0; i < size; i++) {
		/*
		 * Keeps tombstones, because an entry stays at its source slot
		 * and may be reachable only by probing past an erased one.
		 */
		if (s->key[i].type == NOCT_VALUE_FLOAT) {
			d->key[i].type = NOCT_VALUE_FLOAT;
			d->key[i].val.f = 0.0f;
			continue;
		}

		/* Skips empty slots. */
		if (s->key[i].type != NOCT_VALUE_STRING)
			continue;

		/* Copies one key-value pair into the destination dictionary. */
		d->key[i] = s->key[i];
		d->value[i] = s->value[i];
		d->size++;

		/* Notifies the GC write barrier for the copied key and value. */
		rt_gc_dict_write_barrier(env, d, &d->key[i]);
		rt_gc_dict_write_barrier(env, d, &d->value[i]);
	}

	/* Succeeded. */
	return true;
}

/*
 * Merges two dictionaries.
 */
bool
om_merge_dict(
	struct rt_env *env,
	struct rt_value *dst,
	struct rt_value *src1,
	struct rt_value *src2)
{
	struct rt_dict *d;
	struct rt_dict *s1;
	struct rt_dict *s2;
	struct rt_dict *sn;
	size_t src1_size;
	size_t src2_size;
	size_t dst_size;
	size_t i;
	size_t j;
	size_t k;
	size_t index;
	bool is_insert;

	/* Follows the forwarding chains for both source dictionaries. */
	s1 = src1->val.dict;
	while (s1->newer != NULL)
		s1 = s1->newer;
	s2 = src2->val.dict;
	while (s2->newer != NULL)
		s2 = s2->newer;

	/*
	 * All entries may be distinct, so reserve for src1_size + src2_size
	 * entries and keep the load factor under 75%.
	 */
	src1_size = s1->size;
	src2_size = s2->size;
	dst_size = 1;
	while (dst_size - dst_size / 4 < src1_size + src2_size) {
		/* Refuses a capacity that would overflow size_t. */
		if (dst_size > SIZE_MAX / 2) {
			rt_out_of_memory(env);
			return false;
		}

		dst_size *= 2;
	}

	/* Allocates the destination dictionary. */
	d = rt_gc_alloc_dict(env, dst_size);
	if (d == NULL) {
		rt_out_of_memory(env);
		return false;
	}

	/* Publishes the destination dictionary value. */
	dst->type = NOCT_VALUE_DICT;
	dst->val.dict = d;

	/* Re-resolves both source dictionaries in case GC moved them. */
	s1 = src1->val.dict;
	while (s1->newer != NULL)
		s1 = s1->newer;
	s2 = src2->val.dict;
	while (s2->newer != NULL)
		s2 = s2->newer;

	/* Copies entries from src1 then src2, letting src2 overwrite duplicates. */
	for (i = 0; i < 2; i++) {
		/* Selects the source dictionary for this pass. */
		if (i == 0)
			sn = s1;
		else
			sn = s2;

		/* Inserts every active entry from the selected source dictionary. */
		for (j = 0; j < sn->alloc_size; j++) {
			/* Skips empty and tombstone slots. */
			if (sn->key[j].type != NOCT_VALUE_STRING)
				continue;

			/* Finds either an empty slot or an existing matching key. */
			is_insert = true;
			index = sn->key[j].val.str->hash & (uint32_t)(d->alloc_size - 1);
			for (k = index;
			     k != ((index - 1 + d->alloc_size) & (d->alloc_size - 1));
			     k = (k + 1) & ((uint32_t)d->alloc_size - 1)) {
				/* Stops on an empty slot for insertion. */
				if (d->key[k].type != NOCT_VALUE_STRING)
					break;

				/* Reuses the slot when the key already exists. */
				if (d->key[k].val.str->len == sn->key[j].val.str->len &&
				    d->key[k].val.str->hash == sn->key[j].val.str->hash &&
				    strcmp(d->key[k].val.str->data, sn->key[j].val.str->data) == 0) {
					is_insert = false;
					break;
				}
			}

			/* Writes the value and inserts the key if new. */
			d->value[k] = sn->value[j];
			if (is_insert) {
				d->key[k] = sn->key[j];
				d->size++;
			}

			/* Notifies the GC write barrier for the written key and value. */
			rt_gc_dict_write_barrier(env, d, &d->key[k]);
			rt_gc_dict_write_barrier(env, d, &d->value[k]);
		}
	}

	/* Succeeded. */
	return true;
}

/*
 * ===========================================================================
 *  Identity
 * ===========================================================================
 */

/*
 * Checks whether two values of a reference type refer to the same object.
 *
 * An array or dictionary that has grown is a chain of generations, and two
 * references to it may hold the addresses of different ones.  A chain never
 * branches, so both refer to the same object exactly when the newest
 * generation of one is reached from the other.
 */
bool
om_is_same_object(
	struct rt_env *env,
	struct rt_value *a,
	struct rt_value *b)
{
	struct rt_array *arr_end;
	struct rt_array *arr;
	struct rt_dict *dict_end;
	struct rt_dict *dict;

	UNUSED_PARAMETER(env);

	/* Compares the types first, and then the addresses themselves. */
	if (a->type != b->type)
		return false;
	if (a->val.obj == b->val.obj)
		return true;

	/* Looks for the newest generation of a container in the other chain. */
	if (a->type == NOCT_VALUE_ARRAY) {
		arr_end = a->val.arr;
		while (arr_end->newer != NULL)
			arr_end = arr_end->newer;

		arr = b->val.arr;
		while (arr != NULL && arr != arr_end)
			arr = arr->newer;

		return arr != NULL;
	} else if (a->type == NOCT_VALUE_DICT) {
		dict_end = a->val.dict;
		while (dict_end->newer != NULL)
			dict_end = dict_end->newer;

		dict = b->val.dict;
		while (dict != NULL && dict != dict_end)
			dict = dict->newer;

		return dict != NULL;
	}

	/* Reports that other objects have a single address. */
	return false;
}

/*
 * ===========================================================================
 *  GC
 * ===========================================================================
 */

/*
 * Enters a GC execution.
 */
bool
om_enter_gc(
	struct rt_env *env,
	int gc_level)
{
	UNUSED_PARAMETER(gc_level);

	/*
	 * Increments the active-GC counter so nested or observing code
	 * knows a collection is currently in progress.
	 */
	env->vm->gc_in_progress_counter++;

	/* Succeeded. */
	return true;
}

/*
 * Leaves a GC execution.
 */
void
om_leave_gc(
	struct rt_env *env)
{
	/* Decrements the active-GC counter as collection finishes. */
	env->vm->gc_in_progress_counter--;
}

/*
 * ===========================================================================
 *  Safepoint
 * ===========================================================================
 */

/*
 * Marks a safepoint.
 */
void
om_safepoint(
	struct rt_env *env)
{
	UNUSED_PARAMETER(env);
}

/*
 * ===========================================================================
 *  Other
 * ===========================================================================
 */

/*
 * Initializes an environment for thread creation.
 */
void
om_init_env(
	struct rt_env *env)
{
	UNUSED_PARAMETER(env);
}

/*
 * Enters a blocking native region. (No-op in the single-threaded model.)
 */
void
om_enter_blocking(
	struct rt_env *env)
{
	UNUSED_PARAMETER(env);
}

/*
 * Leaves a blocking native region. (No-op in the single-threaded model.)
 */
void
om_leave_blocking(
	struct rt_env *env)
{
	UNUSED_PARAMETER(env);
}

/*
 * Freezes a dictionary to make it read-only.
 */
bool
om_freeze_dict(
	struct rt_env *env,
	struct rt_value *dict_val)
{
	struct rt_dict *dict;

	UNUSED_PARAMETER(env);

	/* Follows the forwarding chain to the newest dictionary generation. */
	dict = dict_val->val.dict;
	while (dict->newer != NULL)
		dict = dict->newer;

	/* Marks the dictionary as frozen so subsequent writes are rejected. */
	dict->is_frozen = true;

	/* Succeeded. */
	return true;
}

/*
 * ===========================================================================
 *  Static Helpers
 * ===========================================================================
 */

/* Expands an array to a new allocation size. */
static INLINE bool
expand_array(
	struct rt_env *env,
	struct rt_value *arr_val,
	struct rt_array *arr,
	size_t new_alloc_size)
{
	struct rt_array *new_arr;
	size_t copy_size;
	size_t i;

	/* Allocates the new backing array. */
	new_arr = rt_gc_alloc_array(env, new_alloc_size);
	if (new_arr == NULL) {
		rt_out_of_memory(env);
		return false;
	}

	/* Re-resolves the newest array generation in case GC moved it. */
	arr = arr_val->val.arr;
	while (arr->newer != NULL)
		arr = arr->newer;

	/* Determines how many existing elements fit in the new allocation. */
	if (new_alloc_size < arr->size)
		copy_size = new_alloc_size;
	else
		copy_size = arr->size;

	/* Copies existing elements and records GC write barriers. */
	for (i = 0; i < copy_size; i++) {
		/* Copies one element into the new array. */
		new_arr->table[i] = arr->table[i];
		new_arr->size++;

		/* Notifies the GC write barrier for the copied slot. */
		rt_gc_array_write_barrier(env, new_arr, i, &new_arr->table[i]);
	}

	/* Links the new array generation onto the forwarding chain. */
	arr->newer = new_arr;

	/* Records an old generation in tenure, whose link the GC updates. */
	rt_gc_newer_write_barrier(env, &arr->head);

	/* Succeeded. */
	return true;
}

/* Expands and rehashes a dictionary to a new allocation size. */
static INLINE bool
expand_dict(
	struct rt_env *env,
	struct rt_value *dict_val,
	struct rt_dict *dict,
	size_t size)
{
	struct rt_dict *new_dict;
	size_t old_alloc_size;
	size_t i;
	size_t j;
	size_t index;

	/* Allocates the new dictionary backing table. */
	new_dict = rt_gc_alloc_dict(env, size);
	if (new_dict == NULL) {
		rt_out_of_memory(env);
		return false;
	}

	/* Re-resolves the newest dictionary generation in case GC moved it. */
	dict = dict_val->val.dict;
	while (dict->newer != NULL)
		dict = dict->newer;

	/* Rehashes all active entries into the new dictionary. */
	old_alloc_size = dict->alloc_size;
	for (i = 0; i < old_alloc_size; i++) {
		/* Skips empty slots. */
		if (dict->key[i].type == NOCT_VALUE_INT)
			continue;

		/* Skips tombstone slots left by erased entries. */
		if (dict->key[i].type == NOCT_VALUE_FLOAT)
			continue;

		/* Probes for the first empty slot in the new table. */
		index = rt_string_hash(dict->key[i].val.str->data) & ((uint32_t)new_dict->alloc_size - 1);
		for (j = index;
		     j != ((index - 1 + new_dict->alloc_size) & (new_dict->alloc_size - 1));
		     j = (j + 1) & ((uint32_t)new_dict->alloc_size - 1)) {
			/* Inserts the entry into the empty slot. */
			if (new_dict->key[j].type == NOCT_VALUE_INT) {
				new_dict->key[j] = dict->key[i];
				new_dict->value[j] = dict->value[i];

				/* Notifies the GC write barrier for the rehashed entry. */
				rt_gc_dict_write_barrier(env, new_dict, &new_dict->key[j]);
				rt_gc_dict_write_barrier(env, new_dict, &new_dict->value[j]);

				break;
			}
		}
	}

	/* Preserves the active entry count and handle metadata. */
	new_dict->size = dict->size;

	/*
	 * Carry over the native pointer: a handle dictionary must keep
	 * its control block across an expansion.
	 */
	new_dict->native_pointer = dict->native_pointer;
	new_dict->native_finalizer = dict->native_finalizer;
	new_dict->is_frozen = dict->is_frozen;

	/* Links the new dictionary generation and clears old handle ownership. */
	dict->newer = new_dict;
	dict->native_pointer = NULL;
	dict->native_finalizer = NULL;

	/* Records an old generation in tenure, whose link the GC updates. */
	rt_gc_newer_write_barrier(env, &dict->head);

	/* Succeeded. */
	return true;
}
