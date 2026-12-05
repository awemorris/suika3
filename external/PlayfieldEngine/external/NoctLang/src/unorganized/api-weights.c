/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * Immutable NWT1 model-weight reader.
 */

#include <noct/noct.h>
#include "runtime.h"
#include "objectmodel.h"
#include "sha256.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WEIGHTS_HANDLE_MAGIC 0x4e575431U
#define NWT1_HEADER_SIZE 104U
#define NWT1_DTYPE_FLOAT32 1U

/*
 * Parsed directory entry for one NWT1 tensor.
 *
 * Holds the validated tensor name, shape, and byte range within the payload
 * section. Owned by struct weights_handle until the handle is closed or GC'd.
 */
struct nwt1_entry {
	char *name;
	uint8_t rank;
	uint64_t dimension[8];
	uint64_t payload_offset;
	uint64_t byte_length;
};

/*
 * Open NWT1 weight-pack handle exposed to Noct scripts as a frozen dict.
 *
 * Keeps the underlying FILE stream and parsed tensor directory alive until
 * explicitly closed via Weights.close() or finalized by the GC.
 */
struct weights_handle {
	uint32_t magic;
	struct rt_vm *owner;
	FILE *file;
	bool closed;
	uint64_t payload_start;
	uint64_t payload_bytes;
	uint32_t entry_count;
	uint32_t initialized_count;
	struct nwt1_entry *entry;
};

static uint16_t read_u16le(const uint8_t *p);
static uint32_t read_u32le(const uint8_t *p);
static uint64_t read_u64le(const uint8_t *p);
static bool add_u64(uint64_t a, uint64_t b, uint64_t *result);
static bool align_u64(uint64_t value, uint64_t alignment, uint64_t *result);
static bool seek_file(FILE *file, uint64_t offset);
static bool read_exact(FILE *file, void *buffer, size_t size);
static bool valid_lower_hex_sha256(const char *text);
static bool valid_utf8_name(const uint8_t *s, size_t size);
static bool hash_file(FILE *file, uint64_t offset, uint64_t size, uint8_t digest[32]);
static bool zero_range(FILE *file, uint64_t offset, uint64_t size);
static void weights_close_contents(struct weights_handle *handle);
static void weights_finalizer(void *native_pointer);
static bool get_weights_handle(NoctEnv *env, NoctValue *value, struct weights_handle **result, bool allow_closed);
static int compare_entry_offset(const void *left, const void *right);
static bool parse_directory(NoctEnv *env, struct weights_handle *handle, uint64_t directory_bytes);
static bool validate_payload_layout(NoctEnv *env, struct weights_handle *handle);
static bool parse_nwt1(NoctEnv *env, struct weights_handle *handle, uint64_t file_size);
static bool cfunc_Weights_open(NoctEnv *env);
static bool get_index_arg(NoctEnv *env, NoctValue *value, size_t *index);
static bool shape_matches(NoctEnv *env, NoctValue *shape, const struct nwt1_entry *entry);
static bool cfunc_Weights_loadFloat32(NoctEnv *env);
static bool cfunc_Weights_close(NoctEnv *env);

/*
 * Registers the Weights FFI package in the Noct environment.
 *
 * Creates and freezes the global Weights dictionary with open, loadFloat32,
 * and close methods.
 */
bool
noct_register_api_weights(
	NoctEnv *env)
{
	static const char *open_param[] = {"path", "expectedPackSha256"};
	static const char *load_param[] = {"handle", "entryIndex", "expectedName", "expectedShape"};
	static const char *close_param[] = {"handle"};
	NoctValue package;
	NoctValue function;
	bool ok;

	/* Create the Weights package dictionary. */
	ok = noct_make_empty_dict(env, &package);
	if (!ok)
		return false;

	/* Register and bind Weights.open. */
	ok = noct_register_cfunc(env, "Weights.open", 2, open_param, cfunc_Weights_open, NULL);
	if (!ok)
		return false;

	ok = noct_get_global(env, "Weights.open", &function);
	if (!ok)
		return false;

	ok = noct_set_dict_elem_cstr(env, &package, "open", &function);
	if (!ok)
		return false;

	/* Register and bind Weights.loadFloat32. */
	ok = noct_register_cfunc(env, "Weights.loadFloat32", 4, load_param, cfunc_Weights_loadFloat32, NULL);
	if (!ok)
		return false;

	ok = noct_get_global(env, "Weights.loadFloat32", &function);
	if (!ok)
		return false;

	ok = noct_set_dict_elem_cstr(env, &package, "loadFloat32", &function);
	if (!ok)
		return false;

	/* Register and bind Weights.close. */
	ok = noct_register_cfunc(env, "Weights.close", 1, close_param, cfunc_Weights_close, NULL);
	if (!ok)
		return false;

	ok = noct_get_global(env, "Weights.close", &function);
	if (!ok)
		return false;

	ok = noct_set_dict_elem_cstr(env, &package, "close", &function);
	if (!ok)
		return false;

	/* Freeze the package dictionary and publish it as the global Weights object. */
	ok = om_freeze_dict(env, &package);
	if (!ok)
		return false;

	ok = noct_set_global(env, "Weights", &package);
	if (!ok)
		return false;

	/* Succeeded: Weights package is registered. */
	return true;
}

