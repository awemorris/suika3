/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * Checked Binary.* and Hash.* APIs used by the ONNX converter.
 */

#include <noct/noct.h>
#include "sha256.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Registration entry for one Binary.* or Hash.* FFI function.
 *
 * Each entry binds a Noct global and package-dictionary slot to its C handler
 * and parameter names during module initialization.
 */
struct binary_ffi_item {
	const char *global_name;
	const char *package_name;
	const char *field_name;
	size_t param_count;
	const char *param[NOCT_ARG_MAX];
	bool (*cfunc)(NoctEnv *env);
};

/*
 * Forward declarations required by the static registration table initializer.
 */
static bool cfunc_Binary_readVarintUnsigned(NoctEnv *env);
static bool cfunc_Binary_readVarintSigned(NoctEnv *env);
static bool cfunc_Binary_skipVarint(NoctEnv *env);
static bool cfunc_Binary_readU32LE(NoctEnv *env);
static bool cfunc_Binary_readI64LE(NoctEnv *env);
static bool cfunc_Binary_writeU32LE(NoctEnv *env);
static bool cfunc_Binary_writeU64LE(NoctEnv *env);
static bool cfunc_Binary_readFloat32LE(NoctEnv *env);
static bool cfunc_Binary_writeFloat32LE(NoctEnv *env);
static bool cfunc_Hash_sha256(NoctEnv *env);
static bool cfunc_Hash_sha256Bytes(NoctEnv *env);

/*
 * Static FFI dispatch table for the Binary and Hash packages.
 *
 * Read-only after compilation; noct_register_api_binary() walks it once per
 * VM environment to publish all package functions.
 */
static struct binary_ffi_item binary_ffi_items[] = {
	{"Binary.readVarintUnsigned", "Binary", "readVarintUnsigned", 3,
	 {"bytes", "offset", "limit"}, cfunc_Binary_readVarintUnsigned},
	{"Binary.readVarintSigned", "Binary", "readVarintSigned", 3,
	 {"bytes", "offset", "limit"}, cfunc_Binary_readVarintSigned},
	{"Binary.skipVarint", "Binary", "skipVarint", 3,
	 {"bytes", "offset", "limit"}, cfunc_Binary_skipVarint},
	{"Binary.readU32LE", "Binary", "readU32LE", 2,
	 {"bytes", "offset"}, cfunc_Binary_readU32LE},
	{"Binary.readI64LE", "Binary", "readI64LE", 2,
	 {"bytes", "offset"}, cfunc_Binary_readI64LE},
	{"Binary.writeU32LE", "Binary", "writeU32LE", 3,
	 {"bytes", "offset", "value"}, cfunc_Binary_writeU32LE},
	{"Binary.writeU64LE", "Binary", "writeU64LE", 3,
	 {"bytes", "offset", "value"}, cfunc_Binary_writeU64LE},
	{"Binary.readFloat32LE", "Binary", "readFloat32LE", 2,
	 {"path", "elementCount"}, cfunc_Binary_readFloat32LE},
	{"Binary.writeFloat32LE", "Binary", "writeFloat32LE", 2,
	 {"path", "packed"}, cfunc_Binary_writeFloat32LE},
	{"Hash.sha256", "Hash", "sha256", 1,
	 {"bytes"}, cfunc_Hash_sha256},
	{"Hash.sha256Bytes", "Hash", "sha256Bytes", 1,
	 {"bytes"}, cfunc_Hash_sha256Bytes}
};

static bool get_nonnegative_arg(NoctEnv *env, uint32_t index, NoctValue *value, size_t *result);
static bool get_integer_bits(NoctEnv *env, uint32_t index, NoctValue *value, uint64_t *result);
static bool get_bytes(NoctEnv *env, uint32_t index, NoctValue *value, uint8_t **bytes, size_t *size);
static bool parse_varint(NoctEnv *env, const uint8_t *bytes, size_t offset, size_t limit, uint64_t *value, size_t *next);
static bool get_varint_args(NoctEnv *env, NoctValue *bytes_value, NoctValue *offset_value, NoctValue *limit_value, uint8_t **bytes, size_t *offset, size_t *limit);
static uint32_t read_u32le(const uint8_t *p);
static uint64_t read_u64le(const uint8_t *p);
static void write_u32le(uint8_t *p, uint32_t value);
static void write_u64le(uint8_t *p, uint64_t value);
static bool get_fixed_args(NoctEnv *env, NoctValue *bytes_value, NoctValue *offset_value, size_t width, uint8_t **bytes, size_t *offset);
static bool hash_arg(NoctEnv *env, NoctValue *bytes_value, uint8_t digest[32]);

