/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * CLI-private inspection of Noct bytecode files.
 */

#include "bytecode_file.h"

#if defined(NOCT_USE_OPTIMIZER)
#include "fast.h"
#endif
#include "lir.h"

#include <assert.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define BYTECODE_FILE_LINE_SIZE		1024
#define BYTECODE_FILE_MODULE_PREFIX	"Noct Bytecode "
#define BYTECODE_FILE_MODULE_1_0_MAGIC	"Noct Bytecode 1.0\n"
#define BYTECODE_FILE_MODULE_1_1_MAGIC	"Noct Bytecode 1.1\n"
#define BYTECODE_FILE_APP_PREFIX	"Noct App "
#define BYTECODE_FILE_APP_1_0_MAGIC	"Noct App 1.0\n"
#define BYTECODE_FILE_MAX_RECORD_COUNT	4096U
#define BYTECODE_FILE_FAST_SIGNATURE_VERSION	1U
#define BYTECODE_FILE_FAST_RANK_MAX	8U
#define BYTECODE_FILE_FAST_EXTENT_CONST	1
#define BYTECODE_FILE_FAST_EXTENT_PARAM	2
#define BYTECODE_FILE_FAST_RETURN_VOID	(-2)

/*
 * Bitmask of optional per-function metadata sections.
 *
 * The parser tracks seen bits in a mask to reject duplicate optional sections
 * and to verify that fast-function metadata includes all required contracts.
 */
enum bytecode_file_optional_section {
	BYTECODE_FILE_PARAM_TYPES = 1U << 0,
	BYTECODE_FILE_PARAM_PACKED_TYPES = 1U << 1,
	BYTECODE_FILE_PARAM_RESTRICTED = 1U << 2,
	BYTECODE_FILE_RETURN_TYPE = 1U << 3,
	BYTECODE_FILE_VECTOR_OPS = 1U << 4,
	BYTECODE_FILE_FMA_OPS = 1U << 5,
	BYTECODE_FILE_FUNCTION_KIND = 1U << 6,
	BYTECODE_FILE_FAST_SIGNATURE = 1U << 7
};

/*
 * Bounded cursor over a caller-owned bytecode or application buffer.
 *
 * A parser instance lives on the stack during one inspection call and bounds
 * embedded module parsing by narrowing its limit to each module span.
 */
struct bytecode_file_parser {
	const uint8_t *data;
	size_t size;
	size_t pos;
	size_t limit;
	char line[BYTECODE_FILE_LINE_SIZE];
	struct bytecode_file_error *error;
};

static bool bytecode_file_has_prefix(const uint8_t *data, size_t size, const char *prefix);
static void bytecode_file_reset_error(struct bytecode_file_error *error);
static bool bytecode_file_fail(struct bytecode_file_parser *parser, const char *message);
static bool bytecode_file_read_line(struct bytecode_file_parser *parser);
static bool bytecode_file_expect_line(struct bytecode_file_parser *parser, const char *expected);
static bool bytecode_file_parse_u32(const char *text, uint32_t *value);
static bool bytecode_file_parse_i64(const char *text, int64_t *value);
static bool bytecode_file_parse_int(const char *text, int *value);
static bool bytecode_file_count_valid(struct bytecode_file_parser *parser, uint32_t count, size_t minimum_size);
static void *bytecode_file_allocate_array(uint32_t count, size_t item_size);
static bool bytecode_file_copy_text(const char *text, char **copy);
static bool bytecode_file_read_text(struct bytecode_file_parser *parser, bool allow_empty, char **text);
static bool bytecode_file_identifier(const char *text);
static bool bytecode_file_read_identifier(struct bytecode_file_parser *parser, char **identifier);
static void bytecode_file_cleanup_function(struct bytecode_file_function *function);
static bool bytecode_file_parse_fast_signature(struct bytecode_file_parser *parser, struct bytecode_file_function *function);
static bool bytecode_file_validate_fast_metadata(const struct bytecode_file_function *function, unsigned int sections);
static unsigned int bytecode_file_get_optional_section(const char *line);
static bool bytecode_file_parse_param_section(struct bytecode_file_parser *parser, struct bytecode_file_function *function, unsigned int section);
static bool bytecode_file_parse_return_section(struct bytecode_file_parser *parser, struct bytecode_file_function *function);
static bool bytecode_file_parse_flag_section(struct bytecode_file_parser *parser, bool *flag);
static bool bytecode_file_parse_kind_section(struct bytecode_file_parser *parser, struct bytecode_file_function *function);
static bool bytecode_file_parse_function(struct bytecode_file_parser *parser, const char *module_source, struct bytecode_file_function *function);
static bool bytecode_file_parse_module(struct bytecode_file_parser *parser, size_t limit, enum bytecode_file_kind required_kind, struct bytecode_file_module *module);
static bool bytecode_file_find_binding(const struct bytecode_file_app *app, const char *name, uint32_t *module_index);
static bool bytecode_file_function_name_seen(const struct bytecode_file_app *app, uint32_t module_index, uint32_t function_index);
static bool bytecode_file_module_is_root(const struct bytecode_file_app *app, uint32_t module_index);
static bool bytecode_file_validate_app_directory(struct bytecode_file_parser *parser, const struct bytecode_file_app *app);
static bool bytecode_file_validate_app_symbols(struct bytecode_file_parser *parser, const struct bytecode_file_app *app);
static bool bytecode_file_validate_app_cycle(struct bytecode_file_parser *parser, const struct bytecode_file_app *app);
static bool bytecode_file_validate_app_reachability(struct bytecode_file_parser *parser, const struct bytecode_file_app *app);
static bool bytecode_file_validate_app(struct bytecode_file_parser *parser, const struct bytecode_file_app *app);
static bool bytecode_file_parse_app(struct bytecode_file_parser *parser, struct bytecode_file_app *app);

/*
 * Detects the bytecode file family and known version.
 */
enum bytecode_file_kind
bytecode_file_detect(
	const uint8_t *data,
	size_t size)
{
	bool matched;

	/* Matches exact versioned module headers before generic family prefixes. */
	matched = bytecode_file_has_prefix(data, size, BYTECODE_FILE_MODULE_1_0_MAGIC);
	if (matched)
		return BYTECODE_FILE_MODULE_1_0;

	/* Matches canonical 1.1 module bytecode. */
	matched = bytecode_file_has_prefix(data, size, BYTECODE_FILE_MODULE_1_1_MAGIC);
	if (matched)
		return BYTECODE_FILE_MODULE_1_1;

	/* Matches self-contained 1.0 application containers. */
	matched = bytecode_file_has_prefix(data, size, BYTECODE_FILE_APP_1_0_MAGIC);
	if (matched)
		return BYTECODE_FILE_APP_1_0;

	/* Classifies unrecognized module versions separately from source text. */
	matched = bytecode_file_has_prefix(data, size, BYTECODE_FILE_MODULE_PREFIX);
	if (matched)
		return BYTECODE_FILE_MODULE_UNKNOWN;

	/* Classifies unrecognized application container versions. */
	matched = bytecode_file_has_prefix(data, size, BYTECODE_FILE_APP_PREFIX);
	if (matched)
		return BYTECODE_FILE_APP_UNKNOWN;

	/* Reports that the buffer is not a recognized bytecode or app header. */
	return BYTECODE_FILE_UNKNOWN;
}

/*
 * Checks whether an artifact size fits the public registration interface.
 */
bool
bytecode_file_check_registration_size(
	size_t size,
	uint32_t *size_out)
{
	assert(size_out != NULL);

	/* Rejects empty artifacts that cannot hold a valid module. */
	if (size == 0)
		return false;

	/* Rejects sizes that truncate when narrowed to uint32_t. */
	*size_out = (uint32_t)size;
	if ((size_t)*size_out != size)
		return false;

	/* Succeeded: the artifact size fits in uint32_t. */
	return true;
}

/*
 * Inspects one raw Noct bytecode module.
 */
bool
bytecode_file_inspect_module(
	const uint8_t *data,
	size_t size,
	struct bytecode_file_module *module,
	struct bytecode_file_error *error)
{
	struct bytecode_file_parser parser;
	enum bytecode_file_kind kind;
	bool parsed;

	assert(module != NULL);
	assert(error != NULL);

	/* Initializes caller-owned output and diagnostic buffers. */
	memset(module, 0, sizeof(*module));
	bytecode_file_reset_error(error);

	/* Rejects null input buffers before inspecting header bytes. */
	if (data == NULL) {
		error->offset = 0;
		strcpy(error->message, "Bytecode data is null.");
		return false;
	}

	/* Requires a supported 1.0 or 1.1 module header. */
	kind = bytecode_file_detect(data, size);
	if (kind != BYTECODE_FILE_MODULE_1_0 && kind != BYTECODE_FILE_MODULE_1_1) {
		error->offset = 0;
		strcpy(error->message, "Unsupported or malformed bytecode version.");
		return false;
	}

	/* Initializes the parser cursor over the full module buffer. */
	parser.data = data;
	parser.size = size;
	parser.pos = 0;
	parser.limit = size;
	parser.line[0] = '\0';
	parser.error = error;

