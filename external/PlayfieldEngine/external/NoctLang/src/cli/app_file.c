/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * CLI-private Noct application container writer.
 */

#include "app_file.h"

#include "bcback_file.h"
#include "bcback_private.h"
#include "bytecode.h"
#include "bytecode_file.h"

#include <noct/noct.h>

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(NOCT_TARGET_POSIX) || defined(NOCT_TARGET_MACOS)
#include <sys/stat.h>
#include <unistd.h>
#endif

/*
 * One serialized module byte buffer.
 *
 * Each blob owns its heap-allocated canonical bytecode payload until the
 * application writer finishes assembling and commits or aborts the output.
 */
struct bcback_app_blob {
	uint8_t *data;
	uint32_t size;
};

/*
 * The prefixes of the link names that carry the source path of one bytecode
 * module, and their replacements.
 *
 * A replacement has the length of the text it replaces, so no offset inside
 * the bytecode moves and no instruction has to be decoded.
 */
struct bcback_app_rename {
	char *old_anon;		/* "$anon.<source>." */
	char *new_anon;
	char *old_static;	/* "$static.<hex of source>." */
	char *new_static;
};

/* What one link name says about the source path. */
enum bcback_app_name_kind {
	BCBACK_APP_NAME_PLAIN,		/* carries no source path */
	BCBACK_APP_NAME_ANON,		/* "$anon." name of this module */
	BCBACK_APP_NAME_STATIC,		/* "$static." name of this module */
	BCBACK_APP_NAME_UNKNOWN		/* "$anon." or "$static." name of another form */
};

static bool bcback_app_array_size_valid(uint32_t count, size_t item_size);
static bool bcback_app_source_is_portable(const char *source);
static bool bcback_app_keep_embedded_source(const struct bytecode_file_module *module);
static bool bcback_app_prepare_source(const struct bcback_app_module *input, const char *temporary_base, struct bcback_app_blob *blob);
static bool bcback_app_prepare_bytecode(const struct bcback_app_module *input, uint32_t module_index, const char *temporary_base, struct bcback_app_blob *blob);
static bool bcback_app_serialize_inspected_module(const struct bytecode_file_module *module, uint32_t module_index, const char *logical_source, const char *temporary_base, uint8_t **data, uint32_t *size);
static bool bcback_app_build_inspected_function(const struct bytecode_file_function *function, const char *logical_source, const char *module_source, const struct bcback_app_rename *rename, struct lir_func *lir_function);
static void bcback_app_cleanup_inspected_functions(const struct bytecode_file_module *module, struct lir_func lir_function[]);
static bool bcback_app_make_rename(const char *source, uint32_t module_index, struct bcback_app_rename *rename);
static char *bcback_app_make_prefix(const char *head, const char *source, bool hex_encoded);
static void bcback_app_cleanup_rename(struct bcback_app_rename *rename);
static enum bcback_app_name_kind bcback_app_classify_name(const char *name, const struct bcback_app_rename *rename);
static void bcback_app_rename_name(char *name, enum bcback_app_name_kind kind, const struct bcback_app_rename *rename);
static bool bcback_app_rename_bytecode(uint8_t *data, uint32_t size, const struct bcback_app_rename *rename);
static bool bcback_app_inspected_needs_rewrite(const struct bytecode_file_module *module, const char *logical_source);
static bool bcback_app_inspected_safe_to_rewrite(const struct bytecode_file_module *module, const struct bcback_app_rename *rename);
static void bcback_app_cleanup_blobs(uint32_t count, struct bcback_app_blob blob[]);
static bool bcback_app_write_stream(FILE *stream, uint32_t module_count, const struct bcback_app_blob module[], uint32_t binding_count, const struct bcback_app_binding binding[], uint32_t root_count, const uint32_t root[]);
static bool bcback_app_stream_to_blob(FILE *stream, uint8_t **data, uint32_t *size);
static bool bcback_app_build_blob(const char *temporary_base, uint32_t module_count, const struct bcback_app_blob module[], uint32_t binding_count, const struct bcback_app_binding binding[], uint32_t root_count, const uint32_t root[], uint8_t **data, uint32_t *size);

/*
 * Writes one self-contained, strictly validated Noct application.
 */
