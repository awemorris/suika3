/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * Writes malformed variants of a __fast bytecode file.
 *
 * usage: make-malformed-bytecode SOURCE.nbc OUTPUT_DIR
 *
 * Each variant replaces the first occurrence of one byte pattern of the
 * source and is written as OUTPUT_DIR/NAME.nbc.  OUTPUT_DIR must exist.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SIGNATURE \
	"Fast Signature\n1\n1\n2\n0\n" \
	"7\n5\n1\n2\n1\n2\n1\n3\n" \
	"0\n-1\n0\n0\n"

struct variant {
	const char *name;
	const char *old_bytes;
	const char *new_bytes;
};

static const struct variant variants[] = {
	{"missing", SIGNATURE, ""},
	{"duplicate", SIGNATURE, SIGNATURE SIGNATURE},
	{"unknown-kind", "Function Kind\n1\n", "Function Kind\n2\n"},
	{"unknown-version", "Fast Signature\n1\n", "Fast Signature\n2\n"},
	{"invalid-rank",
	 "Fast Signature\n1\n1\n2\n0\n7\n5\n1\n2\n",
	 "Fast Signature\n1\n1\n2\n0\n7\n5\n1\n9\n"},
	{"unknown-extent-kind",
	 "Fast Signature\n1\n1\n2\n0\n7\n5\n1\n2\n1\n2\n",
	 "Fast Signature\n1\n1\n2\n0\n7\n5\n1\n2\n9\n2\n"},
	{"invalid-extent",
	 "Fast Signature\n1\n1\n2\n0\n7\n5\n1\n2\n1\n2\n",
	 "Fast Signature\n1\n1\n2\n0\n7\n5\n1\n2\n1\n0\n"},
	{"missing-param-types", "Parameter Types\n7\n0\n", ""},
	{"missing-packed-types", "Parameter Packed Types\n5\n-1\n", ""},
	{"missing-restricted", "Parameter Restricted\n1\n0\n", ""},
	{"param-type-mismatch",
	 "Parameter Types\n7\n0\n",
	 "Parameter Types\n0\n0\n"},
	{"packed-type-mismatch",
	 "Parameter Packed Types\n5\n-1\n",
	 "Parameter Packed Types\n4\n-1\n"},
	{"restricted-mismatch",
	 "Parameter Restricted\n1\n0\n",
	 "Parameter Restricted\n0\n0\n"},
	{"missing-return-type", "Return Type\n0\n-1\n1\n", ""},
	{"return-type-mismatch",
	 "Return Type\n0\n-1\n1\n",
	 "Return Type\n5\n-1\n1\n"},
	{"param-type-text",
	 "Parameter Types\n7\n0\n",
	 "Parameter Types\n7\n0junk\n"},
	{"packed-type-text",
	 "Parameter Packed Types\n5\n-1\n",
	 "Parameter Packed Types\n5junk\n-1\n"},
	{"restricted-text",
	 "Parameter Restricted\n1\n0\n",
	 "Parameter Restricted\n1junk\n0\n"},
	{"restricted-noncanonical",
	 "Parameter Restricted\n1\n0\n",
	 "Parameter Restricted\n2\n0\n"},
	{"return-type-text",
	 "Return Type\n0\n-1\n1\n",
	 "Return Type\n0junk\n-1\n1\n"},
};

/* The truncated variant ends this many bytes after "Fast Signature\n". */
#define TRUNCATED_PREFIX	"Fast Signature\n"
#define TRUNCATED_LENGTH	(sizeof("Fast Signature\n1\n1\n2\n") - 1)

static unsigned char *read_file(const char *path, size_t *size);
static long find_bytes(const unsigned char *data, size_t size,
		       const char *pattern);
static int write_parts(const char *dir, const char *name,
		       const unsigned char *a, size_t a_size,
		       const unsigned char *b, size_t b_size,
		       const unsigned char *c, size_t c_size);