/*
 * Registers the Binary and Hash FFI packages in the Noct environment.
 *
 * Creates the Binary and Hash global dictionaries and populates them with
 * every entry from binary_ffi_items.
 */
bool
noct_register_api_binary(
	NoctEnv *env)
{
	NoctValue binary_dict;
	NoctValue hash_dict;
	NoctValue func_value;
	NoctValue *package;
	size_t i;
	int cmp;
	bool ok;

	/* Create the Binary package dictionary. */
	ok = noct_make_empty_dict(env, &binary_dict);
	if (!ok)
		return false;

	/* Create the Hash package dictionary. */
	ok = noct_make_empty_dict(env, &hash_dict);
	if (!ok)
		return false;

	/* Publish the Binary dictionary as a global variable. */
	ok = noct_set_global(env, "Binary", &binary_dict);
	if (!ok)
		return false;

	/* Publish the Hash dictionary as a global variable. */
	ok = noct_set_global(env, "Hash", &hash_dict);
	if (!ok)
		return false;

	/* Register each FFI function and bind it into its package dictionary. */
	for (i = 0; i < sizeof(binary_ffi_items) / sizeof(binary_ffi_items[0]); i++) {
		cmp = strcmp(binary_ffi_items[i].package_name, "Binary");
		if (cmp == 0) {
			package = &binary_dict;
		} else {
			package = &hash_dict;
		}

		ok = noct_register_cfunc(env,
					 binary_ffi_items[i].global_name,
					 binary_ffi_items[i].param_count,
					 binary_ffi_items[i].param,
					 binary_ffi_items[i].cfunc,
					 NULL);
		if (!ok)
			return false;

		ok = noct_get_global(env, binary_ffi_items[i].global_name, &func_value);
		if (!ok)
			return false;

		ok = noct_set_dict_elem_cstr(env,
					      package,
					      binary_ffi_items[i].field_name,
					      &func_value);
		if (!ok)
			return false;
	}

	/* Succeeded: all Binary and Hash APIs are registered. */
	return true;
}

/* Extracts a non-negative size_t argument from the FFI call frame. */
static bool
get_nonnegative_arg(
	NoctEnv *env,
	uint32_t index,
	NoctValue *value,
	size_t *result)
{
	uint64_t u;
	bool ok;

	/* Fetch the argument value from the VM frame. */
	ok = noct_get_arg(env, index, value);
	if (!ok)
		return false;

	/* Validate that the argument is a non-negative integer. */
	if (value->type == NOCT_VALUE_INT) {
		if (value->val.i < 0) {
			noct_error(env, "Binary size/offset argument must be non-negative.");
			return false;
		}
		u = (uint64_t)(uint32_t)value->val.i;
	} else if (value->type == NOCT_VALUE_LONG) {
		if (value->val.l < 0) {
			noct_error(env, "Binary size/offset argument must be non-negative.");
			return false;
		}
		u = (uint64_t)value->val.l;
	} else {
		noct_error(env, "Binary size/offset argument is not an integer.");
		return false;
	}

	/* Reject values that exceed the host size_t range. */
	if (u > (uint64_t)SIZE_MAX) {
		noct_error(env, "Binary size/offset argument is too large.");
		return false;
	}

	/* Store the validated size_t result. */
	*result = (size_t)u;

	/* Succeeded: non-negative size_t argument extracted. */
	return true;
}