	/* Parses the module and cleans up partial allocations on failure. */
	parsed = bytecode_file_parse_module(&parser, size, kind, module);
	if (!parsed) {
		bytecode_file_cleanup_module(module);
		return false;
	}

	/* Succeeded: the module descriptor is populated and validated. */
	return true;
}

/*
 * Inspects one raw Noct application container.
 */
bool
bytecode_file_inspect_app(
	const uint8_t *data,
	size_t size,
	struct bytecode_file_app *app,
	struct bytecode_file_error *error)
{
	struct bytecode_file_parser parser;
	enum bytecode_file_kind kind;
	bool parsed;

	assert(app != NULL);
	assert(error != NULL);

	/* Initializes caller-owned output and diagnostic buffers. */
	memset(app, 0, sizeof(*app));
	bytecode_file_reset_error(error);

	/* Rejects null input buffers before inspecting header bytes. */
	if (data == NULL) {
		error->offset = 0;
		strcpy(error->message, "Application data is null.");
		return false;
	}

	/* Requires a supported 1.0 application container header. */
	kind = bytecode_file_detect(data, size);
	if (kind != BYTECODE_FILE_APP_1_0) {
		error->offset = 0;
		strcpy(error->message, "Unsupported or malformed application version.");
		return false;
	}

	/* Initializes the parser cursor over the full container buffer. */
	parser.data = data;
	parser.size = size;
	parser.pos = 0;
	parser.limit = size;
	parser.line[0] = '\0';
	parser.error = error;

	/* Parses and validates the container, releasing partial state on failure. */
	parsed = bytecode_file_parse_app(&parser, app);
	if (!parsed) {
		bytecode_file_cleanup_app(app);
		return false;
	}

	/* Succeeded: the application descriptor is populated and validated. */
	return true;
}

/*
 * Releases an inspected bytecode module.
 */
void
bytecode_file_cleanup_module(
	struct bytecode_file_module *module)
{
	uint32_t i;

	/* Ignores null module pointers during error-path cleanup. */
	if (module == NULL)
		return;

	/* Releases the owned module source name. */
	noct_free(module->source);

	/* Releases every owned require name allocated before any parse failure. */
	if (module->require_name != NULL) {
		for (i = 0; i < module->require_count; i++)
			noct_free(module->require_name[i]);
	}
	noct_free(module->require_name);

	/* Releases every owned function descriptor allocated before any failure. */
	if (module->function != NULL) {
		for (i = 0; i < module->function_count; i++)
			bytecode_file_cleanup_function(&module->function[i]);
	}
	noct_free(module->function);

	/* Clears the caller-owned descriptor so cleanup is idempotent. */
	memset(module, 0, sizeof(*module));
}

/*
 * Releases an inspected application container.
 */
void
bytecode_file_cleanup_app(
	struct bytecode_file_app *app)
{
	uint32_t i;

	/* Ignores null application pointers during error-path cleanup. */
	if (app == NULL)
		return;

	/* Releases every embedded module descriptor. */
	if (app->module != NULL) {
		for (i = 0; i < app->module_count; i++)
			bytecode_file_cleanup_module(&app->module[i]);
	}
	noct_free(app->module);

	/* Releases every owned binding name. */
	if (app->binding != NULL) {
		for (i = 0; i < app->binding_count; i++)
			noct_free(app->binding[i].module_name);
	}
	noct_free(app->binding);

	/* Releases the root index array and resets the descriptor. */
	noct_free(app->root_index);
	memset(app, 0, sizeof(*app));
}

/* Test whether an explicit byte span begins with a fixed string. */
static bool
bytecode_file_has_prefix(
	const uint8_t *data,
	size_t size,
	const char *prefix)
{
	size_t prefix_size;
	int cmp;

	/* Rejects missing buffer or prefix pointers. */
	if (data == NULL || prefix == NULL)
		return false;

	/* Rejects spans shorter than the expected prefix. */
	prefix_size = strlen(prefix);
	if (size < prefix_size)
		return false;

	/* Compares the leading bytes against the fixed prefix. */
	cmp = memcmp(data, prefix, prefix_size);
	if (cmp != 0)
		return false;

	/* Succeeded: the byte span starts with the prefix. */
	return true;
}

/* Clear a caller-owned diagnostic before one inspection. */
static void
bytecode_file_reset_error(
	struct bytecode_file_error *error)
{
	assert(error != NULL);

	/* Clears the byte offset and error message string. */
	error->offset = 0;
	error->message[0] = '\0';
}

/* Record the first precise parser failure. */
static bool
bytecode_file_fail(
	struct bytecode_file_parser *parser,
	const char *message)
{
	size_t length;

	assert(parser != NULL);
	assert(parser->error != NULL);
	assert(message != NULL);

	/* Preserves the earliest failure rather than overwriting it. */
	if (parser->error->message[0] != '\0')
		return false;

	/* Records the current parser offset and bounded message. */
	parser->error->offset = parser->pos;
	length = strlen(message);
	if (length >= sizeof(parser->error->message))
		length = sizeof(parser->error->message) - 1;
	memcpy(parser->error->message, message, length);
	parser->error->message[length] = '\0';

	/* Always returns false so callers can propagate parse failure. */
	return false;
}

/* Read one LF-terminated metadata line without accepting CR or NUL. */
static bool
bytecode_file_read_line(
	struct bytecode_file_parser *parser)
{
	size_t length;
	uint8_t ch;

	assert(parser != NULL);

	/* Consumes bytes through the required LF terminator. */
	length = 0;
	while (parser->pos < parser->limit) {
		ch = parser->data[parser->pos];
		parser->pos++;

		/* Terminates the line buffer on LF. */
		if (ch == '\n') {
			parser->line[length] = '\0';
			return true;
		}

		/* Rejects embedded NUL bytes inside metadata lines. */
		if (ch == '\0') {
			bytecode_file_fail(parser, "NUL in bytecode metadata.");
			return false;
		}

		/* Rejects CR bytes to enforce strict LF-only framing. */
		if (ch == '\r') {
			bytecode_file_fail(parser, "CR in bytecode metadata.");
			return false;
		}

		/* Rejects lines that exceed the fixed line buffer. */
		if (length >= sizeof(parser->line) - 1) {
			bytecode_file_fail(parser, "Bytecode metadata line is too long.");
			return false;
		}

		parser->line[length] = (char)ch;
		length++;
	}

	/* Reports an unterminated metadata line at EOF or module limit. */
	bytecode_file_fail(parser, "Truncated bytecode metadata line.");
	return false;
}

/* Read and compare one exact metadata line. */
static bool
bytecode_file_expect_line(
	struct bytecode_file_parser *parser,
	const char *expected)
{
	bool read_ok;
	int cmp;

	/* Reads the next metadata line from the parser. */
	read_ok = bytecode_file_read_line(parser);
	if (!read_ok)
		return false;

	/* Verifies that the line matches the expected section label. */
	cmp = strcmp(parser->line, expected);
	if (cmp != 0) {
		bytecode_file_fail(parser, "Unexpected bytecode metadata section.");
		return false;
	}

	/* Succeeded: the expected metadata line was read. */
	return true;
}

/* Parse one strict unsigned 32-bit decimal. */
static bool
bytecode_file_parse_u32(
	const char *text,
	uint32_t *value)
{
	uint32_t result;
	uint32_t digit;

	assert(value != NULL);

	/* Rejects null or empty numeric strings. */
	if (text == NULL || text[0] == '\0')
		return false;

	/* Accumulates every digit with an explicit overflow check. */
	result = 0;
	while (*text != '\0') {
		/* Rejects any non-decimal character. */
		if (*text < '0' || *text > '9')
			return false;

		/* Checks for uint32_t overflow before multiplying by ten. */
		digit = (uint32_t)(*text - '0');
		if (result > (UINT32_MAX - digit) / 10U)
			return false;

		result = result * 10U + digit;
		text++;
	}

	/* Publishes the parsed unsigned integer. */
	*value = result;

	/* Succeeded: the decimal string parsed as uint32_t. */
	return true;
}

/* Parse one strict signed 64-bit decimal. */
static bool
bytecode_file_parse_i64(
	const char *text,
	int64_t *value)
{
	uint64_t result;
	uint64_t limit;
	uint64_t digit;
	bool negative;

	assert(value != NULL);

	/* Rejects null or empty numeric strings. */
	if (text == NULL || text[0] == '\0')
		return false;

	/* Consumes an optional leading minus sign. */
	negative = false;
	if (*text == '-') {
		negative = true;
		text++;
		if (*text == '\0')
			return false;
	}

	/* Sets the unsigned magnitude limit for positive or negative values. */
	limit = (uint64_t)INT64_MAX;
	if (negative)
		limit++;

	/* Accumulates the magnitude without overflowing its unsigned form. */
	result = 0;
	while (*text != '\0') {
		/* Rejects any non-decimal character. */
		if (*text < '0' || *text > '9')
			return false;

		/* Checks for magnitude overflow before multiplying by ten. */
		digit = (uint64_t)(unsigned int)(*text - '0');
		if (result > (limit - digit) / 10U)
			return false;

		result = result * 10U + digit;
		text++;
	}

	/* Converts the validated magnitude back to signed int64_t. */
	if (!negative) {
		*value = (int64_t)result;
	} else if (result == limit) {
		*value = INT64_MIN;
	} else {
		*value = -(int64_t)result;
	}

	/* Succeeded: the decimal string parsed as int64_t. */
	return true;
}