/* Decodes a little-endian 16-bit unsigned integer from two bytes. */
static uint16_t
read_u16le(
	const uint8_t *p)
{
	uint16_t result;

	/* Assemble the two bytes in little-endian order. */
	result = (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));

	/* Succeeded: returns the decoded 16-bit value. */
	return result;
}

/* Decodes a little-endian 32-bit unsigned integer from four bytes. */
static uint32_t
read_u32le(
	const uint8_t *p)
{
	uint32_t result;

	/* Assemble the four bytes in little-endian order. */
	result = (uint32_t)p[0] |
		 ((uint32_t)p[1] << 8) |
		 ((uint32_t)p[2] << 16) |
		 ((uint32_t)p[3] << 24);

	/* Succeeded: returns the decoded 32-bit value. */
	return result;
}

/* Decodes a little-endian 64-bit unsigned integer from eight bytes. */
static uint64_t
read_u64le(
	const uint8_t *p)
{
	uint64_t value;
	int i;

	/* Assemble the eight bytes in little-endian order. */
	value = 0;
	for (i = 0; i < 8; i++)
		value |= (uint64_t)p[i] << (i * 8);

	/* Succeeded: returns the decoded 64-bit value. */
	return value;
}

/* Adds two 64-bit unsigned integers, failing on overflow. */
static bool
add_u64(
	uint64_t a,
	uint64_t b,
	uint64_t *result)
{
	/* Reject sums that would wrap around UINT64_MAX. */
	if (a > UINT64_MAX - b)
		return false;

	/* Store the non-overflowing sum. */
	*result = a + b;

	/* Succeeded: addition did not overflow. */
	return true;
}

/* Rounds a 64-bit unsigned value up to the next multiple of alignment. */
static bool
align_u64(
	uint64_t value,
	uint64_t alignment,
	uint64_t *result)
{
	uint64_t remainder;
	uint64_t addition;
	bool ok;

	/* Compute the padding needed to reach the alignment boundary. */
	remainder = value % alignment;
	if (remainder == 0) {
		addition = 0;
	} else {
		addition = alignment - remainder;
	}

	/* Add the alignment padding with overflow checking. */
	ok = add_u64(value, addition, result);
	if (!ok)
		return false;

	/* Succeeded: aligned value stored. */
	return true;
}

/* Seeks a stdio stream to an unsigned 64-bit byte offset. */
static bool
seek_file(
	FILE *file,
	uint64_t offset)
{
	int rc;

	/* Reject offsets that cannot be represented as long for fseek(). */
	if (offset > (uint64_t)LONG_MAX)
		return false;

	/* Reposition the file stream to the requested offset. */
	rc = fseek(file, (long)offset, SEEK_SET);
	if (rc != 0)
		return false;

	/* Succeeded: stream positioned at offset. */
	return true;
}

/* Reads exactly size bytes from a stdio stream. */
static bool
read_exact(
	FILE *file,
	void *buffer,
	size_t size)
{
	size_t nread;

	/* A zero-byte read succeeds without touching the stream. */
	if (size == 0)
		return true;

	/* Read the requested byte count and verify no short read occurred. */
	nread = fread(buffer, 1, size, file);
	if (nread != size)
		return false;

	/* Succeeded: all requested bytes were read. */
	return true;
}

/* Validates that text is a 64-character lowercase hexadecimal SHA-256 string. */
static bool
valid_lower_hex_sha256(
	const char *text)
{
	size_t len;
	size_t i;

	/* Require exact 64-character SHA-256 hex length. */
	len = strlen(text);
	if (len != 64)
		return false;

	/* Verify every character is a lowercase hexadecimal digit. */
	for (i = 0; i < 64; i++) {
		if (!((text[i] >= '0' && text[i] <= '9') ||
		      (text[i] >= 'a' && text[i] <= 'f')))
			return false;
	}

	/* Succeeded: valid lowercase hex SHA-256 string. */
	return true;
}