/* Extracts a 64-bit integer bit pattern from an int or long argument. */
static bool
get_integer_bits(
	NoctEnv *env,
	uint32_t index,
	NoctValue *value,
	uint64_t *result)
{
	bool ok;

	/* Fetch the argument value from the VM frame. */
	ok = noct_get_arg(env, index, value);
	if (!ok)
		return false;

	/* Sign-extend int values or copy long bits directly. */
	if (value->type == NOCT_VALUE_INT) {
		*result = (uint64_t)(int64_t)value->val.i;
	} else if (value->type == NOCT_VALUE_LONG) {
		*result = (uint64_t)value->val.l;
	} else {
		noct_error(env, "Binary value argument is not an integer.");
		return false;
	}

	/* Succeeded: 64-bit integer bits extracted. */
	return true;
}

/* Extracts the raw byte pointer and length from a packed uint8 argument. */
static bool
get_bytes(
	NoctEnv *env,
	uint32_t index,
	NoctValue *value,
	uint8_t **bytes,
	size_t *size)
{
	void *pointer;
	bool ok;

	/* Verify that the argument is a packed uint8 array. */
	ok = noct_get_arg_check_packed(env, index, value, NOCT_PACKED_UINT8);
	if (!ok)
		return false;

	/* Query the element count of the packed array. */
	ok = noct_get_packed_size(env, value, size);
	if (!ok)
		return false;

	/* Query the backing buffer pointer of the packed array. */
	ok = noct_get_packed_pointer(env, value, &pointer);
	if (!ok)
		return false;

	/* Return the typed byte pointer. */
	*bytes = (uint8_t *)pointer;

	/* Succeeded: packed uint8 buffer resolved. */
	return true;
}

/* Decodes a canonical unsigned LEB128 varint within [offset, limit). */
static bool
parse_varint(
	NoctEnv *env,
	const uint8_t *bytes,
	size_t offset,
	size_t limit,
	uint64_t *value,
	size_t *next)
{
	uint64_t result;
	uint8_t byte;
	int i;

	/* Accumulate up to ten 7-bit groups from the input slice. */
	result = 0;
	for (i = 0; i < 10; i++) {
		if (offset >= limit) {
			noct_error(env, "Truncated varint.");
			return false;
		}
		byte = bytes[offset++];
		if (i == 9 && (byte & 0xfeU) != 0) {
			noct_error(env, "Varint exceeds 64 bits.");
			return false;
		}
		result |= (uint64_t)(byte & 0x7fU) << (i * 7);
		if ((byte & 0x80U) == 0) {
			if (i != 0 && byte == 0) {
				noct_error(env, "Overlong varint encoding.");
				return false;
			}
			*value = result;
			*next = offset;

			/* Succeeded: decoded varint value and next cursor offset. */
			return true;
		}
	}

	/* Reject varints that continue past the tenth byte. */
	noct_error(env, "Varint exceeds ten bytes.");
	return false;
}

/* Validates and extracts the bytes, offset, and limit arguments for varint ops. */
static bool
get_varint_args(
	NoctEnv *env,
	NoctValue *bytes_value,
	NoctValue *offset_value,
	NoctValue *limit_value,
	uint8_t **bytes,
	size_t *offset,
	size_t *limit)
{
	size_t size;
	bool ok;

	/* Resolve the packed byte buffer and its total length. */
	ok = get_bytes(env, 0, bytes_value, bytes, &size);
	if (!ok)
		return false;

	/* Resolve the starting cursor offset. */
	ok = get_nonnegative_arg(env, 1, offset_value, offset);
	if (!ok)
		return false;

	/* Resolve the exclusive upper bound for varint decoding. */
	ok = get_nonnegative_arg(env, 2, limit_value, limit);
	if (!ok)
		return false;

	/* Ensure the cursor range lies within the byte buffer. */
	if (*limit > size || *offset > *limit) {
		noct_error(env, "Binary cursor range is out-of-bounds.");
		return false;
	}

	/* Succeeded: varint cursor arguments validated. */
	return true;
}