bool
bcback_write_app(
	const char *output_path,
	uint32_t module_count,
	const struct bcback_app_module module[],
	uint32_t binding_count,
	const struct bcback_app_binding binding[],
	uint32_t root_count,
	const uint32_t root[])
{
	struct bcback_app_blob *module_blob;
	struct bytecode_file_app inspected;
	struct bytecode_file_error error;
	struct bcback_output output;
	uint8_t *app_data;
	uint32_t app_size;
	FILE *stream;
	uint32_t i;
	size_t shebang_length;
	size_t written;
	bool valid;
	bool portable;
	bool prepared;
	bool built;
	bool inspected_ok;
	bool opened;
	bool committed;
	bool succeeded;
#if defined(NOCT_TARGET_POSIX) || defined(NOCT_TARGET_MACOS)
	int chmod_status;
#endif

	/* Initializes cleanup-owned state before validating arguments. */
	memset(&inspected, 0, sizeof(inspected));
	memset(&output, 0, sizeof(output));
	module_blob = NULL;
	app_data = NULL;
	app_size = 0;
	succeeded = false;

	/* Rejects missing destination paths or empty module tables. */
	if (output_path == NULL || output_path[0] == '\0')
		goto cleanup;

	/* Rejects an application with no modules. */
	if (module_count == 0 || module == NULL)
		goto cleanup;

	/* Rejects a declared binding count with a null binding table. */
	if (binding_count > 0 && binding == NULL)
		goto cleanup;

	/* Rejects an application with no explicit entry roots. */
	if (root_count == 0 || root == NULL)
		goto cleanup;

	/* Guards the module blob allocation against size_t overflow. */
	valid = bcback_app_array_size_valid(module_count, sizeof(*module_blob));
	if (!valid)
		goto cleanup;

	/* Allocates the per-module serialized blob table. */
	module_blob = noct_calloc((size_t)module_count, sizeof(*module_blob));
	if (module_blob == NULL)
		goto cleanup;

	/* Prepares every canonical 1.1 record before opening the destination. */
	for (i = 0; i < module_count; i++) {
		/* Rejects non-portable source names before compiling or rewriting. */
		portable = bcback_app_source_is_portable(module[i].logical_source);
		if (!portable) {
			printf(N_TR("Error: Invalid application source name.\n"));
			goto cleanup;
		}

		/* Compiles source modules or canonicalizes precompiled bytecode. */
		if (module[i].source_text != NULL) {
			/* Rejects an entry that supplies both source and bytecode. */
			if (module[i].bytecode_data != NULL || module[i].bytecode_size != 0)
				goto cleanup;

			/* Compiles and serializes the source module. */
			prepared = bcback_app_prepare_source(&module[i], output_path, &module_blob[i]);
			if (!prepared) {
				printf(N_TR("Error: Cannot prepare application module %s.\n"), module[i].logical_source);
				goto cleanup;
			}
		} else {
			/* Rejects a bytecode entry missing its payload. */
			if (module[i].bytecode_data == NULL || module[i].bytecode_size == 0)
				goto cleanup;

			/* Validates and canonically re-serializes the bytecode module. */
			prepared = bcback_app_prepare_bytecode(&module[i], i, output_path, &module_blob[i]);
			if (!prepared) {
				printf(N_TR("Error: Cannot prepare application module %s.\n"), module[i].logical_source);
				goto cleanup;
			}
		}
	}

	/* Assembles the raw application container in memory for preflight checks. */
	built = bcback_app_build_blob(output_path,
				      module_count,
				      module_blob,
				      binding_count,
				      binding,
				      root_count,
				      root,
				      &app_data,
				      &app_size);
	if (!built) {
		printf(N_TR("Error: Cannot assemble application records.\n"));
		goto cleanup;
	}

	/* Validates the assembled container before touching the target path. */
	inspected_ok = bytecode_file_inspect_app(app_data, (size_t)app_size, &inspected, &error);
	if (!inspected_ok) {
		printf(N_TR("Error: Invalid application at byte %lu: %s\n"), (unsigned long)error.offset, error.message);
		goto cleanup;
	}

	/* Releases the preflight inspection structure before writing output. */
	bytecode_file_cleanup_app(&inspected);

	/* Opens the staged output file for the executable container. */
	opened = bcback_output_open(&output, output_path);
	if (!opened)
		goto cleanup;

	/* Retrieves the buffered stream for writing the shebang and payload. */
	stream = bcback_output_get_stream(&output);

	/* Writes the POSIX shebang header before the raw container bytes. */
	shebang_length = strlen(NOCT_APP_SHEBANG);
	written = fwrite(NOCT_APP_SHEBANG, 1, shebang_length, stream);
	if (written != shebang_length)
		goto cleanup;

	/* Writes the validated raw application container payload. */
	written = fwrite(app_data, 1, app_size, stream);
	if (written != app_size)
		goto cleanup;

#if defined(NOCT_TARGET_POSIX) || defined(NOCT_TARGET_MACOS)
	/* Marks the staged application file executable on POSIX targets. */
	chmod_status = fchmod(fileno(stream), 0755);
	if (chmod_status != 0)
		goto cleanup;
#endif

	/* Atomically commits the staged application file to the destination. */
	committed = bcback_output_commit(&output);
	if (!committed)
		goto cleanup;

	/* Records that the application was committed without errors. */
	succeeded = true;

cleanup:
	/* Releases all temporary inspection, output, and blob resources. */
	bytecode_file_cleanup_app(&inspected);
	bcback_output_abort(&output);
	noct_free(app_data);
	bcback_app_cleanup_blobs(module_count, module_blob);
	noct_free(module_blob);

	/* Reports failure after releasing temporary state. */
	if (!succeeded)
		return false;

	/* Succeeded: the self-contained Noct application is written. */
	return true;
}