/* Validates that a byte slice is well-formed UTF-8 without embedded NUL bytes. */
static bool
valid_utf8_name(
	const uint8_t *s,
	size_t size)
{
	size_t i;
	size_t needed;
	uint32_t cp;
	uint32_t min;
	uint8_t c;

	/* Decode and validate each UTF-8 codepoint in the slice. */
	i = 0;
	while (i < size) {
		c = s[i++];
		if (c == 0)
			return false;
		if (c < 0x80)
			continue;
		if ((c & 0xe0U) == 0xc0U) {
			needed = 1;
			cp = c & 0x1fU;
			min = 0x80U;
		} else if ((c & 0xf0U) == 0xe0U) {
			needed = 2;
			cp = c & 0x0fU;
			min = 0x800U;
		} else if ((c & 0xf8U) == 0xf0U) {
			needed = 3;
			cp = c & 0x07U;
			min = 0x10000U;
		} else {
			return false;
		}
		if (needed > size - i)
			return false;
		while (needed-- != 0) {
			c = s[i++];
			if ((c & 0xc0U) != 0x80U)
				return false;
			cp = (cp << 6) | (c & 0x3fU);
		}
		if (cp < min || cp > 0x10ffffU || (cp >= 0xd800U && cp <= 0xdfffU))
			return false;
	}

	/* Succeeded: valid NUL-free UTF-8 name. */
	return true;
}

/* Computes the SHA-256 digest of a byte range in an open file. */
static bool
hash_file(
	FILE *file,
	uint64_t offset,
	uint64_t size,
	uint8_t digest[32])
{
	struct noct_sha256 ctx;
	uint8_t buffer[8192];
	uint64_t remaining;
	size_t chunk;
	bool ok;

	/* Seek to the start of the byte range to hash. */
	ok = seek_file(file, offset);
	if (!ok)
		return false;

	/* Stream the range through SHA-256 in bounded chunks. */
	noct_sha256_init(&ctx);
	remaining = size;
	while (remaining != 0) {
		if (remaining > sizeof(buffer)) {
			chunk = sizeof(buffer);
		} else {
			chunk = (size_t)remaining;
		}
		ok = read_exact(file, buffer, chunk);
		if (!ok)
			return false;
		noct_sha256_update(&ctx, buffer, chunk);
		remaining -= chunk;
	}

	/* Finalize the 32-byte digest. */
	noct_sha256_final(&ctx, digest);

	/* Succeeded: file range hashed. */
	return true;
}

/* Verifies that a byte range in an open file consists entirely of zero bytes. */
static bool
zero_range(
	FILE *file,
	uint64_t offset,
	uint64_t size)
{
	uint8_t buffer[4096];
	uint64_t remaining;
	size_t chunk;
	size_t i;
	bool ok;

	/* Seek to the start of the padding range. */
	ok = seek_file(file, offset);
	if (!ok)
		return false;

	/* Scan the range in chunks and reject any non-zero byte. */
	remaining = size;
	while (remaining != 0) {
		if (remaining > sizeof(buffer)) {
			chunk = sizeof(buffer);
		} else {
			chunk = (size_t)remaining;
		}
		ok = read_exact(file, buffer, chunk);
		if (!ok)
			return false;
		for (i = 0; i < chunk; i++) {
			if (buffer[i] != 0)
				return false;
		}
		remaining -= chunk;
	}

	/* Succeeded: entire range is zero-filled. */
	return true;
}

/* Releases the open file and parsed entry array owned by a weights handle. */
static void
weights_close_contents(
	struct weights_handle *handle)
{
	uint32_t i;

	/* Idempotently return if the handle was already closed. */
	if (handle->closed)
		return;

	/* Close the underlying file stream if open. */
	if (handle->file != NULL)
		(void)fclose(handle->file);
	handle->file = NULL;

	/* Free each initialized entry name string. */
	if (handle->entry != NULL) {
		for (i = 0; i < handle->initialized_count; i++)
			noct_free(handle->entry[i].name);
	}

	/* Free the entry table and mark the handle closed. */
	noct_free(handle->entry);
	handle->entry = NULL;
	handle->entry_count = 0;
	handle->initialized_count = 0;
	handle->closed = true;
}

/* GC finalizer for weights_handle native pointers. */
static void
weights_finalizer(
	void *native_pointer)
{
	struct weights_handle *handle;

	/* Ignore null native pointers. */
	handle = (struct weights_handle *)native_pointer;
	if (handle == NULL)
		return;

	/* Close handle contents and clear the magic tag before freeing. */
	if (handle->magic == WEIGHTS_HANDLE_MAGIC) {
		weights_close_contents(handle);
		handle->magic = 0;
	}

	/* Free the handle structure itself. */
	noct_free(handle);
}