/* Implements Binary.readVarintUnsigned(bytes, offset, limit). */
static bool
cfunc_Binary_readVarintUnsigned(
	NoctEnv *env)
{
	NoctValue bytes_value;
	NoctValue offset_value;
	NoctValue limit_value;
	NoctValue ret;
	uint8_t *bytes;
	size_t offset;
	size_t limit;
	size_t next;
	uint64_t value;
	bool ok;
	bool pinned;

	ok = false;

	/* Pin local NoctValue slots for GC safety. */
	pinned = noct_pin_local(env, 4, &bytes_value, &offset_value, &limit_value, &ret);
	if (!pinned)
		return false;

	/* Validate the cursor arguments. */
	ok = get_varint_args(env,
			     &bytes_value,
			     &offset_value,
			     &limit_value,
			     &bytes,
			     &offset,
			     &limit);
	if (!ok)
		goto cleanup;

	/* Decode the varint at the given offset. */
	ok = parse_varint(env, bytes, offset, limit, &value, &next);
	if (!ok)
		goto cleanup;

	/* Store the decoded 64-bit value as the Noct return value. */
	ok = noct_set_return_make_long(env, &ret, (int64_t)value);

cleanup:
	/* Release the pinned local slots. */
	(void)noct_unpin_local(env, 4, &bytes_value, &offset_value, &limit_value, &ret);

	/* Propagate any failure after cleanup. */
	if (!ok)
		return false;

	/* Succeeded: returns the decoded varint as a long. */
	return true;
}

/* Implements Binary.readVarintSigned(bytes, offset, limit). */
static bool
cfunc_Binary_readVarintSigned(
	NoctEnv *env)
{
	bool ok;

	/* Delegate to the unsigned varint reader; both return 64-bit two's complement bits. */
	ok = cfunc_Binary_readVarintUnsigned(env);
	if (!ok)
		return false;

	/* Succeeded: returns the decoded signed varint as a long. */
	return true;
}

/* Implements Binary.skipVarint(bytes, offset, limit). */
static bool
cfunc_Binary_skipVarint(
	NoctEnv *env)
{
	NoctValue bytes_value;
	NoctValue offset_value;
	NoctValue limit_value;
	NoctValue ret;
	uint8_t *bytes;
	size_t offset;
	size_t limit;
	size_t next;
	uint64_t value;
	bool ok;
	bool pinned;

	ok = false;

	/* Pin local NoctValue slots for GC safety. */
	pinned = noct_pin_local(env, 4, &bytes_value, &offset_value, &limit_value, &ret);
	if (!pinned)
		return false;

	/* Validate the cursor arguments. */
	ok = get_varint_args(env,
			     &bytes_value,
			     &offset_value,
			     &limit_value,
			     &bytes,
			     &offset,
			     &limit);
	if (!ok)
		goto cleanup;

	/* Parse the varint to advance past it and compute the next offset. */
	ok = parse_varint(env, bytes, offset, limit, &value, &next);
	if (!ok)
		goto cleanup;

	/* Return the next byte offset after the varint. */
	ok = noct_set_return_make_int_long(env, &ret, next);

cleanup:
	/* Release the pinned local slots. */
	(void)noct_unpin_local(env, 4, &bytes_value, &offset_value, &limit_value, &ret);

	/* Propagate any failure after cleanup. */
	if (!ok)
		return false;

	/* Succeeded: returns the offset immediately following the varint. */
	return true;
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
	uint64_t result;
	int i;

	/* Assemble the eight bytes in little-endian order. */
	result = 0;
	for (i = 0; i < 8; i++)
		result |= (uint64_t)p[i] << (i * 8);

	/* Succeeded: returns the decoded 64-bit value. */
	return result;
}

/* Encodes a 32-bit unsigned integer in little-endian byte order. */
static void
write_u32le(
	uint8_t *p,
	uint32_t value)
{
	int i;

	/* Store each byte from least significant to most significant. */
	for (i = 0; i < 4; i++)
		p[i] = (uint8_t)(value >> (i * 8));
}

/* Encodes a 64-bit unsigned integer in little-endian byte order. */
static void
write_u64le(
	uint8_t *p,
	uint64_t value)
{
	int i;

	/* Store each byte from least significant to most significant. */
	for (i = 0; i < 8; i++)
		p[i] = (uint8_t)(value >> (i * 8));
}