/* Parse one strict signed native integer. */
static bool
bytecode_file_parse_int(
	const char *text,
	int *value)
{
	int64_t result;
	bool parsed;

	assert(value != NULL);

	/* Parses the text as int64_t first to detect range overflow. */
	parsed = bytecode_file_parse_i64(text, &result);
	if (!parsed)
		return false;

	/* Rejects values outside the native int range. */
	if (result < (int64_t)INT_MIN || result > (int64_t)INT_MAX)
		return false;

	/* Publishes the narrowed native int value. */
	*value = (int)result;

	/* Succeeded: the decimal string parsed as int. */
	return true;
}

/* Bound one untrusted record count by input size and validation cost. */
static bool
bytecode_file_count_valid(
	struct bytecode_file_parser *parser,
	uint32_t count,
	size_t minimum_size)
{
	size_t remaining;

	assert(minimum_size > 0);

	/* Enforces the hard upper bound on record counts. */
	if (count > BYTECODE_FILE_MAX_RECORD_COUNT)
		return false;

	/* Rejects an invalid parser cursor position. */
	if (parser->pos > parser->limit)
		return false;

	/* Rejects counts that exceed the remaining input bytes. */
	remaining = parser->limit - parser->pos;
	if ((size_t)count > remaining / minimum_size)
		return false;

	/* Succeeded: the record count is bounded by the remaining input. */
	return true;
}

/* Allocate one zero-cleared count-sized table safely. */
static void *
bytecode_file_allocate_array(
	uint32_t count,
	size_t item_size)
{
	void *table;

	assert(item_size > 0);

	/* Returns NULL without allocating for zero-element tables. */
	if (count == 0)
		return NULL;

	/* Guards against size_t multiplication overflow. */
	if ((size_t)count > SIZE_MAX / item_size)
		return NULL;

	/* Allocates and zero-initializes the requested array. */
	table = noct_calloc((size_t)count, item_size);
	if (table == NULL)
		return NULL;

	/* Succeeded: returns the zero-cleared array. */
	return table;
}

/* Copy one validated metadata line into owned memory. */
static bool
bytecode_file_copy_text(
	const char *text,
	char **copy)
{
	size_t length;

	assert(text != NULL);
	assert(copy != NULL);

	/* Allocates an exact-sized copy of the NUL-terminated string. */
	length = strlen(text);
	*copy = noct_malloc(length + 1);
	if (*copy == NULL)
		return false;

	memcpy(*copy, text, length + 1);

	/* Succeeded: the text copy is allocated and populated. */
	return true;
}

/* Read one metadata string into owned memory. */
static bool
bytecode_file_read_text(
	struct bytecode_file_parser *parser,
	bool allow_empty,
	char **text)
{
	bool read_ok;
	bool copied;

	assert(text != NULL);

	/* Reads the next metadata line. */
	read_ok = bytecode_file_read_line(parser);
	if (!read_ok)
		return false;

	/* Rejects empty strings when the section requires a non-empty name. */
	if (!allow_empty && parser->line[0] == '\0') {
		bytecode_file_fail(parser, "Empty bytecode metadata name.");
		return false;
	}

	/* Copies the line into caller-owned heap memory. */
	copied = bytecode_file_copy_text(parser->line, text);
	if (!copied) {
		bytecode_file_fail(parser, "Out of memory inspecting bytecode.");
		return false;
	}

	/* Succeeded: the metadata string was read and copied. */
	return true;
}

/* Test whether one string uses the source-language identifier alphabet. */
static bool
bytecode_file_identifier(
	const char *text)
{
	const unsigned char *cursor;

	/* Rejects null or empty identifiers. */
	if (text == NULL || text[0] == '\0')
		return false;

	/* Checks every byte against the lexer symbol alphabet. */
	cursor = (const unsigned char *)text;
	while (*cursor != '\0') {
		if ((*cursor < (unsigned char)'a' || *cursor > (unsigned char)'z') &&
		    (*cursor < (unsigned char)'A' || *cursor > (unsigned char)'Z') &&
		    (*cursor < (unsigned char)'0' || *cursor > (unsigned char)'9') &&
		    *cursor != (unsigned char)'_') {
			return false;
		}
		cursor++;
	}

	/* Succeeded: all characters belong to the identifier alphabet. */
	return true;
}

/* Read one owned module identifier. */
static bool
bytecode_file_read_identifier(
	struct bytecode_file_parser *parser,
	char **identifier)
{
	bool read_ok;
	bool valid;

	/* Reads a non-empty string from the parser. */
	read_ok = bytecode_file_read_text(parser, false, identifier);
	if (!read_ok)
		return false;

	/* Validates that the string uses only identifier characters. */
	valid = bytecode_file_identifier(*identifier);
	if (!valid) {
		bytecode_file_fail(parser, "Invalid bytecode module identifier.");
		return false;
	}

	/* Succeeded: the identifier is read and validated. */
	return true;
}

/* Release one partially or completely inspected function. */
static void
bytecode_file_cleanup_function(
	struct bytecode_file_function *function)
{
	uint32_t i;

	/* Ignores null function pointers during partial cleanup. */
	if (function == NULL)
		return;

	/* Releases the owned function and source names. */
	noct_free(function->name);
	noct_free(function->source);

	/* Releases every owned parameter name. */
	if (function->param_name != NULL) {
		for (i = 0; i < function->param_count; i++)
			noct_free(function->param_name[i]);
	}

	/* Releases the per-parameter metadata arrays. */
	noct_free(function->param_name);
	noct_free(function->param_type);
	noct_free(function->param_packed_type);
	noct_free(function->param_restricted);
#if defined(NOCT_USE_OPTIMIZER)
	/* Releases the optimizer fast-signature structure. */
	fast_info_free(function->fast_info);
#endif

	/* Clears the descriptor so cleanup is idempotent. */
	memset(function, 0, sizeof(*function));
}

/* Read and validate one exact fast signature section. */
static bool
bytecode_file_parse_fast_signature(
	struct bytecode_file_parser *parser,
	struct bytecode_file_function *function)
{
#if defined(NOCT_USE_OPTIMIZER)
	struct fast_signature *signature;
	struct fast_param_contract *contract;
	struct fast_extent *extent;
	uint32_t unsigned_value;
	int signed_value;
	int64_t signed_long;
	uint32_t i;
	uint32_t axis;
	bool ok;

	/* Rejects duplicate fast signature sections on the same function. */
	signature = NULL;
	if (function->fast_info != NULL) {
		bytecode_file_fail(parser, "Duplicate fast signature data.");
		return false;
	}

	/* Allocates and attaches the fast signature structure. */
	signature = noct_malloc(sizeof(*signature));
	if (signature == NULL) {
		bytecode_file_fail(parser, "Out of memory inspecting fast signature.");
		return false;
	}
	fast_signature_init(signature);
	function->fast_info = signature;