/* Extracts and validates a weights_handle from a Noct dictionary value. */
static bool
get_weights_handle(
	NoctEnv *env,
	NoctValue *value,
	struct weights_handle **result,
	bool allow_closed)
{
	void *native_pointer;
	void (*finalizer)(void *);
	struct weights_handle *handle;
	bool ok;

	/* Retrieve the native pointer and finalizer from the dictionary. */
	ok = noct_get_dict_native_pointer(env, value, &native_pointer, &finalizer);
	if (!ok)
		return false;

	/* Verify that the dictionary holds a weights_handle. */
	if (finalizer != weights_finalizer || native_pointer == NULL) {
		noct_error(env, "Weights handle kind mismatch.");
		return false;
	}

	/* Verify the handle magic tag, owning VM, and open state. */
	handle = (struct weights_handle *)native_pointer;
	if (handle->magic != WEIGHTS_HANDLE_MAGIC) {
		noct_error(env, "Weights handle is invalid.");
		return false;
	}
	if (handle->owner != env->vm) {
		noct_error(env, "Weights handle belongs to a different VM.");
		return false;
	}
	if (!allow_closed && handle->closed) {
		noct_error(env, "Weights handle is closed.");
		return false;
	}

	/* Return the validated handle. */
	*result = handle;

	/* Succeeded: valid weights handle extracted. */
	return true;
}

/* qsort comparator ordering nwt1_entry pointers by payload_offset. */
static int
compare_entry_offset(
	const void *left,
	const void *right)
{
	const struct nwt1_entry *const *a;
	const struct nwt1_entry *const *b;

	a = (const struct nwt1_entry *const *)left;
	b = (const struct nwt1_entry *const *)right;

	/* Compare payload offsets without subtraction overflow. */
	if ((*a)->payload_offset < (*b)->payload_offset)
		return -1;
	if ((*a)->payload_offset > (*b)->payload_offset)
		return 1;

	/* Succeeded: entries share the same payload offset. */
	return 0;
}

/* Parses and validates all tensor entries in the NWT1 directory section. */
static bool
parse_directory(
	NoctEnv *env,
	struct weights_handle *handle,
	uint64_t directory_bytes)
{
	uint64_t consumed;
	uint64_t remaining;
	uint64_t expected_size;
	uint64_t product;
	uint64_t end;
	uint32_t i;
	uint32_t j;
	uint32_t entry_bytes;
	uint32_t flags;
	uint16_t name_bytes;
	uint8_t size_bytes[4];
	uint8_t *buffer;
	size_t base_size;
	size_t k;
	struct nwt1_entry *entry;
	int cmp;
	bool ok;

	/* Walk each directory record sequentially until entry_count entries are parsed. */
	consumed = 0;
	for (i = 0; i < handle->entry_count; i++) {
		remaining = directory_bytes - consumed;
		if (remaining < 4) {
			noct_error(env, "NWT1 directory is truncated.");
			return false;
		}

		ok = read_exact(handle->file, size_bytes, 4);
		if (!ok) {
			noct_error(env, "NWT1 directory is truncated.");
			return false;
		}

		entry_bytes = read_u32le(size_bytes);
		if (entry_bytes < 40 || (entry_bytes & 7U) != 0 || (uint64_t)entry_bytes > remaining) {
			noct_error(env, "NWT1 entry size is invalid.");
			return false;
		}

		buffer = noct_malloc(entry_bytes);
		if (buffer == NULL) {
			noct_error(env, "Out of memory.");
			return false;
		}

		memcpy(buffer, size_bytes, 4);
		ok = read_exact(handle->file, buffer + 4, entry_bytes - 4);
		if (!ok) {
			noct_free(buffer);
			noct_error(env, "NWT1 directory is truncated.");
			return false;
		}

		name_bytes = read_u16le(buffer + 4);
		flags = read_u32le(buffer + 8);
		entry = &handle->entry[i];
		entry->rank = buffer[7];
		entry->payload_offset = read_u64le(buffer + 12);
		entry->byte_length = read_u64le(buffer + 20);
		if (name_bytes == 0 ||
		    buffer[6] != NWT1_DTYPE_FLOAT32 ||
		    entry->rank == 0 ||
		    entry->rank > 8 ||
		    flags != 0) {
			noct_free(buffer);
			noct_error(env, "NWT1 entry metadata is invalid.");
			return false;
		}

		base_size = 28 + (size_t)entry->rank * 8 + name_bytes;
		expected_size = (uint64_t)((base_size + 7) & ~(size_t)7);
		if (expected_size != entry_bytes) {
			noct_free(buffer);
			noct_error(env, "NWT1 entry length is not canonical.");
			return false;
		}

		product = 1;
		for (j = 0; j < entry->rank; j++) {
			entry->dimension[j] = read_u64le(buffer + 28 + (size_t)j * 8);
			if (entry->dimension[j] == 0 ||
			    product > (uint64_t)INT_MAX / entry->dimension[j]) {
				noct_free(buffer);
				noct_error(env, "NWT1 tensor shape is out-of-range.");
				return false;
			}
			product *= entry->dimension[j];
		}

		if (product > UINT64_MAX / 4 ||
		    entry->byte_length != product * 4 ||
		    (entry->payload_offset & 63U) != 0) {
			noct_free(buffer);
			noct_error(env, "NWT1 tensor payload range is invalid.");
			return false;
		}

		ok = add_u64(entry->payload_offset, entry->byte_length, &end);
		if (!ok || end > handle->payload_bytes) {
			noct_free(buffer);
			noct_error(env, "NWT1 tensor payload range is invalid.");
			return false;
		}

		ok = valid_utf8_name(buffer + 28 + (size_t)entry->rank * 8, name_bytes);
		if (!ok) {
			noct_free(buffer);
			noct_error(env, "NWT1 tensor name is not valid UTF-8.");
			return false;
		}

		entry->name = noct_malloc((size_t)name_bytes + 1);
		if (entry->name == NULL) {
			noct_free(buffer);
			noct_error(env, "Out of memory.");
			return false;
		}

		memcpy(entry->name, buffer + 28 + (size_t)entry->rank * 8, name_bytes);
		entry->name[name_bytes] = '\0';

		/* Track how many entry names are allocated so close cleans up partial parses. */
		handle->initialized_count = i + 1;

		if (i != 0) {
			cmp = strcmp(handle->entry[i - 1].name, entry->name);
			if (cmp >= 0) {
				noct_free(buffer);
				noct_error(env, "NWT1 tensor names are duplicate or out-of-order.");
				return false;
			}
		}

		for (k = base_size; k < entry_bytes; k++) {
			if (buffer[k] != 0) {
				noct_free(buffer);
				noct_error(env, "NWT1 entry padding is not zero.");
				return false;
			}
		}

		noct_free(buffer);
		consumed += entry_bytes;
	}

	/* Verify the directory records consumed the exact directory byte count. */
	if (consumed != directory_bytes) {
		noct_error(env, "NWT1 directory byte count is inconsistent.");
		return false;
	}

	/* Succeeded: all directory entries parsed and validated. */
	return true;
}