/* Check one count-sized table without overflowing size_t. */
static bool
bcback_app_array_size_valid(
	uint32_t count,
	size_t item_size)
{
	/* Allows zero-element tables without dividing by zero. */
	if (count == 0)
		return true;

	/* Rejects counts whose byte size would wrap size_t. */
	if (item_size > SIZE_MAX / (size_t)count)
		return false;

	/* Succeeded: the table size fits within size_t. */
	return true;
}

/* Check one logical source name against the portable app identity policy. */
static bool
bcback_app_source_is_portable(
	const char *source)
{
	const char *component;
	const char *cursor;
	size_t length;

	/* Rejects null or empty source names. */
	if (source == NULL || source[0] == '\0')
		return false;

	/* Rejects rooted POSIX or Windows paths. */
	if (source[0] == '/' || source[0] == '\\')
		return false;

	/* Rejects drive-letter qualified Windows paths. */
	if (((source[0] >= 'A' && source[0] <= 'Z') ||
	     (source[0] >= 'a' && source[0] <= 'z')) &&
	    source[1] == ':') {
		return false;
	}

	/* Rejects source names exceeding the metadata line buffer limit. */
	length = strlen(source);
	if (length >= 1024)
		return false;

	/* Rejects embedded line breaks that would corrupt metadata framing. */
	if (strchr(source, '\n') != NULL || strchr(source, '\r') != NULL)
		return false;

	/* Rejects every parent-directory component in either separator spelling. */
	component = source;
	cursor = source;
	for (;;) {
		/* Checks each path component at every separator or terminator. */
		if (*cursor == '/' || *cursor == '\\' || *cursor == '\0') {
			length = (size_t)(cursor - component);
			if (length == 2 && component[0] == '.' && component[1] == '.')
				return false;

			/* Stops scanning at the end of the string. */
			if (*cursor == '\0')
				break;

			component = cursor + 1;
		}
		cursor++;
	}

	/* Succeeded: the logical source name is portable. */
	return true;
}

/* Check whether one bytecode record already has a portable source identity. */
static bool
bcback_app_keep_embedded_source(
	const struct bytecode_file_module *module)
{
	uint32_t i;
	bool portable;
	int cmp;

	/* Rejects embedded source names that fail portability rules. */
	portable = bcback_app_source_is_portable(module->source);
	if (!portable)
		return false;

	/* Requires one identical source identity in every function record. */
	for (i = 0; i < module->function_count; i++) {
		/* Rejects functions missing a source name. */
		if (module->function[i].source == NULL)
			return false;

		/* Rejects functions whose source name differs from the module. */
		cmp = strcmp(module->function[i].source, module->source);
		if (cmp != 0)
			return false;
	}

	/* Succeeded: the embedded source identity can be preserved. */
	return true;
}

/* Compile and serialize one source-backed application module. */
static bool
bcback_app_prepare_source(
	const struct bcback_app_module *input,
	const char *temporary_base,
	struct bcback_app_blob *blob)
{
	struct bcback_module module;
	bool succeeded;

	/* Clears the module container before compilation. */
	memset(&module, 0, sizeof(module));

	/* Builds the backend module from the input source text. */
	succeeded = bcback_build_module(input->logical_source, input->source_text, &module);

	/* Serializes the compiled module when compilation succeeded. */
	if (succeeded)
		succeeded = bcback_serialize_module(&module, temporary_base, &blob->data, &blob->size);

	/* Releases compiler-owned module state. */
	bcback_cleanup_module(&module);

	/* Reports failure when compilation or serialization failed. */
	if (!succeeded)
		return false;

	/* Succeeded: the source module is compiled and serialized. */
	return true;
}

/* Validate and canonically serialize one bytecode-backed app module. */
static bool
bcback_app_prepare_bytecode(
	const struct bcback_app_module *input,
	uint32_t module_index,
	const char *temporary_base,
	struct bcback_app_blob *blob)
{
	struct bytecode_file_module module;
	struct bytecode_file_error error;
	const char *logical_source;
	bool keep_source;
	bool succeeded;

	/* Clears the inspected module and defaults to the caller's source name. */
	memset(&module, 0, sizeof(module));
	logical_source = input->logical_source;

	/* Inspects the raw bytecode module payload. */
	succeeded = bytecode_file_inspect_module(input->bytecode_data, (size_t)input->bytecode_size, &module, &error);

	/* Rejects legacy 1.0 modules that cannot be embedded in apps. */
	if (succeeded && module.kind != BYTECODE_FILE_MODULE_1_1)
		succeeded = false;

	/* Preserves the embedded source identity when it is already portable. */
	if (succeeded) {
		keep_source = bcback_app_keep_embedded_source(&module);
		if (keep_source)
			logical_source = module.source;
	}

	/* Re-serializes the inspected module into canonical 1.1 format. */
	if (succeeded) {
		succeeded = bcback_app_serialize_inspected_module(&module,
								  module_index,
								  logical_source,
								  temporary_base,
								  &blob->data,
								  &blob->size);
	}

	/* Releases the inspected module descriptor. */
	bytecode_file_cleanup_module(&module);