	/* Reads and validates the fast signature format version. */
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_u32(parser->line, &unsigned_value);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid fast signature version.");
		return false;
	}
	if (unsigned_value != BYTECODE_FILE_FAST_SIGNATURE_VERSION) {
		bytecode_file_fail(parser, "Unsupported fast signature version.");
		return false;
	}
	signature->version = unsigned_value;

	/* Reads and requires the fast signature validity flag to be 1. */
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_u32(parser->line, &unsigned_value);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid fast signature validity flag.");
		return false;
	}
	if (unsigned_value != 1) {
		bytecode_file_fail(parser, "Invalid fast signature validity flag.");
		return false;
	}

	/* Reads and checks the fast signature parameter count. */
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_u32(parser->line, &unsigned_value);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid fast signature parameter count.");
		return false;
	}
	if (unsigned_value != function->param_count || unsigned_value > NOCT_ARG_MAX) {
		bytecode_file_fail(parser, "Fast signature parameter count mismatch.");
		return false;
	}
	signature->param_count = unsigned_value;

	/* Reads the fast signature return type code. */
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_int(parser->line, &signature->return_type);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid fast signature return type.");
		return false;
	}

	/* Allocates the per-parameter fast contract array. */
	signature->param = bytecode_file_allocate_array(signature->param_count, sizeof(*signature->param));
	if (signature->param_count > 0 && signature->param == NULL) {
		bytecode_file_fail(parser, "Out of memory inspecting fast signature.");
		return false;
	}

	/* Reads every parameter contract and its exact-rank extent table. */
	for (i = 0; i < signature->param_count; i++) {
		contract = &signature->param[i];

		/* Reads the parameter value type code. */
		ok = bytecode_file_read_line(parser);
		if (!ok)
			return false;
		ok = bytecode_file_parse_int(parser->line, &contract->value_type);
		if (!ok) {
			bytecode_file_fail(parser, "Invalid fast signature parameter type.");
			return false;
		}

		/* Reads the parameter packed type code. */
		ok = bytecode_file_read_line(parser);
		if (!ok)
			return false;
		ok = bytecode_file_parse_int(parser->line, &contract->packed_type);
		if (!ok) {
			bytecode_file_fail(parser, "Invalid fast signature Packed type.");
			return false;
		}

		/* Reads and validates the parameter restricted flag. */
		ok = bytecode_file_read_line(parser);
		if (!ok)
			return false;
		ok = bytecode_file_parse_u32(parser->line, &unsigned_value);
		if (!ok) {
			bytecode_file_fail(parser, "Invalid fast signature restricted flag.");
			return false;
		}
		if (unsigned_value > 1) {
			bytecode_file_fail(parser, "Invalid fast signature restricted flag.");
			return false;
		}
		contract->restricted = false;
		if (unsigned_value != 0)
			contract->restricted = true;

		/* Reads and bounds the tensor rank for this parameter. */
		ok = bytecode_file_read_line(parser);
		if (!ok)
			return false;
		ok = bytecode_file_parse_u32(parser->line, &contract->rank);
		if (!ok) {
			bytecode_file_fail(parser, "Invalid fast signature rank.");
			return false;
		}
		if (contract->rank > BYTECODE_FILE_FAST_RANK_MAX) {
			bytecode_file_fail(parser, "Fast signature rank is too large.");
			return false;
		}

		/* Allocates the per-axis extent array for this parameter. */
		contract->extent = bytecode_file_allocate_array(contract->rank, sizeof(*contract->extent));
		if (contract->rank > 0 && contract->extent == NULL) {
			bytecode_file_fail(parser, "Out of memory inspecting fast signature.");
			return false;
		}

		/* Reads every constant or parameter-dependent extent. */
		for (axis = 0; axis < contract->rank; axis++) {
			extent = &contract->extent[axis];

			/* Reads the extent kind tag. */
			ok = bytecode_file_read_line(parser);
			if (!ok)
				return false;
			ok = bytecode_file_parse_int(parser->line, &signed_value);
			if (!ok) {
				bytecode_file_fail(parser, "Invalid fast signature extent kind.");
				return false;
			}
			extent->kind = signed_value;

			/* Reads the extent payload line. */
			ok = bytecode_file_read_line(parser);
			if (!ok)
				return false;

			/* Parses constant or parameter-indexed extent bounds. */
			if (extent->kind == BYTECODE_FILE_FAST_EXTENT_CONST) {
				ok = bytecode_file_parse_i64(parser->line, &signed_long);
				if (!ok) {
					bytecode_file_fail(parser, "Invalid constant fast extent.");
					return false;
				}
				extent->value.constant = signed_long;
			} else if (extent->kind == BYTECODE_FILE_FAST_EXTENT_PARAM) {
				ok = bytecode_file_parse_u32(parser->line, &unsigned_value);
				if (!ok) {
					bytecode_file_fail(parser, "Invalid parameter fast extent.");
					return false;
				}
				extent->value.param_index = unsigned_value;
			} else {
				bytecode_file_fail(parser, "Unsupported fast signature extent kind.");
				return false;
			}
		}
	}

	/* Marks the signature valid and checks optimizer layout invariants. */
	signature->valid = true;
	ok = fast_signature_valid(signature);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid fast signature layout.");
		return false;
	}

	/* Succeeded: the fast signature section is parsed and valid. */
	return true;
#else
	uint32_t param_count;
	uint32_t rank;
	uint32_t unsigned_value;
	int signed_value;
	int64_t signed_long;
	uint32_t i;
	uint32_t axis;
	bool ok;

	/* Reads and validates the fast signature format version. */
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_u32(parser->line, &unsigned_value);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid fast signature version.");
		return false;
	}
	if (unsigned_value != BYTECODE_FILE_FAST_SIGNATURE_VERSION) {
		bytecode_file_fail(parser, "Unsupported fast signature version.");
		return false;
	}

	/* Reads and requires the fast signature validity flag to be 1. */
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_u32(parser->line, &unsigned_value);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid fast signature validity flag.");
		return false;
	}
	if (unsigned_value != 1U) {
		bytecode_file_fail(parser, "Invalid fast signature validity flag.");
		return false;
	}

	/* Reads and checks the fast signature parameter count. */
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_u32(parser->line, &param_count);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid fast signature parameter count.");
		return false;
	}
	if (param_count != function->param_count || param_count > NOCT_ARG_MAX) {
		bytecode_file_fail(parser, "Fast signature parameter count mismatch.");
		return false;
	}

	/* Reads the fast signature return type code. */
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_int(parser->line, &signed_value);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid fast signature return type.");
		return false;
	}

	/* Consumes and validates the optimizer-owned contract representation. */
	for (i = 0; i < param_count; i++) {
		/* Reads the parameter value type code. */
		ok = bytecode_file_read_line(parser);
		if (!ok)
			return false;
		ok = bytecode_file_parse_int(parser->line, &signed_value);
		if (!ok) {
			bytecode_file_fail(parser, "Invalid fast signature parameter type.");
			return false;
		}

		/* Reads the parameter packed type code. */
		ok = bytecode_file_read_line(parser);
		if (!ok)
			return false;
		ok = bytecode_file_parse_int(parser->line, &signed_value);
		if (!ok) {
			bytecode_file_fail(parser, "Invalid fast signature Packed type.");
			return false;
		}

		/* Reads and validates the parameter restricted flag. */
		ok = bytecode_file_read_line(parser);
		if (!ok)
			return false;
		ok = bytecode_file_parse_u32(parser->line, &unsigned_value);
		if (!ok) {
			bytecode_file_fail(parser, "Invalid fast signature restricted flag.");
			return false;
		}
		if (unsigned_value > 1U) {
			bytecode_file_fail(parser, "Invalid fast signature restricted flag.");
			return false;
		}

		/* Reads and bounds the tensor rank for this parameter. */
		ok = bytecode_file_read_line(parser);
		if (!ok)
			return false;
		ok = bytecode_file_parse_u32(parser->line, &rank);
		if (!ok) {
			bytecode_file_fail(parser, "Invalid fast signature rank.");
			return false;
		}
		if (rank > BYTECODE_FILE_FAST_RANK_MAX) {
			bytecode_file_fail(parser, "Fast signature rank is too large.");
			return false;
		}

		/* Consumes every exact-shape extent in this parameter. */
		for (axis = 0; axis < rank; axis++) {
			/* Reads the extent kind tag. */
			ok = bytecode_file_read_line(parser);
			if (!ok)
				return false;
			ok = bytecode_file_parse_int(parser->line, &signed_value);
			if (!ok) {
				bytecode_file_fail(parser, "Invalid fast signature extent kind.");
				return false;
			}

			/* Reads the extent payload line. */
			ok = bytecode_file_read_line(parser);
			if (!ok)
				return false;

			/* Parses constant or parameter-indexed extent bounds. */
			if (signed_value == BYTECODE_FILE_FAST_EXTENT_CONST) {
				ok = bytecode_file_parse_i64(parser->line, &signed_long);
				if (!ok) {
					bytecode_file_fail(parser, "Invalid constant fast extent.");
					return false;
				}
			} else if (signed_value == BYTECODE_FILE_FAST_EXTENT_PARAM) {
				ok = bytecode_file_parse_u32(parser->line, &unsigned_value);
				if (!ok) {
					bytecode_file_fail(parser, "Invalid parameter fast extent.");
					return false;
				}
				if (unsigned_value >= param_count) {
					bytecode_file_fail(parser, "Invalid parameter fast extent.");
					return false;
				}
			} else {
				bytecode_file_fail(parser, "Unsupported fast signature extent kind.");
				return false;
			}
		}
	}

	/* Succeeded: the fast signature section is syntactically valid. */
	return true;
#endif
}

/* Cross-check a fast signature against ordinary function metadata. */
static bool
bytecode_file_validate_fast_metadata(
	const struct bytecode_file_function *function,
	unsigned int sections)
{
#if defined(NOCT_USE_OPTIMIZER)
	const struct fast_signature *signature;
	const struct fast_param_contract *contract;
	uint32_t i;
	bool valid;

	/* Retrieves the parsed fast signature and requires fast metadata bits. */
	signature = fast_info_signature(function->fast_info);
	if (!function->is_fast)
		return false;
	if ((sections & BYTECODE_FILE_FAST_SIGNATURE) == 0)
		return false;
	if (!signature->valid)
		return false;

	/* Verifies optimizer-level signature consistency. */
	valid = fast_signature_valid(signature);
	if (!valid)
		return false;

	/* Requires matching parameter counts and ordinary type sections. */
	if (signature->param_count != function->param_count)
		return false;
	if (function->param_count > 0 && (sections & BYTECODE_FILE_PARAM_TYPES) == 0)
		return false;
	if ((sections & BYTECODE_FILE_RETURN_TYPE) == 0)
		return false;

	/* Verifies that the return contract matches ordinary return metadata. */
	if (signature->return_type != function->return_type)
		return false;
	if (function->return_packed_type != -1)
		return false;
	if (function->return_type == BYTECODE_FILE_FAST_RETURN_VOID && function->return_type_checked)
		return false;

	/* Matches every ordinary parameter entry to its exact contract. */
	for (i = 0; i < function->param_count; i++) {
		contract = &signature->param[i];

		if (contract->value_type != function->param_type[i])
			return false;
		if (contract->packed_type != function->param_packed_type[i])
			return false;
		if (contract->restricted != function->param_restricted[i])
			return false;
	}

	/* Succeeded: the fast signature matches ordinary metadata. */
	return true;
#else
	/* Requires fast function metadata and both parameter and return sections. */
	if (!function->is_fast)
		return false;
	if ((sections & BYTECODE_FILE_FAST_SIGNATURE) == 0)
		return false;
	if (function->param_count > 0 && (sections & BYTECODE_FILE_PARAM_TYPES) == 0)
		return false;
	if ((sections & BYTECODE_FILE_RETURN_TYPE) == 0)
		return false;
	if (function->return_packed_type != -1)
		return false;
	if (function->return_type == BYTECODE_FILE_FAST_RETURN_VOID && function->return_type_checked)
		return false;

	/* Succeeded: the non-optimizer fast metadata checks passed. */
	return true;
#endif
}