/* Verifies that tensor payloads do not overlap and all gaps are zero-filled. */
static bool
validate_payload_layout(
	NoctEnv *env,
	struct weights_handle *handle)
{
	struct nwt1_entry **sorted;
	uint64_t cursor;
	uint64_t end;
	uint32_t i;
	bool ok;

	/* When there are no tensors, the entire payload section must be zero. */
	if (handle->entry_count == 0) {
		ok = zero_range(handle->file, handle->payload_start, handle->payload_bytes);
		if (!ok)
			return false;

		/* Succeeded: empty payload section is zero-filled. */
		return true;
	}

	/* Guard against size_t multiplication overflow for the pointer table. */
	if (sizeof(*sorted) > SIZE_MAX / (size_t)handle->entry_count) {
		noct_error(env, "NWT1 entry table is too large.");
		return false;
	}

	/* Allocate and sort an index of entries by payload offset. */
	sorted = noct_malloc((size_t)handle->entry_count * sizeof(*sorted));
	if (sorted == NULL) {
		noct_error(env, "Out of memory.");
		return false;
	}

	for (i = 0; i < handle->entry_count; i++)
		sorted[i] = &handle->entry[i];

	qsort(sorted, handle->entry_count, sizeof(*sorted), compare_entry_offset);

	/* Check every gap between sorted payloads for overlap and non-zero padding. */
	cursor = 0;
	for (i = 0; i < handle->entry_count; i++) {
		if (sorted[i]->payload_offset < cursor) {
			noct_free(sorted);
			noct_error(env, "NWT1 tensor payloads overlap.");
			return false;
		}

		ok = zero_range(handle->file,
				handle->payload_start + cursor,
				sorted[i]->payload_offset - cursor);
		if (!ok) {
			noct_free(sorted);
			noct_error(env, "NWT1 payload padding is not zero.");
			return false;
		}

		end = sorted[i]->payload_offset + sorted[i]->byte_length;
		cursor = end;
	}

	/* Verify trailing padding after the last tensor payload is zero. */
	ok = zero_range(handle->file,
			handle->payload_start + cursor,
			handle->payload_bytes - cursor);
	if (!ok) {
		noct_free(sorted);
		noct_error(env, "NWT1 payload padding is not zero.");
		return false;
	}

	/* Free the temporary sorted pointer table. */
	noct_free(sorted);

	/* Succeeded: payload layout has no overlaps or non-zero gaps. */
	return true;
}