	/* Reports failure when inspection or re-serialization failed. */
	if (!succeeded)
		return false;

	/* Succeeded: the bytecode module is validated and serialized. */
	return true;
}

/* Convert and serialize one inspected module without exposing CLI types. */
static bool
bcback_app_serialize_inspected_module(
	const struct bytecode_file_module *module,
	uint32_t module_index,
	const char *logical_source,
	const char *temporary_base,
	uint8_t **data,
	uint32_t *size)
{
	struct bcback_module canonical_module;
	struct lir_func *lir_function;
	struct lir_func **function_pointer;
	struct bcback_app_rename rename;
	bool rewrite_source;
	bool renamed;
	bool portable;
	bool safe_to_rewrite;
	bool valid;
	bool succeeded;
	uint32_t i;

	assert(module != NULL);
	assert(logical_source != NULL);
	assert(temporary_base != NULL);
	assert(data != NULL);
	assert(size != NULL);

	/* Clears output pointers and cleanup-owned allocations. */
	memset(&canonical_module, 0, sizeof(canonical_module));
	memset(&rename, 0, sizeof(rename));
	lir_function = NULL;
	function_pointer = NULL;
	succeeded = false;
	*data = NULL;
	*size = 0;

	/* Requires a canonical 1.1 bytecode module. */
	if (module->kind != BYTECODE_FILE_MODULE_1_1)
		goto cleanup;

	/* Requires a portable logical source name. */
	portable = bcback_app_source_is_portable(logical_source);
	if (!portable)
		goto cleanup;

	/* Checks whether rewriting the source identity is needed and safe. */
	rewrite_source = bcback_app_inspected_needs_rewrite(module, logical_source);
	if (rewrite_source) {
		renamed = bcback_app_make_rename(module->source, module_index, &rename);
		if (!renamed)
			goto cleanup;

		safe_to_rewrite = bcback_app_inspected_safe_to_rewrite(module, &rename);
		if (!safe_to_rewrite) {
			printf(N_TR("Error: Cannot remove the source path from bytecode.\n"));
			goto cleanup;
		}
	}

	/* Allocates the LIR function descriptor tables when functions exist. */
	if (module->function_count > 0) {
		/* Guards the LIR function array allocation against overflow. */
		valid = bcback_app_array_size_valid(module->function_count, sizeof(*lir_function));
		if (!valid)
			goto cleanup;

		/* Allocates the LIR function descriptor array. */
		lir_function = noct_calloc((size_t)module->function_count, sizeof(*lir_function));
		if (lir_function == NULL)
			goto cleanup;

		/* Guards the LIR function pointer table allocation against overflow. */
		valid = bcback_app_array_size_valid(module->function_count, sizeof(*function_pointer));
		if (!valid)
			goto cleanup;

		/* Allocates the LIR function pointer table. */
		function_pointer = noct_calloc((size_t)module->function_count, sizeof(*function_pointer));
		if (function_pointer == NULL)
			goto cleanup;
	}

	/* Populates the backend module header with borrowed metadata. */
	canonical_module.source = (char *)logical_source;
	canonical_module.require_count = module->require_count;
	canonical_module.require_name = module->require_name;
	canonical_module.function_count = module->function_count;
	canonical_module.function = function_pointer;

	/* Converts every CLI descriptor to the backend's file-independent LIR. */
	for (i = 0; i < module->function_count; i++) {
		bool built;

		built = bcback_app_build_inspected_function(&module->function[i],
							    logical_source,
							    module->source,
							    rewrite_source ? &rename : NULL,
							    &lir_function[i]);
		if (!built)
			goto cleanup;

		function_pointer[i] = &lir_function[i];
	}

	/* Serializes the converted module into a canonical byte blob. */
	succeeded = bcback_serialize_module(&canonical_module, temporary_base, data, size);

cleanup:
	/* Releases temporary LIR descriptors and their rewritten copies. */
	bcback_app_cleanup_inspected_functions(module, lir_function);
	bcback_app_cleanup_rename(&rename);
	noct_free(function_pointer);
	noct_free(lir_function);

	/* Reports failure after releasing temporary LIR tables. */
	if (!succeeded)
		return false;

	/* Succeeded: the inspected module is serialized. */
	return true;
}

/* Convert one inspected function to a borrowed LIR descriptor. */
static bool
bcback_app_build_inspected_function(
	const struct bytecode_file_function *function,
	const char *logical_source,
	const char *module_source,
	const struct bcback_app_rename *rename,
	struct lir_func *lir_function)
{
	enum bcback_app_name_kind kind;
	char *rewritten_name;
	size_t source_size;
	size_t name_size;
	uint32_t i;
	bool renamed;
	int cmp;

	assert(function != NULL);
	assert(logical_source != NULL);
	assert(module_source != NULL);
	assert(lir_function != NULL);

	/* Clears the rewritten initializer name pointer. */
	rewritten_name = NULL;

	/* Rejects functions exceeding the LIR parameter limit. */
	if (function->param_count > LIR_PARAM_SIZE)
		return false;