/* Validates and extracts bytes and offset arguments for fixed-width access. */
static bool
get_fixed_args(
	NoctEnv *env,
	NoctValue *bytes_value,
	NoctValue *offset_value,
	size_t width,
	uint8_t **bytes,
	size_t *offset)
{
	size_t size;
	bool ok;

	/* Resolve the packed byte buffer and its total length. */
	ok = get_bytes(env, 0, bytes_value, bytes, &size);
	if (!ok)
		return false;

	/* Resolve the byte offset. */
	ok = get_nonnegative_arg(env, 1, offset_value, offset);
	if (!ok)
		return false;

	/* Check that width bytes starting at offset fit within the buffer. */
	if (*offset > size || width > size - *offset) {
		noct_error(env, "Binary fixed-width access is out-of-bounds.");
		return false;
	}

	/* Succeeded: fixed-width access bounds validated. */
	return true;
}

/* Implements Binary.readU32LE(bytes, offset). */
static bool
cfunc_Binary_readU32LE(
	NoctEnv *env)
{
	NoctValue bytes_value;
	NoctValue offset_value;
	NoctValue ret;
	uint8_t *bytes;
	size_t offset;
	uint32_t value;
	bool ok;
	bool pinned;

	ok = false;

	/* Pin local NoctValue slots for GC safety. */
	pinned = noct_pin_local(env, 3, &bytes_value, &offset_value, &ret);
	if (!pinned)
		return false;

	/* Validate the 4-byte read range. */
	ok = get_fixed_args(env, &bytes_value, &offset_value, 4, &bytes, &offset);
	if (!ok)
		goto cleanup;

	/* Decode the little-endian u32 and zero-extend it into a Noct long. */
	value = read_u32le(bytes + offset);
	ok = noct_set_return_make_long(env, &ret, (int64_t)(uint64_t)value);

cleanup:
	/* Release the pinned local slots. */
	(void)noct_unpin_local(env, 3, &bytes_value, &offset_value, &ret);

	/* Propagate any failure after cleanup. */
	if (!ok)
		return false;

	/* Succeeded: returns the unsigned 32-bit value as a long. */
	return true;
}

/* Implements Binary.readI64LE(bytes, offset). */
static bool
cfunc_Binary_readI64LE(
	NoctEnv *env)
{
	NoctValue bytes_value;
	NoctValue offset_value;
	NoctValue ret;
	uint8_t *bytes;
	size_t offset;
	uint64_t value;
	bool ok;
	bool pinned;

	ok = false;

	/* Pin local NoctValue slots for GC safety. */
	pinned = noct_pin_local(env, 3, &bytes_value, &offset_value, &ret);
	if (!pinned)
		return false;

	/* Validate the 8-byte read range. */
	ok = get_fixed_args(env, &bytes_value, &offset_value, 8, &bytes, &offset);
	if (!ok)
		goto cleanup;

	/* Decode the little-endian i64 and return it as a Noct long. */
	value = read_u64le(bytes + offset);
	ok = noct_set_return_make_long(env, &ret, (int64_t)value);

cleanup:
	/* Release the pinned local slots. */
	(void)noct_unpin_local(env, 3, &bytes_value, &offset_value, &ret);

	/* Propagate any failure after cleanup. */
	if (!ok)
		return false;

	/* Succeeded: returns the signed 64-bit value as a long. */
	return true;
}