/* Parses and validates an NWT1 file header, directory, and payload integrity. */
static bool
parse_nwt1(
	NoctEnv *env,
	struct weights_handle *handle,
	uint64_t file_size)
{
	uint8_t header[NWT1_HEADER_SIZE];
	uint8_t digest[32];
	uint16_t major;
	uint16_t minor;
	uint32_t header_bytes;
	uint32_t flags;
	uint64_t directory_bytes;
	uint64_t sections_end;
	uint64_t directory_end;
	int cmp;
	bool ok;

	/* Seek to the file start and read the fixed-size NWT1 header. */
	ok = seek_file(handle->file, 0);
	if (!ok) {
		noct_error(env, "NWT1 header is truncated.");
		return false;
	}

	ok = read_exact(handle->file, header, sizeof(header));
	if (!ok) {
		noct_error(env, "NWT1 header is truncated.");
		return false;
	}

	/* Verify the 8-byte NWT1 magic signature. */
	cmp = memcmp(header, "NOCTWGT\0", 8);
	if (cmp != 0) {
		noct_error(env, "NWT1 magic is invalid.");
		return false;
	}

	/* Decode header fields and validate format version and reserved flags. */
	major = read_u16le(header + 8);
	minor = read_u16le(header + 10);
	header_bytes = read_u32le(header + 12);
	flags = read_u32le(header + 16);
	handle->entry_count = read_u32le(header + 20);
	directory_bytes = read_u64le(header + 24);
	handle->payload_bytes = read_u64le(header + 32);
	if (major != 1 || minor != 0 || header_bytes != NWT1_HEADER_SIZE || flags != 0) {
		noct_error(env, "NWT1 header version or reserved fields are invalid.");
		return false;
	}

	/* Compute and validate section offsets against the total file size. */
	ok = add_u64(header_bytes, directory_bytes, &directory_end);
	if (!ok) {
		noct_error(env, "NWT1 section sizes are invalid.");
		return false;
	}

	ok = align_u64(directory_end, 64, &handle->payload_start);
	if (!ok) {
		noct_error(env, "NWT1 section sizes are invalid.");
		return false;
	}

	ok = add_u64(handle->payload_start, handle->payload_bytes, &sections_end);
	if (!ok || sections_end != file_size || handle->payload_start > (uint64_t)LONG_MAX) {
		noct_error(env, "NWT1 section sizes are invalid.");
		return false;
	}

	/* Ensure entry_count is plausible for the directory size and host size_t. */
	if ((uint64_t)handle->entry_count > directory_bytes / 40U) {
		noct_error(env, "NWT1 entry count exceeds the directory size.");
		return false;
	}

	if (handle->entry_count != 0 &&
	    sizeof(*handle->entry) > SIZE_MAX / (size_t)handle->entry_count) {
		noct_error(env, "NWT1 entry count is too large.");
		return false;
	}

	/* Allocate the tensor entry table when the pack is non-empty. */
	if (handle->entry_count != 0) {
		handle->entry = noct_calloc(handle->entry_count, sizeof(*handle->entry));
		if (handle->entry == NULL) {
			noct_error(env, "Out of memory.");
			return false;
		}
	}

	/* Seek to and parse the directory section. */
	ok = seek_file(handle->file, header_bytes);
	if (!ok)
		return false;

	ok = parse_directory(env, handle, directory_bytes);
	if (!ok)
		return false;

	/* Verify alignment padding between directory and payload is zero. */
	ok = zero_range(handle->file, directory_end, handle->payload_start - directory_end);
	if (!ok) {
		noct_error(env, "NWT1 section padding is not zero.");
		return false;
	}

	/* Verify the payload section SHA-256 against the header digest. */
	ok = hash_file(handle->file, handle->payload_start, handle->payload_bytes, digest);
	if (!ok) {
		noct_error(env, "NWT1 payload SHA-256 mismatch.");
		return false;
	}

	cmp = memcmp(digest, header + 72, 32);
	if (cmp != 0) {
		noct_error(env, "NWT1 payload SHA-256 mismatch.");
		return false;
	}

	/* Validate that tensor payloads do not overlap and gaps are zeroed. */
	ok = validate_payload_layout(env, handle);
	if (!ok)
		return false;

	/* Succeeded: NWT1 file parsed and verified. */
	return true;
}