	/* Rewrites link names when canonicalizing source identity. */
	if (rename != NULL) {
		cmp = strncmp(function->name, "$init.", 6);
		if (cmp == 0) {
			/* Rejects initializers that do not match the module source. */
			cmp = strcmp(function->name + 6, module_source);
			if (cmp != 0)
				return false;

			/* Checks size arithmetic before allocating the rewritten name. */
			source_size = strlen(logical_source);
			if (source_size > SIZE_MAX - 7)
				return false;

			/* Allocates and formats the rewritten "$init.<source>" name. */
			rewritten_name = noct_malloc(source_size + 7);
			if (rewritten_name == NULL)
				return false;

			memcpy(rewritten_name, "$init.", 6);
			memcpy(rewritten_name + 6, logical_source, source_size + 1);
			lir_function->func_name = rewritten_name;
		} else {
			kind = bcback_app_classify_name(function->name, rename);
			if (kind == BCBACK_APP_NAME_PLAIN) {
				lir_function->func_name = function->name;
			} else {
				/* Copies the name and replaces the source path in it. */
				name_size = strlen(function->name) + 1;
				rewritten_name = noct_malloc(name_size);
				if (rewritten_name == NULL)
					return false;

				memcpy(rewritten_name, function->name, name_size);
				bcback_app_rename_name(rewritten_name, kind, rename);
				lir_function->func_name = rewritten_name;
			}
		}
	} else {
		lir_function->func_name = function->name;
	}

	/* Assigns the function source identity and parameter count. */
	lir_function->file_name = (char *)logical_source;
	lir_function->param_count = function->param_count;

	/* Copies every inspected parameter into the fixed LIR descriptor. */
	for (i = 0; i < function->param_count; i++) {
		lir_function->param_name[i] = function->param_name[i];
		lir_function->param_type[i] = function->param_type[i];
		lir_function->param_packed_type[i] = function->param_packed_type[i];
		lir_function->param_restricted[i] = function->param_restricted[i];
	}

	/* Copies the remaining function signature and bytecode payload fields. */
	lir_function->return_type = function->return_type;
	lir_function->return_packed_type = function->return_packed_type;
	lir_function->return_type_checked = function->return_type_checked;
	lir_function->has_vector_ops = function->has_vector_ops;
	lir_function->has_fma_ops = function->has_fma_ops;
	lir_function->is_fast = false;
	lir_function->fast_info = NULL;
#if defined(NOCT_USE_OPTIMIZER)
	lir_function->is_fast = function->is_fast;
	lir_function->fast_info = function->fast_info;
#endif
	lir_function->tmpvar_size = function->tmpvar_size;
	lir_function->bytecode = (uint8_t *)function->bytecode.data;
	lir_function->bytecode_size = function->bytecode.size;

	/* Replaces the source path in a copy of the bytecode. */
	if (rename != NULL && function->bytecode.size > 0) {
		lir_function->bytecode = noct_malloc(function->bytecode.size);
		if (lir_function->bytecode == NULL)
			return false;

		memcpy(lir_function->bytecode, function->bytecode.data, function->bytecode.size);
		renamed = bcback_app_rename_bytecode(lir_function->bytecode, lir_function->bytecode_size, rename);
		if (!renamed) {
			printf(N_TR("Error: Cannot remove the source path from bytecode.\n"));
			return false;
		}
	}

	/* Succeeded: the LIR function descriptor is populated. */
	return true;
}

/* Release the copies made while converting inspected functions. */
static void
bcback_app_cleanup_inspected_functions(
	const struct bytecode_file_module *module,
	struct lir_func lir_function[])
{
	uint32_t i;

	/* Ignores null descriptor arrays during early cleanup. */
	if (lir_function == NULL)
		return;

	/* Releases only the names and bytecode rewritten for the portable source. */
	for (i = 0; i < module->function_count; i++) {
		if (lir_function[i].func_name != module->function[i].name)
			noct_free(lir_function[i].func_name);
		if (lir_function[i].bytecode != (uint8_t *)module->function[i].bytecode.data)
			noct_free(lir_function[i].bytecode);
	}
}

/*
 * Make the replacement names of one module.
 *
 * The source path gives way to "#" and the module number, zero padded to the
 * length of the path, so that two modules of an application never share a
 * replaced name.
 */
static bool
bcback_app_make_rename(
	const char *source,
	uint32_t module_index,
	struct bcback_app_rename *rename)
{
	char *token;
	uint32_t value;
	size_t length;
	size_t digits;
	size_t pos;

	assert(source != NULL);
	assert(rename != NULL);

	/* Counts the decimal digits of the module number. */
	digits = 1;
	for (value = module_index; value >= 10; value /= 10)
		digits++;

	/* Rejects a source path with no room for "#" and the module number. */
	length = strlen(source);
	if (length < digits + 1) {
		printf(N_TR("Error: Cannot remove the source path from bytecode.\n"));
		return false;
	}

	/* Keeps the size of the hex encoded prefix within size_t. */
	if (length > (SIZE_MAX - 16) / 2)
		return false;