/* Implements Binary.writeU32LE(bytes, offset, value). */
static bool
cfunc_Binary_writeU32LE(
	NoctEnv *env)
{
	NoctValue bytes_value;
	NoctValue offset_value;
	NoctValue value_value;
	NoctValue ret;
	uint8_t *bytes;
	size_t offset;
	uint64_t value;
	bool ok;
	bool pinned;

	ok = false;

	/* Pin local NoctValue slots for GC safety. */
	pinned = noct_pin_local(env, 4, &bytes_value, &offset_value, &value_value, &ret);
	if (!pinned)
		return false;

	/* Validate the 4-byte write range. */
	ok = get_fixed_args(env, &bytes_value, &offset_value, 4, &bytes, &offset);
	if (!ok)
		goto cleanup;

	/* Extract the integer bits to write. */
	ok = get_integer_bits(env, 2, &value_value, &value);
	if (!ok)
		goto cleanup;

	/* Preserve unsigned 32-bit bits when the source is a 32-bit int. */
	if (value_value.type == NOCT_VALUE_INT)
		value = (uint64_t)(uint32_t)value_value.val.i;

	/* Reject values outside the unsigned 32-bit range. */
	if ((uint32_t)(value >> 32) != 0 ||
	    (value_value.type == NOCT_VALUE_LONG && value_value.val.l < 0)) {
		noct_error(env, "Binary.writeU32LE value is out-of-range.");
		ok = false;
		goto cleanup;
	}

	/* Write the 32-bit value in little-endian order and return 0. */
	write_u32le(bytes + offset, (uint32_t)value);
	ok = noct_set_return_make_int(env, &ret, 0);

cleanup:
	/* Release the pinned local slots. */
	(void)noct_unpin_local(env, 4, &bytes_value, &offset_value, &value_value, &ret);

	/* Propagate any failure after cleanup. */
	if (!ok)
		return false;

	/* Succeeded: wrote the 32-bit value. */
	return true;
}

/* Implements Binary.writeU64LE(bytes, offset, value). */
static bool
cfunc_Binary_writeU64LE(
	NoctEnv *env)
{
	NoctValue bytes_value;
	NoctValue offset_value;
	NoctValue value_value;
	NoctValue ret;
	uint8_t *bytes;
	size_t offset;
	uint64_t value;
	bool ok;
	bool pinned;

	ok = false;

	/* Pin local NoctValue slots for GC safety. */
	pinned = noct_pin_local(env, 4, &bytes_value, &offset_value, &value_value, &ret);
	if (!pinned)
		return false;

	/* Validate the 8-byte write range. */
	ok = get_fixed_args(env, &bytes_value, &offset_value, 8, &bytes, &offset);
	if (!ok)
		goto cleanup;

	/* Extract the 64-bit integer bits to write. */
	ok = get_integer_bits(env, 2, &value_value, &value);
	if (!ok)
		goto cleanup;

	/* Write the 64-bit value in little-endian order and return 0. */
	write_u64le(bytes + offset, value);
	ok = noct_set_return_make_int(env, &ret, 0);

cleanup:
	/* Release the pinned local slots. */
	(void)noct_unpin_local(env, 4, &bytes_value, &offset_value, &value_value, &ret);

	/* Propagate any failure after cleanup. */
	if (!ok)
		return false;

	/* Succeeded: wrote the 64-bit value. */
	return true;
}