/* Implements Weights.open(path, expectedPackSha256). */
static bool
cfunc_Weights_open(
	NoctEnv *env)
{
	NoctValue path_value;
	NoctValue expected_value;
	NoctValue ret;
	const char *path;
	const char *expected;
	struct weights_handle *handle;
	uint8_t digest[32];
	char actual[65];
	long file_size_long;
	int seek_rc;
	int cmp;
	bool installed;
	bool ok;
	bool pinned;

	handle = NULL;
	installed = false;
	ok = false;

	/* Pin local NoctValue slots for GC safety. */
	pinned = noct_pin_local(env, 3, &path_value, &expected_value, &ret);
	if (!pinned)
		return false;

	/* Extract the file path and expected pack SHA-256 arguments. */
	ok = noct_get_arg_check_string(env, 0, &path_value, &path);
	if (!ok)
		goto cleanup;

	ok = noct_get_arg_check_string(env, 1, &expected_value, &expected);
	if (!ok)
		goto cleanup;

	/* Reject malformed SHA-256 expectations before opening the file. */
	ok = valid_lower_hex_sha256(expected);
	if (!ok) {
		noct_error(env, "Expected pack SHA-256 must be 64 lowercase hex digits.");
		goto cleanup;
	}

	/* Allocate and initialize the weights handle. */
	handle = noct_calloc(1, sizeof(*handle));
	if (handle == NULL) {
		noct_error(env, "Out of memory.");
		ok = false;
		goto cleanup;
	}

	handle->magic = WEIGHTS_HANDLE_MAGIC;
	handle->owner = env->vm;
	handle->file = fopen(path, "rb");
	if (handle->file == NULL) {
		noct_error(env, "Cannot open file %s.", path);
		ok = false;
		goto cleanup;
	}

	/* Determine the total byte length of the NWT1 file. */
	seek_rc = fseek(handle->file, 0, SEEK_END);
	if (seek_rc != 0) {
		noct_error(env, "Cannot determine NWT1 file size.");
		ok = false;
		goto cleanup;
	}

	file_size_long = ftell(handle->file);
	if (file_size_long < 0) {
		noct_error(env, "Cannot determine NWT1 file size.");
		ok = false;
		goto cleanup;
	}

	/* Hash the entire pack file and compare with the expected SHA-256. */
	ok = hash_file(handle->file, 0, (uint64_t)file_size_long, digest);
	if (!ok) {
		noct_error(env, "Cannot hash NWT1 file.");
		goto cleanup;
	}

	noct_sha256_hex(digest, actual);
	cmp = strcmp(actual, expected);
	if (cmp != 0) {
		noct_error(env, "NWT1 pack SHA-256 mismatch.");
		ok = false;
		goto cleanup;
	}

	/* Parse and validate the NWT1 directory and payload layout. */
	ok = parse_nwt1(env, handle, (uint64_t)file_size_long);
	if (!ok)
		goto cleanup;

	/* Wrap the handle in a frozen Noct dictionary with a GC finalizer. */
	ok = noct_make_empty_dict(env, &ret);
	if (!ok)
		goto cleanup;

	ok = noct_set_dict_native_pointer(env, &ret, handle, weights_finalizer);
	if (!ok)
		goto cleanup;

	installed = true;

	ok = om_freeze_dict(env, &ret);
	if (!ok)
		goto cleanup;

	/* Publish the frozen handle dictionary as the return value. */
	ok = noct_set_return(env, &ret);

cleanup:
	/* Detach and finalize the handle if an error occurred after allocation. */
	if (!ok && handle != NULL) {
		if (!installed) {
			weights_finalizer(handle);
		} else {
			if (noct_set_dict_native_pointer(env, &ret, NULL, NULL))
				weights_finalizer(handle);
		}
	}

	/* Release the pinned local slots. */
	(void)noct_unpin_local(env, 3, &path_value, &expected_value, &ret);

	/* Propagate any failure after cleanup. */
	if (!ok)
		return false;

	/* Succeeded: returns the frozen weights handle dictionary. */
	return true;
}

/* Extracts a non-negative entry index argument at position 1. */
static bool
get_index_arg(
	NoctEnv *env,
	NoctValue *value,
	size_t *index)
{
	bool ok;

	/* Fetch the entry index argument from the VM frame. */
	ok = noct_get_arg(env, 1, value);
	if (!ok)
		return false;

	/* Validate that the index is a non-negative integer within size_t. */
	if (value->type == NOCT_VALUE_INT && value->val.i >= 0) {
		*index = (size_t)(uint32_t)value->val.i;
	} else if (value->type == NOCT_VALUE_LONG &&
		   value->val.l >= 0 &&
		   (uint64_t)value->val.l <= (uint64_t)SIZE_MAX) {
		*index = (size_t)value->val.l;
	} else {
		noct_error(env, "Weights entry index is out-of-range.");
		return false;
	}

	/* Succeeded: entry index extracted. */
	return true;
}

/* Verifies that a Noct shape array matches an entry's tensor dimensions. */
static bool
shape_matches(
	NoctEnv *env,
	NoctValue *shape,
	const struct nwt1_entry *entry)
{
	NoctValue dimension;
	size_t rank;
	size_t i;
	uint64_t value;
	bool ok;

	/* Check that the shape array length equals the tensor rank. */
	ok = noct_get_array_size(env, shape, &rank);
	if (!ok)
		return false;

	if (rank != entry->rank)
		return false;

	/* Compare each positive integer dimension against the directory entry. */
	for (i = 0; i < rank; i++) {
		ok = noct_get_array_elem(env, shape, i, &dimension);
		if (!ok)
			return false;

		if (dimension.type == NOCT_VALUE_INT && dimension.val.i > 0) {
			value = (uint64_t)(uint32_t)dimension.val.i;
		} else if (dimension.type == NOCT_VALUE_LONG && dimension.val.l > 0) {
			value = (uint64_t)dimension.val.l;
		} else {
			return false;
		}

		if (value != entry->dimension[i])
			return false;
	}

	/* Succeeded: tensor shape matches the directory entry. */
	return true;
}