	/* Formats the token that stands in for the source path. */
	token = noct_malloc(length + 1);
	if (token == NULL)
		return false;

	token[0] = '#';
	memset(token + 1, '0', length - 1);
	token[length] = '\0';
	value = module_index;
	for (pos = length; pos > length - digits; pos--) {
		token[pos - 1] = (char)('0' + value % 10);
		value /= 10;
	}

	/* Builds both prefixes with the path and with the token. */
	rename->old_anon = bcback_app_make_prefix("$anon.", source, false);
	rename->new_anon = bcback_app_make_prefix("$anon.", token, false);
	rename->old_static = bcback_app_make_prefix("$static.", source, true);
	rename->new_static = bcback_app_make_prefix("$static.", token, true);
	noct_free(token);

	/* Reports a failed allocation; the caller releases what was made. */
	if (rename->old_anon == NULL || rename->new_anon == NULL ||
	    rename->old_static == NULL || rename->new_static == NULL)
		return false;

	/* Succeeded: the replacement names are ready. */
	return true;
}

/* Build one "<head><source>." prefix, with the source optionally hex encoded. */
static char *
bcback_app_make_prefix(
	const char *head,
	const char *source,
	bool hex_encoded)
{
	static const char hex[] = "0123456789abcdef";
	char *prefix;
	char *p;
	size_t head_length;
	size_t length;
	size_t i;
	unsigned char c;

	/* Allocates room for the longer, hex encoded form of the source. */
	head_length = strlen(head);
	length = strlen(source);
	prefix = noct_malloc(head_length + length * 2 + 2);
	if (prefix == NULL)
		return NULL;

	/* Writes the head, the source, and the separator. */
	memcpy(prefix, head, head_length);
	p = prefix + head_length;
	for (i = 0; i < length; i++) {
		c = (unsigned char)source[i];
		if (hex_encoded) {
			*p++ = hex[c >> 4];
			*p++ = hex[c & 15];
		} else {
			*p++ = (char)c;
		}
	}
	*p++ = '.';
	*p = '\0';

	/* Succeeded. */
	return prefix;
}

/* Release the replacement names of one module. */
static void
bcback_app_cleanup_rename(
	struct bcback_app_rename *rename)
{
	noct_free(rename->old_anon);
	noct_free(rename->new_anon);
	noct_free(rename->old_static);
	noct_free(rename->new_static);
}

/*
 * Tell what one link name says about the source path.
 *
 * Only the two forms that the compiler writes are recognized: an anonymous
 * function name ends in a decimal number, and a static name ends in the hex
 * encoded symbol name.
 */
static enum bcback_app_name_kind
bcback_app_classify_name(
	const char *name,
	const struct bcback_app_rename *rename)
{
	const char *tail;
	size_t length;
	size_t tail_length;
	int cmp;

	/* Recognizes "$anon.<source>.<number>". */
	cmp = strncmp(name, "$anon.", 6);
	if (cmp == 0) {
		length = strlen(rename->old_anon);
		cmp = strncmp(name, rename->old_anon, length);
		if (cmp != 0)
			return BCBACK_APP_NAME_UNKNOWN;

		tail = name + length;
		tail_length = strspn(tail, "0123456789");
		if (tail_length == 0 || tail[tail_length] != '\0')
			return BCBACK_APP_NAME_UNKNOWN;

		return BCBACK_APP_NAME_ANON;
	}

	/* Recognizes "$static.<hex of source>.<hex of name>". */
	cmp = strncmp(name, "$static.", 8);
	if (cmp == 0) {
		length = strlen(rename->old_static);
		cmp = strncmp(name, rename->old_static, length);
		if (cmp != 0)
			return BCBACK_APP_NAME_UNKNOWN;

		tail = name + length;
		tail_length = strspn(tail, "0123456789abcdef");
		if (tail_length == 0 || tail_length % 2 != 0 || tail[tail_length] != '\0')
			return BCBACK_APP_NAME_UNKNOWN;

		return BCBACK_APP_NAME_STATIC;
	}

	/* Every other name carries no source path. */
	return BCBACK_APP_NAME_PLAIN;
}

/* Replace the source path in one recognized link name, in place. */
static void
bcback_app_rename_name(
	char *name,
	enum bcback_app_name_kind kind,
	const struct bcback_app_rename *rename)
{
	if (kind == BCBACK_APP_NAME_ANON)
		memcpy(name, rename->new_anon, strlen(rename->new_anon));
	else if (kind == BCBACK_APP_NAME_STATIC)
		memcpy(name, rename->new_static, strlen(rename->new_static));
}

/*
 * Replace the source path in the symbol names of one bytecode span.
 *
 * A string operand is a 4 byte length that counts the NUL, a 4 byte hash, and
 * the characters.  OP_LOADSYMBOL and OP_SCONST put a 2 byte slot between the
 * opcode and the string, so the opcode is 11 bytes before the characters and
 * tells a symbol name from a value of the program.  OP_STORESYMBOL puts the
 * string right after the opcode.
 *
 * The span may come from a damaged file, so nothing is read before the frame
 * of a string is known to lie inside it.
 */