/* Implements Binary.readFloat32LE(path, elementCount). */
static bool
cfunc_Binary_readFloat32LE(
	NoctEnv *env)
{
	NoctValue path_value;
	NoctValue count_value;
	NoctValue ret;
	const char *path;
	size_t count;
	size_t bytes_size;
	size_t i;
	size_t nread;
	FILE *file;
	uint8_t encoded[4];
	float *decoded;
	uint32_t bits;
	int trailing;
	int file_err;
	bool ok;
	bool pinned;

	file = NULL;
	decoded = NULL;
	ok = false;

	/* Pin local NoctValue slots for GC safety. */
	pinned = noct_pin_local(env, 3, &path_value, &count_value, &ret);
	if (!pinned)
		return false;

	/* Extract the input file path argument. */
	ok = noct_get_arg_check_string(env, 0, &path_value, &path);
	if (!ok)
		goto cleanup;

	/* Extract the expected float32 element count. */
	ok = get_nonnegative_arg(env, 1, &count_value, &count);
	if (!ok)
		goto cleanup;

	/* Validate that the element count is positive and fits without overflow. */
	if (count == 0 || count > (size_t)INT_MAX || count > SIZE_MAX / 4) {
		noct_error(env, "Float32 element count is out-of-range.");
		ok = false;
		goto cleanup;
	}

	/* Open the binary float32 file for reading. */
	bytes_size = count * 4;
	file = fopen(path, "rb");
	if (file == NULL) {
		noct_error(env, "Cannot open file %s.", path);
		ok = false;
		goto cleanup;
	}

	/* Allocate the destination packed float32 array. */
	ok = noct_make_packed(env, &ret, NOCT_PACKED_FLOAT32, bytes_size, count, NULL, NULL, NULL);
	if (!ok)
		goto cleanup;

	/* Obtain the raw float pointer for the packed array. */
	ok = noct_get_packed_pointer(env, &ret, (void **)&decoded);
	if (!ok)
		goto cleanup;

	/* Read and decode each little-endian 32-bit IEEE float. */
	for (i = 0; i < count; i++) {
		nread = fread(encoded, 1, 4, file);
		if (nread != 4) {
			noct_error(env, "Float32 file is shorter than expected.");
			ok = false;
			goto cleanup;
		}
		bits = read_u32le(encoded);
		memcpy(&decoded[i], &bits, 4);
	}

	/* Reject files that contain unexpected trailing bytes. */
	trailing = fgetc(file);
	if (trailing != EOF) {
		noct_error(env, "Float32 file has trailing bytes.");
		ok = false;
		goto cleanup;
	}

	/* Check for stream read errors after reaching EOF. */
	file_err = ferror(file);
	if (file_err != 0) {
		noct_error(env, "File read error.");
		ok = false;
		goto cleanup;
	}

	/* Publish the packed float32 array as the return value. */
	ok = noct_set_return(env, &ret);

cleanup:
	/* Close the input file if it was opened. */
	if (file != NULL)
		(void)fclose(file);

	/* Release the pinned local slots. */
	(void)noct_unpin_local(env, 3, &path_value, &count_value, &ret);

	/* Propagate any failure after cleanup. */
	if (!ok)
		return false;

	/* Succeeded: returns the decoded packed float32 array. */
	return true;
}

/* Implements Binary.writeFloat32LE(path, packed). */
static bool
cfunc_Binary_writeFloat32LE(
	NoctEnv *env)
{
	NoctValue path_value;
	NoctValue packed_value;
	NoctValue ret;
	const char *path;
	void *pointer;
	size_t count;
	size_t i;
	size_t nwritten;
	FILE *file;
	uint32_t bits;
	uint8_t encoded[4];
	int status;
	bool ok;
	bool pinned;

	file = NULL;
	ok = false;

	/* Pin local NoctValue slots for GC safety. */
	pinned = noct_pin_local(env, 3, &path_value, &packed_value, &ret);
	if (!pinned)
		return false;

	/* Extract the output file path argument. */
	ok = noct_get_arg_check_string(env, 0, &path_value, &path);
	if (!ok)
		goto cleanup;

	/* Verify that the second argument is a packed float32 array. */
	ok = noct_get_arg_check_packed(env, 1, &packed_value, NOCT_PACKED_FLOAT32);
	if (!ok)
		goto cleanup;

	/* Query the element count of the packed float32 array. */
	ok = noct_get_packed_size(env, &packed_value, &count);
	if (!ok)
		goto cleanup;

	/* Query the backing buffer pointer of the packed float32 array. */
	ok = noct_get_packed_pointer(env, &packed_value, &pointer);
	if (!ok)
		goto cleanup;

	/* Open the output file for binary writing. */
	file = fopen(path, "wb");
	if (file == NULL) {
		noct_error(env, "Cannot open file %s.", path);
		ok = false;
		goto cleanup;
	}

	/* Encode and write each float32 element in little-endian order. */
	for (i = 0; i < count; i++) {
		memcpy(&bits, (const float *)pointer + i, 4);
		write_u32le(encoded, bits);
		nwritten = fwrite(encoded, 1, 4, file);
		if (nwritten != 4) {
			noct_error(env, "File write error.");
			ok = false;
			goto cleanup;
		}
	}

	/* Flush buffered output before closing. */
	status = fflush(file);
	if (status != 0) {
		noct_error(env, "File write error.");
		ok = false;
		goto cleanup;
	}

	/* Close the file and check for delayed write errors. */
	status = fclose(file);
	file = NULL;
	if (status != 0) {
		noct_error(env, "File close error.");
		ok = false;
		goto cleanup;
	}

	/* Return 0 on successful write. */
	ok = noct_set_return_make_int(env, &ret, 0);

cleanup:
	/* Close the output file if an earlier step failed. */
	if (file != NULL)
		(void)fclose(file);

	/* Release the pinned local slots. */
	(void)noct_unpin_local(env, 3, &path_value, &packed_value, &ret);

	/* Propagate any failure after cleanup. */
	if (!ok)
		return false;

	/* Succeeded: wrote all float32 elements to the file. */
	return true;
}