/* Map one optional section label to its duplicate-check bit. */
static unsigned int
bytecode_file_get_optional_section(
	const char *line)
{
	int cmp;

	/* Matches parameter type metadata. */
	cmp = strcmp(line, "Parameter Types");
	if (cmp == 0)
		return BYTECODE_FILE_PARAM_TYPES;

	/* Matches parameter packed type metadata. */
	cmp = strcmp(line, "Parameter Packed Types");
	if (cmp == 0)
		return BYTECODE_FILE_PARAM_PACKED_TYPES;

	/* Matches parameter restrict-qualifier metadata. */
	cmp = strcmp(line, "Parameter Restricted");
	if (cmp == 0)
		return BYTECODE_FILE_PARAM_RESTRICTED;

	/* Matches return type metadata. */
	cmp = strcmp(line, "Return Type");
	if (cmp == 0)
		return BYTECODE_FILE_RETURN_TYPE;

	/* Matches vector operation flag metadata. */
	cmp = strcmp(line, "Vector Ops");
	if (cmp == 0)
		return BYTECODE_FILE_VECTOR_OPS;

	/* Matches fused multiply-add flag metadata. */
	cmp = strcmp(line, "FMA Ops");
	if (cmp == 0)
		return BYTECODE_FILE_FMA_OPS;

	/* Matches function kind metadata. */
	cmp = strcmp(line, "Function Kind");
	if (cmp == 0)
		return BYTECODE_FILE_FUNCTION_KIND;

	/* Matches fast signature contract metadata. */
	cmp = strcmp(line, "Fast Signature");
	if (cmp == 0)
		return BYTECODE_FILE_FAST_SIGNATURE;

	/* Reports an unrecognized optional section header. */
	return 0;
}

/* Read one parameter-wide optional metadata section. */
static bool
bytecode_file_parse_param_section(
	struct bytecode_file_parser *parser,
	struct bytecode_file_function *function,
	unsigned int section)
{
	uint32_t value;
	int signed_value;
	uint32_t i;
	bool ok;

	/* Reads one metadata entry for every parameter. */
	for (i = 0; i < function->param_count; i++) {
		ok = bytecode_file_read_line(parser);
		if (!ok)
			return false;

		/* Parses either a boolean restricted flag or a signed type code. */
		if (section == BYTECODE_FILE_PARAM_RESTRICTED) {
			ok = bytecode_file_parse_u32(parser->line, &value);
			if (!ok) {
				bytecode_file_fail(parser, "Invalid parameter restricted flag.");
				return false;
			}
			if (value > 1) {
				bytecode_file_fail(parser, "Invalid parameter restricted flag.");
				return false;
			}
			function->param_restricted[i] = false;
			if (value != 0)
				function->param_restricted[i] = true;
		} else {
			ok = bytecode_file_parse_int(parser->line, &signed_value);
			if (!ok) {
				bytecode_file_fail(parser, "Invalid parameter type metadata.");
				return false;
			}

			if (section == BYTECODE_FILE_PARAM_TYPES)
				function->param_type[i] = signed_value;
			else
				function->param_packed_type[i] = signed_value;
		}
	}

	/* Succeeded: all parameter metadata entries were parsed. */
	return true;
}

/* Read the three-value return metadata section. */
static bool
bytecode_file_parse_return_section(
	struct bytecode_file_parser *parser,
	struct bytecode_file_function *function)
{
	uint32_t flag;
	bool ok;

	/* Reads the return value type code. */
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_int(parser->line, &function->return_type);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid function return type.");
		return false;
	}

	/* Reads the return packed type code. */
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_int(parser->line, &function->return_packed_type);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid function return Packed type.");
		return false;
	}

	/* Reads and validates the return-type-checked flag. */
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_u32(parser->line, &flag);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid return type checked flag.");
		return false;
	}
	if (flag > 1) {
		bytecode_file_fail(parser, "Invalid return type checked flag.");
		return false;
	}
	function->return_type_checked = false;
	if (flag != 0)
		function->return_type_checked = true;

	/* Succeeded: the return metadata section is parsed. */
	return true;
}

/* Read one strict Boolean optional metadata section. */
static bool
bytecode_file_parse_flag_section(
	struct bytecode_file_parser *parser,
	bool *flag)
{
	uint32_t value;
	bool ok;

	/* Reads and validates a 0-or-1 boolean flag line. */
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_u32(parser->line, &value);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid bytecode metadata flag.");
		return false;
	}
	if (value > 1) {
		bytecode_file_fail(parser, "Invalid bytecode metadata flag.");
		return false;
	}

	/* Converts the validated integer flag to a C boolean. */
	*flag = false;
	if (value != 0)
		*flag = true;

	/* Succeeded: the boolean metadata flag was parsed. */
	return true;
}

/* Read the function-kind metadata section. */
static bool
bytecode_file_parse_kind_section(
	struct bytecode_file_parser *parser,
	struct bytecode_file_function *function)
{
	uint32_t kind;
	bool ok;

	/* Reads and validates the function kind tag (0 = normal, 1 = fast). */
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_u32(parser->line, &kind);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid bytecode function kind.");
		return false;
	}
	if (kind > 1) {
		bytecode_file_fail(parser, "Unsupported bytecode function kind.");
		return false;
	}

	/* Records whether the function is marked __fast. */
	function->is_fast = false;
	if (kind == 1)
		function->is_fast = true;

	/* Succeeded: the function kind was parsed. */
	return true;
}

/* Read one complete function descriptor and its borrowed opcode span. */
static bool
bytecode_file_parse_function(
	struct bytecode_file_parser *parser,
	const char *module_source,
	struct bytecode_file_function *function)
{
	unsigned int sections;
	unsigned int section;
	uint32_t value;
	uint32_t i;
	int cmp;
	bool ok;

	/* Initializes absent return type defaults. */
	function->return_type = -1;
	function->return_packed_type = -1;

	/* Reads the required function header and function name. */
	ok = bytecode_file_expect_line(parser, "Begin Function");
	if (!ok)
		return false;
	ok = bytecode_file_expect_line(parser, "Name");
	if (!ok)
		return false;
	ok = bytecode_file_read_text(parser, false, &function->name);
	if (!ok)
		return false;

	/* Reads an optional per-function Source override or inherits module_source. */
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	cmp = strcmp(parser->line, "Source");
	if (cmp == 0) {
		ok = bytecode_file_read_text(parser, false, &function->source);
		if (!ok)
			return false;
		ok = bytecode_file_read_line(parser);
		if (!ok)
			return false;
	} else {
		ok = bytecode_file_copy_text(module_source, &function->source);
		if (!ok) {
			bytecode_file_fail(parser, "Out of memory inspecting bytecode.");
			return false;
		}
	}

	/* Requires the Parameters section immediately after Name/Source. */
	cmp = strcmp(parser->line, "Parameters");
	if (cmp != 0) {
		bytecode_file_fail(parser, "Missing function parameters section.");
		return false;
	}