/* Implements Weights.loadFloat32(handle, entryIndex, expectedName, expectedShape). */
static bool
cfunc_Weights_loadFloat32(
	NoctEnv *env)
{
	NoctValue handle_value;
	NoctValue index_value;
	NoctValue name_value;
	NoctValue shape_value;
	NoctValue ret;
	struct weights_handle *handle;
	struct nwt1_entry *entry;
	const char *name;
	size_t index;
	size_t count;
	size_t i;
	uint8_t encoded[4];
	uint32_t bits;
	float *decoded;
	int cmp;
	bool ok;
	bool pinned;

	decoded = NULL;
	ok = false;

	/* Pin local NoctValue slots for GC safety. */
	pinned = noct_pin_local(env,
				5,
				&handle_value,
				&index_value,
				&name_value,
				&shape_value,
				&ret);
	if (!pinned)
		return false;

	/* Extract and validate the handle, index, expected name, and expected shape. */
	ok = noct_get_arg_check_dict(env, 0, &handle_value);
	if (!ok)
		goto cleanup;

	ok = get_weights_handle(env, &handle_value, &handle, false);
	if (!ok)
		goto cleanup;

	ok = get_index_arg(env, &index_value, &index);
	if (!ok)
		goto cleanup;

	ok = noct_get_arg_check_string(env, 2, &name_value, &name);
	if (!ok)
		goto cleanup;

	ok = noct_get_arg_check_array(env, 3, &shape_value);
	if (!ok)
		goto cleanup;

	/* Verify the entry index is within the directory bounds. */
	if (index >= handle->entry_count) {
		noct_error(env, "Weights entry index is out-of-range.");
		ok = false;
		goto cleanup;
	}

	/* Verify the tensor name matches the expected name. */
	entry = &handle->entry[index];
	cmp = strcmp(name, entry->name);
	if (cmp != 0) {
		noct_error(env, "Weights entry name mismatch.");
		ok = false;
		goto cleanup;
	}

	/* Verify the tensor shape matches the expected shape. */
	ok = shape_matches(env, &shape_value, entry);
	if (!ok) {
		noct_error(env, "Weights entry shape mismatch.");
		goto cleanup;
	}

	/* Allocate the destination packed float32 array. */
	count = (size_t)(entry->byte_length / 4);
	ok = noct_make_packed(env, &ret, NOCT_PACKED_FLOAT32, (size_t)entry->byte_length, count, NULL, NULL, NULL);
	if (!ok)
		goto cleanup;

	ok = noct_get_packed_pointer(env, &ret, (void **)&decoded);
	if (!ok)
		goto cleanup;

	/* Seek to the tensor payload offset inside the pack file. */
	ok = seek_file(handle->file, handle->payload_start + entry->payload_offset);
	if (!ok) {
		noct_error(env, "Weights payload seek failed.");
		goto cleanup;
	}

	/* Read and decode each little-endian 32-bit IEEE float. */
	for (i = 0; i < count; i++) {
		ok = read_exact(handle->file, encoded, 4);
		if (!ok) {
			noct_error(env, "Weights payload read failed.");
			goto cleanup;
		}
		bits = read_u32le(encoded);
		memcpy(&decoded[i], &bits, 4);
	}

	/* Publish the packed float32 array as the return value. */
	ok = noct_set_return(env, &ret);

cleanup:
	/* Release the pinned local slots. */
	(void)noct_unpin_local(env,
			       5,
			       &handle_value,
			       &index_value,
			       &name_value,
			       &shape_value,
			       &ret);

	/* Propagate any failure after cleanup. */
	if (!ok)
		return false;

	/* Succeeded: returns the loaded packed float32 tensor. */
	return true;
}

/* Implements Weights.close(handle). */
static bool
cfunc_Weights_close(
	NoctEnv *env)
{
	NoctValue handle_value;
	NoctValue ret;
	struct weights_handle *handle;
	bool ok;
	bool pinned;

	ok = false;

	/* Pin local NoctValue slots for GC safety. */
	pinned = noct_pin_local(env, 2, &handle_value, &ret);
	if (!pinned)
		return false;

	/* Extract the handle, allowing already-closed handles for idempotency. */
	ok = noct_get_arg_check_dict(env, 0, &handle_value);
	if (!ok)
		goto cleanup;

	ok = get_weights_handle(env, &handle_value, &handle, true);
	if (!ok)
		goto cleanup;

	/* Release the handle's stream and directory resources and return 0. */
	weights_close_contents(handle);
	ok = noct_set_return_make_int(env, &ret, 0);

cleanup:
	/* Release the pinned local slots. */
	(void)noct_unpin_local(env, 2, &handle_value, &ret);

	/* Propagate any failure after cleanup. */
	if (!ok)
		return false;

	/* Succeeded: weights handle closed. */
	return true;
}