static bool
bcback_app_rename_bytecode(
	uint8_t *data,
	uint32_t size,
	const struct bcback_app_rename *rename)
{
	enum bcback_app_name_kind kind;
	const uint8_t *end;
	uint8_t opcode;
	uint32_t length;
	uint32_t hash;
	uint32_t i;

	/* Looks at every offset where the characters of a string can start. */
	for (i = 9; i < size; i++) {
		/* Passes over bytes that cannot start a link name of this kind. */
		if (data[i] != '$')
			continue;

		/* Requires a length that matches a string ending inside the span. */
		length = ((uint32_t)data[i - 8] << 24) |
			 ((uint32_t)data[i - 7] << 16) |
			 ((uint32_t)data[i - 6] << 8) |
			 (uint32_t)data[i - 5];
		if (length == 0 || length > size - i)
			continue;
		end = memchr(data + i, '\0', length);
		if (end != data + i + length - 1)
			continue;

		/* Passes over names that carry no source path. */
		kind = bcback_app_classify_name((const char *)(data + i), rename);
		if (kind == BCBACK_APP_NAME_PLAIN)
			continue;

		/*
		 * A "$static." name is replaced wherever it stands, because a
		 * static "let" passes its name to Global.markConst() as a string
		 * constant; a program that spells that whole name out in a string
		 * of its own has it replaced too.  A "$anon." name is only ever
		 * loaded as a symbol.
		 */
		opcode = i >= 11 ? data[i - 11] : OP_NOP;
		if (kind != BCBACK_APP_NAME_STATIC &&
		    !(kind == BCBACK_APP_NAME_ANON && opcode == OP_LOADSYMBOL)) {
			/* Leaves a string constant of the program as it is. */
			if (opcode == OP_SCONST)
				continue;

			/* Refuses a symbol name that would keep the source path. */
			return false;
		}

		/* Replaces the path and renews the hash that precedes the string. */
		bcback_app_rename_name((char *)(data + i), kind, rename);
		hash = noct_string_hash((const char *)(data + i));
		data[i - 4] = (uint8_t)(hash >> 24);
		data[i - 3] = (uint8_t)(hash >> 16);
		data[i - 2] = (uint8_t)(hash >> 8);
		data[i - 1] = (uint8_t)hash;
	}

	/* Succeeded: no symbol name of the span carries the source path. */
	return true;
}

/* Test whether any serialized source identity needs canonicalization. */
static bool
bcback_app_inspected_needs_rewrite(
	const struct bytecode_file_module *module,
	const char *logical_source)
{
	uint32_t i;
	int cmp;

	/* Requests a rewrite when the module source differs from logical_source. */
	cmp = strcmp(module->source, logical_source);
	if (cmp != 0)
		return true;

	/* Compares every function source with the portable module identity. */
	for (i = 0; i < module->function_count; i++) {
		cmp = strcmp(module->function[i].source, logical_source);
		if (cmp != 0)
			return true;
	}

	/* Reports that all source identities already match. */
	return false;
}

/* Reject source rewrites that would leave the path in a function name. */
static bool
bcback_app_inspected_safe_to_rewrite(
	const struct bytecode_file_module *module,
	const struct bcback_app_rename *rename)
{
	const struct bytecode_file_function *function;
	enum bcback_app_name_kind kind;
	uint32_t i;
	int cmp;

	/* Inspects every link name; the bytecode is checked while rewritten. */
	for (i = 0; i < module->function_count; i++) {
		function = &module->function[i];

		/* Rejects names that hold a path in a form that is not replaced. */
		kind = bcback_app_classify_name(function->name, rename);
		if (kind == BCBACK_APP_NAME_UNKNOWN)
			return false;

		/* Rejects initializers that do not match the module source name. */
		cmp = strncmp(function->name, "$init.", 6);
		if (cmp == 0) {
			cmp = strcmp(function->name + 6, module->source);
			if (cmp != 0)
				return false;
		}
	}

	/* Succeeded: rewriting the source identity is safe. */
	return true;
}

/* Release every prepared module blob. */
static void
bcback_app_cleanup_blobs(
	uint32_t count,
	struct bcback_app_blob blob[])
{
	uint32_t i;

	/* Ignores null blob arrays during early cleanup. */
	if (blob == NULL)
		return;

	/* Releases each owned canonical module record. */
	for (i = 0; i < count; i++)
		noct_free(blob[i].data);
}