	/* Reads and bounds the parameter count. */
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_u32(parser->line, &function->param_count);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid function parameter count.");
		return false;
	}
	if (function->param_count > NOCT_ARG_MAX) {
		bytecode_file_fail(parser, "Too many function parameters.");
		return false;
	}

	/* Allocates the per-parameter metadata arrays. */
	function->param_name = bytecode_file_allocate_array(function->param_count, sizeof(*function->param_name));
	if (function->param_count > 0 && function->param_name == NULL) {
		bytecode_file_fail(parser, "Out of memory inspecting bytecode.");
		return false;
	}
	function->param_type = bytecode_file_allocate_array(function->param_count, sizeof(*function->param_type));
	if (function->param_count > 0 && function->param_type == NULL) {
		bytecode_file_fail(parser, "Out of memory inspecting bytecode.");
		return false;
	}
	function->param_packed_type = bytecode_file_allocate_array(function->param_count, sizeof(*function->param_packed_type));
	if (function->param_count > 0 && function->param_packed_type == NULL) {
		bytecode_file_fail(parser, "Out of memory inspecting bytecode.");
		return false;
	}
	function->param_restricted = bytecode_file_allocate_array(function->param_count, sizeof(*function->param_restricted));
	if (function->param_count > 0 && function->param_restricted == NULL) {
		bytecode_file_fail(parser, "Out of memory inspecting bytecode.");
		return false;
	}

	/* Establishes the absent-metadata defaults for every parameter. */
	for (i = 0; i < function->param_count; i++) {
		function->param_type[i] = -1;
		function->param_packed_type[i] = -1;
	}

	/* Reads and validates every declared parameter name. */
	for (i = 0; i < function->param_count; i++) {
		ok = bytecode_file_read_text(parser, false, &function->param_name[i]);
		if (!ok)
			return false;
		ok = bytecode_file_identifier(function->param_name[i]);
		if (!ok) {
			bytecode_file_fail(parser, "Invalid function parameter identifier.");
			return false;
		}
	}

	/* Reads the first line after parameter names to enter optional sections. */
	sections = 0;
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;

	/* Reads optional metadata sections until the required local-size section. */
	cmp = strcmp(parser->line, "Temporary Size");
	while (cmp != 0) {
		section = bytecode_file_get_optional_section(parser->line);
		if (section == 0) {
			bytecode_file_fail(parser, "Unknown function metadata section.");
			return false;
		}
		if ((sections & section) != 0) {
			bytecode_file_fail(parser, "Duplicate function metadata section.");
			return false;
		}
		sections |= section;

		/* Dispatches to the parser for the recognized optional section. */
		if (section == BYTECODE_FILE_PARAM_TYPES ||
		    section == BYTECODE_FILE_PARAM_PACKED_TYPES ||
		    section == BYTECODE_FILE_PARAM_RESTRICTED) {
			ok = bytecode_file_parse_param_section(parser, function, section);
			if (!ok)
				return false;
		} else if (section == BYTECODE_FILE_RETURN_TYPE) {
			ok = bytecode_file_parse_return_section(parser, function);
			if (!ok)
				return false;
		} else if (section == BYTECODE_FILE_VECTOR_OPS) {
			ok = bytecode_file_parse_flag_section(parser, &function->has_vector_ops);
			if (!ok)
				return false;
		} else if (section == BYTECODE_FILE_FMA_OPS) {
			ok = bytecode_file_parse_flag_section(parser, &function->has_fma_ops);
			if (!ok)
				return false;
		} else if (section == BYTECODE_FILE_FUNCTION_KIND) {
			ok = bytecode_file_parse_kind_section(parser, function);
			if (!ok)
				return false;
		} else {
			ok = bytecode_file_parse_fast_signature(parser, function);
			if (!ok)
				return false;
		}

		/* Advances to the next section header line. */
		ok = bytecode_file_read_line(parser);
		if (!ok)
			return false;
		cmp = strcmp(parser->line, "Temporary Size");
	}

	/* Validates fast-function metadata consistency when __fast is set. */
	if (function->is_fast) {
		ok = bytecode_file_validate_fast_metadata(function, sections);
		if (!ok) {
			bytecode_file_fail(parser, "Fast signature does not match function metadata.");
			return false;
		}
#if !defined(NOCT_USE_OPTIMIZER)
		bytecode_file_fail(parser, "Optimized __fast bytecode requires optimizer support.");
		return false;
#endif
	} else if ((sections & BYTECODE_FILE_FAST_SIGNATURE) != 0) {
		bytecode_file_fail(parser, "Fast signature is present on a normal function.");
		return false;
	}

	/* Reads and bounds the temporary register count. */
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_u32(parser->line, &function->tmpvar_size);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid function temporary size.");
		return false;
	}
	if (function->tmpvar_size <= function->param_count || function->tmpvar_size > LIR_TMPVAR_MAX) {
		bytecode_file_fail(parser, "Function temporary size is out of range.");
		return false;
	}

	/* Reads and validates the raw bytecode payload byte length. */
	ok = bytecode_file_expect_line(parser, "Bytecode Size");
	if (!ok)
		return false;
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_u32(parser->line, &value);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid function bytecode size.");
		return false;
	}

	/* Bounds the bytecode payload against the remaining parser span. */
	if (parser->pos > parser->limit) {
		bytecode_file_fail(parser, "Invalid bytecode parser position.");
		return false;
	}
	if ((size_t)value > parser->limit - parser->pos) {
		bytecode_file_fail(parser, "Truncated function bytecode payload.");
		return false;
	}

	/*
	 * Records a borrowed slice over the bytecode payload and advances pos.
	 * The runtime takes an empty payload only as a null pointer.
	 */
	function->bytecode.data = value != 0 ? parser->data + parser->pos : NULL;
	function->bytecode.size = value;
	parser->pos += (size_t)value;

	/* Requires an LF terminator immediately after the raw opcode bytes. */
	if (parser->pos >= parser->limit) {
		bytecode_file_fail(parser, "Missing function bytecode terminator.");
		return false;
	}
	if (parser->data[parser->pos] != (uint8_t)'\n') {
		bytecode_file_fail(parser, "Invalid function bytecode terminator.");
		return false;
	}
	parser->pos++;

	/* Verifies the closing function delimiter line. */
	ok = bytecode_file_expect_line(parser, "End Function");
	if (!ok)
		return false;

	/* Succeeded: the function descriptor and opcode slice are parsed. */
	return true;
}

/* Read one exact raw module within the parser's input buffer. */
static bool
bytecode_file_parse_module(
	struct bytecode_file_parser *parser,
	size_t limit,
	enum bytecode_file_kind required_kind,
	struct bytecode_file_module *module)
{
	size_t outer_limit;
	enum bytecode_file_kind kind;
	uint32_t count;
	uint32_t i;
	bool ok;
	bool succeeded;

	/* Rejects module boundaries outside the current parser window. */
	if (limit > parser->limit || parser->pos > limit) {
		bytecode_file_fail(parser, "Invalid embedded module boundary.");
		return false;
	}

	/* Narrows parser->limit to the embedded module span. */
	outer_limit = parser->limit;
	parser->limit = limit;
	succeeded = false;

	/* Verifies that the embedded module header matches required_kind. */
	kind = bytecode_file_detect(parser->data + parser->pos, parser->limit - parser->pos);
	if (kind != required_kind) {
		bytecode_file_fail(parser, "Unexpected embedded bytecode version.");
		goto done;
	}

	/* Consumes the exact version header line. */
	if (kind == BYTECODE_FILE_MODULE_1_0) {
		ok = bytecode_file_expect_line(parser, "Noct Bytecode 1.0");
		if (!ok)
			goto done;
	} else {
		ok = bytecode_file_expect_line(parser, "Noct Bytecode 1.1");
		if (!ok)
			goto done;
	}
	module->kind = kind;

	/* Reads the module source identity. */
	ok = bytecode_file_expect_line(parser, "Source");
	if (!ok)
		goto done;
	ok = bytecode_file_read_text(parser, false, &module->source);
	if (!ok)
		goto done;

	/* Reads the require dependency list for 1.1 modules. */
	if (kind == BYTECODE_FILE_MODULE_1_1) {
		ok = bytecode_file_expect_line(parser, "Number Of Requires");
		if (!ok)
			goto done;
		ok = bytecode_file_read_line(parser);
		if (!ok)
			goto done;
		ok = bytecode_file_parse_u32(parser->line, &module->require_count);
		if (!ok) {
			bytecode_file_fail(parser, "Invalid bytecode require count.");
			goto done;
		}
		ok = bytecode_file_count_valid(parser, module->require_count, 2);
		if (!ok) {
			bytecode_file_fail(parser, "Bytecode require count is too large.");
			goto done;
		}

		/* Allocates the require name array. */
		module->require_name = bytecode_file_allocate_array(module->require_count, sizeof(*module->require_name));
		if (module->require_count > 0 && module->require_name == NULL) {
			bytecode_file_fail(parser, "Out of memory inspecting bytecode.");
			goto done;
		}

		/* Reads every required module identifier in declaration order. */
		for (i = 0; i < module->require_count; i++) {
			ok = bytecode_file_read_identifier(parser, &module->require_name[i]);
			if (!ok)
				goto done;
		}
	}

	/* Reads and bounds the module function count. */
	ok = bytecode_file_expect_line(parser, "Number Of Functions");
	if (!ok)
		goto done;
	ok = bytecode_file_read_line(parser);
	if (!ok)
		goto done;
	ok = bytecode_file_parse_u32(parser->line, &count);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid bytecode function count.");
		goto done;
	}
	ok = bytecode_file_count_valid(parser, count, 1);
	if (!ok) {
		bytecode_file_fail(parser, "Bytecode function count is too large.");
		goto done;
	}
	module->function_count = count;

	/* Allocates the module function descriptor array. */
	module->function = bytecode_file_allocate_array(module->function_count, sizeof(*module->function));
	if (module->function_count > 0 && module->function == NULL) {
		bytecode_file_fail(parser, "Out of memory inspecting bytecode.");
		goto done;
	}

	/* Reads every function descriptor in its serialized order. */
	for (i = 0; i < module->function_count; i++) {
		ok = bytecode_file_parse_function(parser, module->source, &module->function[i]);
		if (!ok)
			goto done;
	}

	/* Rejects trailing bytes inside the module span. */
	if (parser->pos != parser->limit) {
		bytecode_file_fail(parser, "Trailing bytes after bytecode module.");
		goto done;
	}

	succeeded = true;