int
main(
	int argc,
	char *argv[])
{
	const struct variant *v;
	unsigned char *source;
	size_t source_size;
	size_t old_size;
	size_t end;
	size_t i;
	long pos;

	if (argc != 3) {
		fprintf(stderr,
			"usage: make-malformed-bytecode SOURCE.nbc OUTPUT_DIR\n");
		return 2;
	}

	source = read_file(argv[1], &source_size);
	if (source == NULL)
		return 1;

	/* Writes each single-replacement variant. */
	for (i = 0; i < sizeof(variants) / sizeof(variants[0]); i++) {
		v = &variants[i];
		pos = find_bytes(source, source_size, v->old_bytes);
		if (pos < 0) {
			fprintf(stderr, "bytecode pattern not found: %s\n",
				v->name);
			free(source);
			return 1;
		}
		old_size = strlen(v->old_bytes);
		if (!write_parts(argv[2], v->name,
				 source, (size_t)pos,
				 (const unsigned char *)v->new_bytes,
				 strlen(v->new_bytes),
				 source + pos + old_size,
				 source_size - (size_t)pos - old_size)) {
			free(source);
			return 1;
		}
	}

	/* Writes the source cut inside the first fast signature. */
	pos = find_bytes(source, source_size, TRUNCATED_PREFIX);
	if (pos < 0) {
		fprintf(stderr, "bytecode pattern not found: truncated\n");
		free(source);
		return 1;
	}
	end = (size_t)pos + TRUNCATED_LENGTH;
	if (end > source_size)
		end = source_size;
	if (!write_parts(argv[2], "truncated", source, end, NULL, 0, NULL, 0)) {
		free(source);
		return 1;
	}

	free(source);
	return 0;
}

/* Reads a whole file in binary mode. */
static unsigned char *
read_file(
	const char *path,
	size_t *size)
{
	FILE *fp;
	unsigned char *data;
	unsigned char *grown;
	size_t capacity;
	size_t length;
	size_t n;

	fp = fopen(path, "rb");
	if (fp == NULL) {
		fprintf(stderr, "cannot open %s\n", path);
		return NULL;
	}

	capacity = 65536;
	length = 0;
	data = malloc(capacity);
	if (data == NULL) {
		fprintf(stderr, "out of memory\n");
		fclose(fp);
		return NULL;
	}
	for (;;) {
		if (length == capacity) {
			grown = realloc(data, capacity * 2);
			if (grown == NULL) {
				fprintf(stderr, "out of memory\n");
				free(data);
				fclose(fp);
				return NULL;
			}
			data = grown;
			capacity *= 2;
		}
		n = fread(data + length, 1, capacity - length, fp);
		length += n;
		if (n == 0)
			break;
	}
	if (ferror(fp)) {
		fprintf(stderr, "cannot read %s\n", path);
		free(data);
		fclose(fp);
		return NULL;
	}
	fclose(fp);

	*size = length;
	return data;
}

/* Returns the offset of the first occurrence of pattern, or -1. */
static long
find_bytes(
	const unsigned char *data,
	size_t size,
	const char *pattern)
{
	size_t pattern_size;
	size_t i;

	pattern_size = strlen(pattern);
	if (pattern_size > size)
		return -1;
	for (i = 0; i + pattern_size <= size; i++) {
		if (memcmp(data + i, pattern, pattern_size) == 0)
			return (long)i;
	}
	return -1;
}

/* Writes DIR/NAME.nbc as the concatenation of up to three byte ranges. */
static int
write_parts(
	const char *dir,
	const char *name,
	const unsigned char *a,
	size_t a_size,
	const unsigned char *b,
	size_t b_size,
	const unsigned char *c,
	size_t c_size)
{
	FILE *fp;
	char *path;
	size_t path_size;
	int ok;

	path_size = strlen(dir) + 1 + strlen(name) + sizeof(".nbc");
	path = malloc(path_size);
	if (path == NULL) {
		fprintf(stderr, "out of memory\n");
		return 0;
	}
	strcpy(path, dir);
	strcat(path, "/");
	strcat(path, name);
	strcat(path, ".nbc");

	fp = fopen(path, "wb");
	if (fp == NULL) {
		fprintf(stderr, "cannot create %s\n", path);
		free(path);
		return 0;
	}
	ok = 1;
	if (a_size > 0 && fwrite(a, 1, a_size, fp) != a_size)
		ok = 0;
	if (b_size > 0 && fwrite(b, 1, b_size, fp) != b_size)
		ok = 0;
	if (c_size > 0 && fwrite(c, 1, c_size, fp) != c_size)
		ok = 0;
	if (fclose(fp) != 0)
		ok = 0;
	if (!ok)
		fprintf(stderr, "cannot write %s\n", path);
	free(path);
	return ok;
}