/* Write one raw app container without a shebang. */
static bool
bcback_app_write_stream(
	FILE *stream,
	uint32_t module_count,
	const struct bcback_app_blob module[],
	uint32_t binding_count,
	const struct bcback_app_binding binding[],
	uint32_t root_count,
	const uint32_t root[])
{
	uint32_t i;
	int written_chars;
	size_t written_bytes;
	int stream_error;

	/* Writes the application header and module/binding counts. */
	written_chars = fprintf(stream,
				"Noct App 1.0\nNumber Of Modules\n%u\n"
				"Number Of Bindings\n%u\n",
				module_count,
				binding_count);
	if (written_chars < 0)
		return false;

	/* Writes every require alias and its serialized module index. */
	for (i = 0; i < binding_count; i++) {
		/* Rejects null or empty binding names. */
		if (binding[i].module_name == NULL || binding[i].module_name[0] == '\0')
			return false;

		/* Rejects binding names containing line breaks. */
		if (strchr(binding[i].module_name, '\n') != NULL || strchr(binding[i].module_name, '\r') != NULL)
			return false;

		/* Writes the binding name and target module index. */
		written_chars = fprintf(stream, "%s\n%u\n", binding[i].module_name, binding[i].module_index);
		if (written_chars < 0)
			return false;
	}

	/* Writes the root count header. */
	written_chars = fprintf(stream, "Number Of Roots\n%u\n", root_count);
	if (written_chars < 0)
		return false;

	/* Writes every explicit root index in command-line order. */
	for (i = 0; i < root_count; i++) {
		written_chars = fprintf(stream, "%u\n", root[i]);
		if (written_chars < 0)
			return false;
	}

	/* Writes the modules section header. */
	written_chars = fprintf(stream, "Modules\n");
	if (written_chars < 0)
		return false;

	/* Writes each independently framed canonical 1.1 module record. */
	for (i = 0; i < module_count; i++) {
		/* Rejects empty or missing module blobs. */
		if (module[i].data == NULL || module[i].size == 0)
			return false;

		/* Writes the framed module byte size. */
		written_chars = fprintf(stream, "Module Bytecode Size\n%u\n", module[i].size);
		if (written_chars < 0)
			return false;

		/* Writes the raw canonical module bytes. */
		written_bytes = fwrite(module[i].data, 1, module[i].size, stream);
		if (written_bytes != module[i].size)
			return false;
	}

	/* Writes the container terminator line. */
	written_chars = fprintf(stream, "End App\n");
	if (written_chars < 0)
		return false;

	/* Checks for any deferred stream write error. */
	stream_error = ferror(stream);
	if (stream_error != 0)
		return false;

	/* Succeeded: the raw application container was written to the stream. */
	return true;
}

/* Copy one raw app stream into a checked owned byte blob. */
static bool
bcback_app_stream_to_blob(
	FILE *stream,
	uint8_t **data,
	uint32_t *size)
{
	long stream_size;
	size_t read_size;
	uint32_t blob_size;
	int status;
	size_t bytes_read;

	/* Flushes buffered writes before measuring the stream length. */
	status = fflush(stream);
	if (status != 0)
		return false;

	/* Rejects streams that encountered an earlier I/O error. */
	status = ferror(stream);
	if (status != 0)
		return false;

	/* Queries the total written size and rewinds to the start. */
	stream_size = ftell(stream);
	if (stream_size <= 0)
		return false;
	status = fseek(stream, 0, SEEK_SET);
	if (status != 0)
		return false;

	/* Ensures the stream size fits in both size_t and uint32_t. */
	read_size = (size_t)stream_size;
	if ((long)read_size != stream_size)
		return false;
	blob_size = (uint32_t)read_size;
	if ((size_t)blob_size != read_size)
		return false;

	/* Allocates the owned blob buffer and reads the stream contents. */
	*data = noct_malloc(read_size);
	if (*data == NULL)
		return false;
	bytes_read = fread(*data, 1, read_size, stream);
	if (bytes_read != read_size)
		return false;

	/* Publishes the read byte size to the caller. */
	*size = blob_size;

	/* Succeeded: the stream contents are copied into the owned blob. */
	return true;
}

/* Assemble one complete raw app blob for strict preflight validation. */
static bool
bcback_app_build_blob(
	const char *temporary_base,
	uint32_t module_count,
	const struct bcback_app_blob module[],
	uint32_t binding_count,
	const struct bcback_app_binding binding[],
	uint32_t root_count,
	const uint32_t root[],
	uint8_t **data,
	uint32_t *size)
{
	struct bcback_output output;
	FILE *stream;
	bool opened;
	bool succeeded;

	/* Clears output pointers and temporary output state. */
	memset(&output, 0, sizeof(output));
	*data = NULL;
	*size = 0;

	/* Opens a temporary stream for assembling the raw container. */
	opened = bcback_output_open(&output, temporary_base);
	if (!opened)
		return false;

	/* Retrieves the temporary stream handle. */
	stream = bcback_output_get_stream(&output);

	/* Writes the container records and reads them back as a contiguous blob. */
	succeeded = bcback_app_write_stream(stream,
					    module_count,
					    module,
					    binding_count,
					    binding,
					    root_count,
					    root);
	if (succeeded)
		succeeded = bcback_app_stream_to_blob(stream, data, size);

	/* Discards the temporary file regardless of success or failure. */
	bcback_output_abort(&output);

	/* Releases any partial blob allocation on failure. */
	if (!succeeded) {
		noct_free(*data);
		*data = NULL;
		*size = 0;
		return false;
	}

	/* Succeeded: the assembled application blob is ready for validation. */
	return true;
}