done:
	/* Restores the enclosing parser limit. */
	parser->limit = outer_limit;

	/* Reports parse failure after restoring parser->limit. */
	if (!succeeded)
		return false;

	/* Succeeded: the bytecode module was parsed completely. */
	return true;
}

/* Resolve one application binding without filesystem fallback. */
static bool
bytecode_file_find_binding(
	const struct bytecode_file_app *app,
	const char *name,
	uint32_t *module_index)
{
	uint32_t i;
	int cmp;

	assert(app != NULL);
	assert(name != NULL);
	assert(module_index != NULL);

	/* Searches the already uniqueness-checked binding directory. */
	for (i = 0; i < app->binding_count; i++) {
		cmp = strcmp(app->binding[i].module_name, name);
		if (cmp == 0) {
			*module_index = app->binding[i].module_index;
			return true;
		}
	}

	/* Reports that no binding matched the requested module name. */
	return false;
}

/* Test whether an earlier function already owns one exact link name. */
static bool
bytecode_file_function_name_seen(
	const struct bytecode_file_app *app,
	uint32_t module_index,
	uint32_t function_index)
{
	const char *name;
	uint32_t i;
	uint32_t j;
	uint32_t limit;
	int cmp;

	/* Compares the name with functions in every preceding module. */
	name = app->module[module_index].function[function_index].name;
	for (i = 0; i <= module_index; i++) {
		limit = app->module[i].function_count;
		if (i == module_index)
			limit = function_index;

		/* Compares the name with every preceding function in this module. */
		for (j = 0; j < limit; j++) {
			cmp = strcmp(app->module[i].function[j].name, name);
			if (cmp == 0)
				return true;
		}
	}

	/* Reports that no earlier function has the same link name. */
	return false;
}

/* Test whether one module belongs to the explicit root list. */
static bool
bytecode_file_module_is_root(
	const struct bytecode_file_app *app,
	uint32_t module_index)
{
	uint32_t i;

	/* Searches every explicit root index. */
	for (i = 0; i < app->root_count; i++) {
		if (app->root_index[i] == module_index)
			return true;
	}

	/* Reports that the module is not listed as an explicit root. */
	return false;
}

/* Validate binding and root directory invariants. */
static bool
bytecode_file_validate_app_directory(
	struct bytecode_file_parser *parser,
	const struct bytecode_file_app *app)
{
	uint32_t module_index;
	uint32_t i;
	uint32_t j;
	int cmp;
	bool found;

	/* Requires at least one module and one root in the container. */
	if (app->module_count == 0) {
		bytecode_file_fail(parser, "Application has no modules.");
		return false;
	}
	if (app->root_count == 0) {
		bytecode_file_fail(parser, "Application has no roots.");
		return false;
	}

	/* Checks every binding name, index, and uniqueness constraint. */
	for (i = 0; i < app->binding_count; i++) {
		if (app->binding[i].module_index >= app->module_count) {
			bytecode_file_fail(parser, "Application binding index is out of range.");
			return false;
		}

		/* Compares this name with every later binding name. */
		for (j = i + 1; j < app->binding_count; j++) {
			cmp = strcmp(app->binding[i].module_name, app->binding[j].module_name);
			if (cmp == 0) {
				bytecode_file_fail(parser, "Duplicate application binding name.");
				return false;
			}
		}
	}

	/* Checks every explicit root index and rejects duplicates. */
	for (i = 0; i < app->root_count; i++) {
		if (app->root_index[i] >= app->module_count) {
			bytecode_file_fail(parser, "Application root index is out of range.");
			return false;
		}

		/* Compares this root with every later root index. */
		for (j = i + 1; j < app->root_count; j++) {
			if (app->root_index[i] == app->root_index[j]) {
				bytecode_file_fail(parser, "Duplicate application root index.");
				return false;
			}
		}
	}

	/* Requires an in-container binding for every module dependency. */
	for (i = 0; i < app->module_count; i++) {
		/* Resolves every require edge through the binding directory. */
		for (j = 0; j < app->module[i].require_count; j++) {
			found = bytecode_file_find_binding(app, app->module[i].require_name[j], &module_index);
			if (!found) {
				bytecode_file_fail(parser, "Missing application require binding.");
				return false;
			}
		}
	}

	/* Succeeded: the application binding and root directories are valid. */
	return true;
}

/* Validate closure-wide function link names and entry-point ownership. */
static bool
bytecode_file_validate_app_symbols(
	struct bytecode_file_parser *parser,
	const struct bytecode_file_app *app)
{
	const char *name;
	uint32_t main_count;
	uint32_t main_module;
	uint32_t init_count;
	uint32_t i;
	uint32_t j;
	bool seen;
	bool is_root;
	int cmp;

	/* Validates functions in every module record. */
	main_count = 0;
	main_module = 0;
	for (i = 0; i < app->module_count; i++) {
		init_count = 0;

		/* Checks every exact function link name in this module. */
		for (j = 0; j < app->module[i].function_count; j++) {
			name = app->module[i].function[j].name;
			seen = bytecode_file_function_name_seen(app, i, j);
			if (seen) {
				bytecode_file_fail(parser, "Duplicate application function link name.");
				return false;
			}

			/* Counts module initializers and entry-point definitions. */
			cmp = strncmp(name, "$init.", 6);
			if (cmp == 0)
				init_count++;
			cmp = strcmp(name, "main");
			if (cmp == 0) {
				main_count++;
				main_module = i;
			}
		}

		/* Rejects modules containing more than one initializer. */
		if (init_count > 1) {
			bytecode_file_fail(parser, "Application module has multiple initializers.");
			return false;
		}
	}

	/* Requires exactly one main function owned by an explicit root module. */
	if (main_count != 1) {
		bytecode_file_fail(parser, "Application must contain exactly one main function.");
		return false;
	}
	is_root = bytecode_file_module_is_root(app, main_module);
	if (!is_root) {
		bytecode_file_fail(parser, "Application main function is not owned by a root module.");
		return false;
	}

	/* Succeeded: all application link names and main ownership are valid. */
	return true;
}

/* Reject cycles in the application require graph. */
static bool
bytecode_file_validate_app_cycle(
	struct bytecode_file_parser *parser,
	const struct bytecode_file_app *app)
{
	uint8_t *color;
	uint32_t *stack;
	uint32_t *next_require;
	uint32_t start;
	uint32_t depth;
	uint32_t current;
	uint32_t target;
	uint32_t edge;
	bool found;
	bool succeeded;

	/* Initializes cleanup-owned DFS state. */
	color = NULL;
	stack = NULL;
	next_require = NULL;
	succeeded = false;

	/* Allocates iterative DFS state arrays. */
	color = bytecode_file_allocate_array(app->module_count, sizeof(*color));
	if (color == NULL) {
		bytecode_file_fail(parser, "Out of memory validating application graph.");
		goto cleanup;
	}
	stack = bytecode_file_allocate_array(app->module_count, sizeof(*stack));
	if (stack == NULL) {
		bytecode_file_fail(parser, "Out of memory validating application graph.");
		goto cleanup;
	}
	next_require = bytecode_file_allocate_array(app->module_count, sizeof(*next_require));
	if (next_require == NULL) {
		bytecode_file_fail(parser, "Out of memory validating application graph.");
		goto cleanup;
	}

	/* Starts an iterative depth-first traversal at every unvisited module. */
	for (start = 0; start < app->module_count; start++) {
		if (color[start] != 0)
			continue;

		depth = 0;
		stack[0] = start;
		next_require[0] = 0;
		color[start] = 1;

		/* Traverses require edges until this search stack is empty. */
		while (true) {
			current = stack[depth];
			edge = next_require[depth];

			/* Pops the stack frame once all outgoing edges are visited. */
			if (edge >= app->module[current].require_count) {
				color[current] = 2;
				if (depth == 0)
					break;
				depth--;
				continue;
			}

			/* Resolves the next dependency edge. */
			next_require[depth]++;
			found = bytecode_file_find_binding(app, app->module[current].require_name[edge], &target);
			if (!found) {
				bytecode_file_fail(parser, "Missing application require binding.");
				goto cleanup;
			}

			/* Rejects back edges to an active ancestor on the DFS stack. */
			if (color[target] == 1) {
				bytecode_file_fail(parser, "Cycle in application require graph.");
				goto cleanup;
			}
			if (color[target] == 2)
				continue;

			/* Pushes the unvisited target module onto the DFS stack. */
			depth++;
			stack[depth] = target;
			next_require[depth] = 0;
			color[target] = 1;
		}
	}

	succeeded = true;

cleanup:
	/* Releases DFS traversal buffers. */
	noct_free(next_require);
	noct_free(stack);
	noct_free(color);

	/* Reports cycle or allocation failure. */
	if (!succeeded)
		return false;

	/* Succeeded: the application require graph is acyclic. */
	return true;
}