/* Computes the SHA-256 digest of the packed uint8 argument at index 0. */
static bool
hash_arg(
	NoctEnv *env,
	NoctValue *bytes_value,
	uint8_t digest[32])
{
	uint8_t *bytes;
	size_t size;
	bool ok;

	/* Resolve the packed byte buffer and length. */
	ok = get_bytes(env, 0, bytes_value, &bytes, &size);
	if (!ok)
		return false;

	/* Compute the SHA-256 digest over the byte slice. */
	noct_sha256_bytes(bytes, size, digest);

	/* Succeeded: SHA-256 digest computed. */
	return true;
}

/* Implements Hash.sha256(bytes). */
static bool
cfunc_Hash_sha256(
	NoctEnv *env)
{
	NoctValue bytes_value;
	NoctValue ret;
	uint8_t digest[32];
	char hex[65];
	bool ok;
	bool pinned;

	ok = false;

	/* Pin local NoctValue slots for GC safety. */
	pinned = noct_pin_local(env, 2, &bytes_value, &ret);
	if (!pinned)
		return false;

	/* Compute the SHA-256 digest of the input byte array. */
	ok = hash_arg(env, &bytes_value, digest);
	if (!ok)
		goto cleanup;

	/* Format the digest as lowercase hex and set the string return value. */
	noct_sha256_hex(digest, hex);
	ok = noct_set_return_make_string(env, &ret, hex);

cleanup:
	/* Release the pinned local slots. */
	(void)noct_unpin_local(env, 2, &bytes_value, &ret);

	/* Propagate any failure after cleanup. */
	if (!ok)
		return false;

	/* Succeeded: returns the 64-character SHA-256 hex string. */
	return true;
}

/* Implements Hash.sha256Bytes(bytes). */
static bool
cfunc_Hash_sha256Bytes(
	NoctEnv *env)
{
	NoctValue bytes_value;
	NoctValue ret;
	uint8_t digest[32];
	void *copy;
	bool ok;
	bool pinned;

	copy = NULL;
	ok = false;

	/* Pin local NoctValue slots for GC safety. */
	pinned = noct_pin_local(env, 2, &bytes_value, &ret);
	if (!pinned)
		return false;

	/* Compute the SHA-256 digest of the input byte array. */
	ok = hash_arg(env, &bytes_value, digest);
	if (!ok)
		goto cleanup;

	/* Allocate a 32-byte packed uint8 array for the digest. */
	ok = noct_make_packed(env, &ret, NOCT_PACKED_UINT8, 32, 32, NULL, NULL, NULL);
	if (!ok)
		goto cleanup;

	/* Obtain the backing buffer pointer of the packed array. */
	ok = noct_get_packed_pointer(env, &ret, &copy);
	if (!ok)
		goto cleanup;

	/* Copy the raw digest bytes and publish the return value. */
	memcpy(copy, digest, 32);
	ok = noct_set_return(env, &ret);

cleanup:
	/* Release the pinned local slots. */
	(void)noct_unpin_local(env, 2, &bytes_value, &ret);

	/* Propagate any failure after cleanup. */
	if (!ok)
		return false;

	/* Succeeded: returns the 32-byte SHA-256 digest as packed uint8. */
	return true;
}