/* Reject module records unreachable from the explicit roots. */
static bool
bytecode_file_validate_app_reachability(
	struct bytecode_file_parser *parser,
	const struct bytecode_file_app *app)
{
	uint8_t *visited;
	uint32_t *queue;
	uint32_t head;
	uint32_t tail;
	uint32_t current;
	uint32_t target;
	uint32_t i;
	bool found;
	bool succeeded;

	/* Initializes cleanup-owned BFS state. */
	visited = NULL;
	queue = NULL;
	head = 0;
	tail = 0;
	succeeded = false;

	/* Allocates BFS visited and queue arrays. */
	visited = bytecode_file_allocate_array(app->module_count, sizeof(*visited));
	if (visited == NULL) {
		bytecode_file_fail(parser, "Out of memory validating application graph.");
		goto cleanup;
	}
	queue = bytecode_file_allocate_array(app->module_count, sizeof(*queue));
	if (queue == NULL) {
		bytecode_file_fail(parser, "Out of memory validating application graph.");
		goto cleanup;
	}

	/* Seeds the traversal with every distinct explicit root. */
	for (i = 0; i < app->root_count; i++) {
		current = app->root_index[i];
		visited[current] = 1;
		queue[tail] = current;
		tail++;
	}

	/* Visits every dependency reachable from the root queue. */
	while (head < tail) {
		current = queue[head];
		head++;

		/* Follows every require edge owned by this module. */
		for (i = 0; i < app->module[current].require_count; i++) {
			found = bytecode_file_find_binding(app, app->module[current].require_name[i], &target);
			if (!found) {
				bytecode_file_fail(parser, "Missing application require binding.");
				goto cleanup;
			}
			if (visited[target] != 0)
				continue;

			visited[target] = 1;
			queue[tail] = target;
			tail++;
		}
	}

	/* Ensures the container has no unreachable module record. */
	for (i = 0; i < app->module_count; i++) {
		if (visited[i] == 0) {
			bytecode_file_fail(parser, "Unreachable application module.");
			goto cleanup;
		}
	}

	succeeded = true;

cleanup:
	/* Releases BFS traversal buffers. */
	noct_free(queue);
	noct_free(visited);

	/* Reports reachability or allocation failure. */
	if (!succeeded)
		return false;

	/* Succeeded: all application modules are reachable from roots. */
	return true;
}

/* Validate all cross-record application invariants. */
static bool
bytecode_file_validate_app(
	struct bytecode_file_parser *parser,
	const struct bytecode_file_app *app)
{
	uint32_t total_function_count;
	uint32_t total_require_count;
	uint32_t i;
	bool valid;

	/* Bounds every closure-wide quadratic directory validation. */
	total_function_count = 0;
	total_require_count = 0;
	for (i = 0; i < app->module_count; i++) {
		if (app->module[i].function_count > BYTECODE_FILE_MAX_RECORD_COUNT - total_function_count) {
			bytecode_file_fail(parser, "Application has too many functions.");
			return false;
		}
		total_function_count += app->module[i].function_count;

		if (app->module[i].require_count > BYTECODE_FILE_MAX_RECORD_COUNT - total_require_count) {
			bytecode_file_fail(parser, "Application has too many require edges.");
			return false;
		}
		total_require_count += app->module[i].require_count;
	}

	/* Validates bindings, roots, and require target indices. */
	valid = bytecode_file_validate_app_directory(parser, app);
	if (!valid)
		return false;

	/* Validates link-name uniqueness and main ownership. */
	valid = bytecode_file_validate_app_symbols(parser, app);
	if (!valid)
		return false;

	/* Rejects cycles in the embedded require graph. */
	valid = bytecode_file_validate_app_cycle(parser, app);
	if (!valid)
		return false;

	/* Rejects embedded modules unreachable from explicit roots. */
	valid = bytecode_file_validate_app_reachability(parser, app);
	if (!valid)
		return false;

	/* Succeeded: all cross-record application invariants hold. */
	return true;
}

/* Read one complete application container and all embedded modules. */
static bool
bytecode_file_parse_app(
	struct bytecode_file_parser *parser,
	struct bytecode_file_app *app)
{
	uint32_t module_size;
	size_t module_limit;
	uint32_t i;
	bool ok;

	/* Consumes the application container magic header. */
	ok = bytecode_file_expect_line(parser, "Noct App 1.0");
	if (!ok)
		return false;

	/* Reads and bounds the embedded module count. */
	ok = bytecode_file_expect_line(parser, "Number Of Modules");
	if (!ok)
		return false;
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_u32(parser->line, &app->module_count);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid application module count.");
		return false;
	}
	ok = bytecode_file_count_valid(parser, app->module_count, 1);
	if (!ok) {
		bytecode_file_fail(parser, "Application module count is too large.");
		return false;
	}
	app->module = bytecode_file_allocate_array(app->module_count, sizeof(*app->module));
	if (app->module_count > 0 && app->module == NULL) {
		bytecode_file_fail(parser, "Out of memory inspecting application.");
		return false;
	}

	/* Reads and bounds the module-binding count. */
	ok = bytecode_file_expect_line(parser, "Number Of Bindings");
	if (!ok)
		return false;
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_u32(parser->line, &app->binding_count);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid application binding count.");
		return false;
	}
	ok = bytecode_file_count_valid(parser, app->binding_count, 4);
	if (!ok) {
		bytecode_file_fail(parser, "Application binding count is too large.");
		return false;
	}
	app->binding = bytecode_file_allocate_array(app->binding_count, sizeof(*app->binding));
	if (app->binding_count > 0 && app->binding == NULL) {
		bytecode_file_fail(parser, "Out of memory inspecting application.");
		return false;
	}

	/* Reads every binding name and zero-origin module index. */
	for (i = 0; i < app->binding_count; i++) {
		ok = bytecode_file_read_identifier(parser, &app->binding[i].module_name);
		if (!ok)
			return false;
		ok = bytecode_file_read_line(parser);
		if (!ok)
			return false;
		ok = bytecode_file_parse_u32(parser->line, &app->binding[i].module_index);
		if (!ok) {
			bytecode_file_fail(parser, "Invalid application binding index.");
			return false;
		}
	}

	/* Reads and bounds the explicit root count. */
	ok = bytecode_file_expect_line(parser, "Number Of Roots");
	if (!ok)
		return false;
	ok = bytecode_file_read_line(parser);
	if (!ok)
		return false;
	ok = bytecode_file_parse_u32(parser->line, &app->root_count);
	if (!ok) {
		bytecode_file_fail(parser, "Invalid application root count.");
		return false;
	}
	ok = bytecode_file_count_valid(parser, app->root_count, 2);
	if (!ok) {
		bytecode_file_fail(parser, "Application root count is too large.");
		return false;
	}
	app->root_index = bytecode_file_allocate_array(app->root_count, sizeof(*app->root_index));
	if (app->root_count > 0 && app->root_index == NULL) {
		bytecode_file_fail(parser, "Out of memory inspecting application.");
		return false;
	}

	/* Reads every explicit root index in command-line order. */
	for (i = 0; i < app->root_count; i++) {
		ok = bytecode_file_read_line(parser);
		if (!ok)
			return false;
		ok = bytecode_file_parse_u32(parser->line, &app->root_index[i]);
		if (!ok) {
			bytecode_file_fail(parser, "Invalid application root index.");
			return false;
		}
	}

	/* Consumes the modules section header. */
	ok = bytecode_file_expect_line(parser, "Modules");
	if (!ok)
		return false;

	/* Parses each declared-size embedded Noct Bytecode 1.1 record. */
	for (i = 0; i < app->module_count; i++) {
		ok = bytecode_file_expect_line(parser, "Module Bytecode Size");
		if (!ok)
			return false;
		ok = bytecode_file_read_line(parser);
		if (!ok)
			return false;
		ok = bytecode_file_parse_u32(parser->line, &module_size);
		if (!ok) {
			bytecode_file_fail(parser, "Invalid embedded module size.");
			return false;
		}
		if (module_size == 0) {
			bytecode_file_fail(parser, "Empty embedded module.");
			return false;
		}
		if (parser->pos > parser->limit) {
			bytecode_file_fail(parser, "Invalid application parser position.");
			return false;
		}
		if ((size_t)module_size > parser->limit - parser->pos) {
			bytecode_file_fail(parser, "Truncated embedded module.");
			return false;
		}

		/* Parses the embedded 1.1 module within its declared byte span. */
		module_limit = parser->pos + (size_t)module_size;
		ok = bytecode_file_parse_module(parser, module_limit, BYTECODE_FILE_MODULE_1_1, &app->module[i]);
		if (!ok)
			return false;
	}

	/* Requires the End App terminator with no trailing bytes. */
	ok = bytecode_file_expect_line(parser, "End App");
	if (!ok)
		return false;
	if (parser->pos != parser->size) {
		bytecode_file_fail(parser, "Trailing bytes after application container.");
		return false;
	}

	/* Validates cross-module bindings, symbols, acyclicity, and reachability. */
	ok = bytecode_file_validate_app(parser, app);
	if (!ok)
		return false;

	/* Succeeded: the application container is parsed and validated. */
	return true;
}
