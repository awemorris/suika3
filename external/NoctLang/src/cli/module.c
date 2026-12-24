/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * CLI-owned source and bytecode module graph.
 */

#include "module.h"

#include "ast.h"
#include "bytecode.h"
#include "bytecode_file.h"
#include "hir.h"
#if defined(NOCT_USE_OPTIMIZER)
#include "fast.h"
#include "hir_fast_checked.h"
#endif
#include "lir.h"
#include "noct.h"

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CLI_MODULE_PATH_MAX	64
#define CLI_MODULE_ERROR_SIZE	512

/*
 * Depth-first visitation state for dependency-order graph construction.
 *
 * Each artifact record transitions from unvisited to visiting while on the
 * active recursion stack, and to visited once appended to postorder.
 */
enum cli_module_state {
	CLI_MODULE_UNVISITED,
	CLI_MODULE_VISITING,
	CLI_MODULE_VISITED
};

/*
 * Owned record for one resolved source or bytecode artifact in the graph.
 *
 * Records live in cli_module_record_table until cli_module_clear_graph or
 * cli_module_reset releases them, and hold detached require and symbol lists
 * that outlive the AST and parser arenas.
 */
struct cli_module_record {
	struct cli_module_artifact artifact;
	uint8_t *storage;
	size_t storage_size;
	uint32_t require_count;
	char **require_name;
	uint32_t function_count;
	char **function_name;
	struct bytecode_file_module bytecode;
	enum cli_module_state state;
	bool owns_storage;
};

/*
 * Owned mapping from one require module name to a graph artifact index.
 *
 * Entries live in cli_module_binding_table for the lifetime of the active
 * module graph and own the heap-allocated module_name string.
 */
struct cli_module_owned_binding {
	struct cli_module_binding binding;
	char *name;
};

/*
 * Command-line search path list strings registered by cli_module_add_path.
 *
 * Entries borrow caller-owned strings and are cleared by cli_module_reset;
 * cli_module_path_count is bounded by CLI_MODULE_PATH_MAX.
 */
static const char *cli_module_path[CLI_MODULE_PATH_MAX];
static uint32_t cli_module_path_count;

/*
 * Dynamic table of all artifacts retained by the active module graph.
 *
 * Owned by the graph until cli_module_clear_graph; cli_module_record_count is
 * the active prefix within cli_module_record_capacity.
 */
static struct cli_module_record *cli_module_record_table;
static uint32_t cli_module_record_count;
static uint32_t cli_module_record_capacity;

/*
 * Dynamic table of unique require-name bindings in the active graph.
 *
 * Owned by the graph until cli_module_clear_graph; cli_module_binding_count
 * is the active prefix within cli_module_binding_capacity.
 */
static struct cli_module_owned_binding *cli_module_binding_table;
static uint32_t cli_module_binding_count;
static uint32_t cli_module_binding_capacity;

/*
 * Dependency-first artifact indices produced by the graph traversal.
 *
 * Populated during cli_module_prepare and freed by cli_module_clear_graph;
 * cli_module_postorder_count tracks the active prefix within capacity.
 */
static uint32_t *cli_module_postorder;
static uint32_t cli_module_postorder_count;
static uint32_t cli_module_postorder_capacity;

/*
 * Explicit root artifact indices supplied to cli_module_build_graph.
 *
 * Owned by the graph until cli_module_clear_graph; cli_module_root_count is
 * the active prefix within cli_module_root_capacity.
 */
static uint32_t *cli_module_root;
static uint32_t cli_module_root_count;
static uint32_t cli_module_root_capacity;

/*
 * Inspected self-contained application container when running a .nbc app.
 *
 * Valid only when cli_module_has_app is true; released by
 * cli_module_clear_graph.
 */
static struct bytecode_file_app cli_module_app;

/*
 * Dependency-first module index order within cli_module_app.
 *
 * Allocated when cli_module_build_app succeeds and freed by
 * cli_module_clear_graph; cli_module_app_order_count matches module_count.
 */
static uint32_t *cli_module_app_order;
static uint32_t cli_module_app_order_count;

/*
 * Callback used during graph construction to resolve require names to paths.
 *
 * Borrowed for the duration of cli_module_build_graph or
 * cli_module_build_input_graph and cleared by cli_module_clear_graph.
 */
static char *(*cli_module_require_resolver)(const char *module_name);

/*
 * Optional test-hook overrides for filesystem existence and read operations.
 *
 * Both default to NULL for standard stdio I/O and are cleared by
 * cli_module_reset.
 */
static bool (*cli_module_file_exists)(const char *path);
static bool (*cli_module_file_reader)(const char *path, uint8_t **data, size_t *size);

/*
 * Active graph build mode (run, compile, or app) governing validation rules.
 *
 * Set at the start of cli_module_build_graph or cli_module_build_input_graph.
 */
static enum cli_module_graph_mode cli_module_mode;

/*
 * Indicates whether cli_module_app holds a validated application container.
 *
 * Cleared to false by cli_module_clear_graph and set true only after
 * cli_module_build_app succeeds.
 */
static bool cli_module_has_app;

/*
 * First diagnostic message recorded during graph construction.
 *
 * An empty first byte means no error has been recorded yet; cleared at the
 * start of graph builds and by cli_module_reset.
 */
static char cli_module_error[CLI_MODULE_ERROR_SIZE];

static void cli_module_clear_graph(void);
static void cli_module_set_error(const char *message, const char *detail);
static void cli_module_set_frontend_error(const char *file, int line, const char *message);
static void cli_module_set_bytecode_error(const char *path, const struct bytecode_file_error *error);
static bool cli_module_name_is_valid(const char *module_name);
static bool cli_module_try_path_list(const char *path_list, const char *module_name, char **resolved_path);
static bool cli_module_try_directory(const char *directory, size_t directory_length, const char *module_name, char **resolved_path);
static bool cli_module_try_suffix(const char *directory, size_t directory_length, const char *module_name, const char *suffix, char **resolved_path);
static bool cli_module_read_file(const char *path, uint8_t **storage, size_t *size);
static bool cli_module_has_suffix(const char *path, const char *suffix);
static bool cli_module_path_is_drive_qualified(const char *path);
static bool cli_module_path_has_parent(const char *path);
static char *cli_module_copy_string(const char *text);
static char *cli_module_make_app_root_source(const char *path, uint32_t root_index);
static char *cli_module_make_app_required_source(const char *path, const char *module_name);
static char *cli_module_make_logical_source(const char *path, bool explicit_root, uint32_t root_index, const char *module_name);
static int cli_module_find_artifact(const char *path);
static int cli_module_find_logical_source(const char *source);
static int cli_module_find_binding(const char *name);
static bool cli_module_grow_records(void);
static bool cli_module_grow_bindings(void);
static bool cli_module_grow_indices(uint32_t **table, uint32_t *capacity, uint32_t count);
static bool cli_module_add_artifact(const char *path, bool explicit_root, uint32_t root_index, const char *module_name, uint32_t *index);
static bool cli_module_add_input_artifact(const char *path, const uint8_t *data, size_t size, uint32_t *index);
static bool cli_module_add_binding(const char *name, uint32_t artifact_index);
static bool cli_module_copy_requires(struct cli_module_record *record, uint32_t count, const char *const name[]);
static bool cli_module_copy_source_functions(struct cli_module_record *record);
static bool cli_module_copy_bytecode_functions(struct cli_module_record *record, const struct bytecode_file_module *module);
static bool cli_module_validate_symbols(void);
static bool cli_module_mark_reachable(uint32_t artifact_index, unsigned char reachable[]);
static bool cli_module_validate_reachable_symbols(const unsigned char reachable[]);
static bool cli_module_prepare_source(uint32_t artifact_index);
static bool cli_module_prepare_bytecode(uint32_t artifact_index, enum bytecode_file_kind kind);
static bool cli_module_classify(uint32_t artifact_index);
static bool cli_module_add_bytecode_prototypes(const struct bytecode_file_module *module);
static bool cli_module_prepare(uint32_t artifact_index);
static int cli_module_find_app_binding(const char *name);
static bool cli_module_visit_app(uint32_t module_index, unsigned char state[]);
static bool cli_module_build_app(const uint8_t *data, size_t size);
static bool cli_module_register_bytecode(struct rt_env *env, const struct bytecode_file_module *module);
static bool cli_module_make_lir(const struct bytecode_file_function *function, struct lir_func *lir);

/*
 * Resets the complete CLI module resolver and owned graph state.
 */
void
cli_module_reset(
	void)
{
	/* Releases the active graph and resets search paths and I/O hooks. */
	cli_module_clear_graph();
	cli_module_path_count = 0;
	cli_module_file_exists = NULL;
	cli_module_file_reader = NULL;
	cli_module_error[0] = '\0';
#if defined(NOCT_USE_OPTIMIZER)
	/* Clears collected checked-prototype metadata from the optimizer. */
	hir_fast_checked_reset_prototypes();
#endif
}

/*
 * Installs custom file-existence and file-read callbacks for testing.
 */
void
cli_module_set_file_io(
	bool (*file_exists)(const char *path),
	bool (*read_file)(const char *path, uint8_t **data, size_t *size))
{
	/* Stores the caller-provided filesystem hooks. */
	cli_module_file_exists = file_exists;
	cli_module_file_reader = read_file;
}

/*
 * Appends one colon-separated CLI module search path.
 */
bool
cli_module_add_path(
	const char *path_list)
{
	/* Rejects null or empty path lists. */
	if (path_list == NULL || path_list[0] == '\0')
		return false;

	/* Rejects additions once the fixed path table is full. */
	if (cli_module_path_count == CLI_MODULE_PATH_MAX)
		return false;

	/* Appends the search path entry. */
	cli_module_path[cli_module_path_count] = path_list;
	cli_module_path_count++;

	/* Succeeded: the search path list was registered. */
	return true;
}

/*
 * Resolves one module using directory-major source-first precedence.
 */
char *
cli_module_resolve(
	const char *module_name)
{
	char *resolved_path;
	uint32_t i;
	bool found;

	/* Rejects module names that are not valid identifiers. */
	if (!cli_module_name_is_valid(module_name))
		return NULL;

	/* Searches the current working directory before explicit path lists. */
	found = cli_module_try_directory(".", 1, module_name, &resolved_path);
	if (found)
		return resolved_path;

	/* Searches explicit path lists in command-line order. */
	for (i = 0; i < cli_module_path_count; i++) {
		found = cli_module_try_path_list(cli_module_path[i], module_name, &resolved_path);
		if (found)
			return resolved_path;
	}

	/* Reports that no matching source or bytecode module was found. */
	return NULL;
}

/*
 * Builds a side-effect-free dependency graph and shared prototype registry.
 */
bool
cli_module_build_graph(
	enum cli_module_graph_mode mode,
	uint32_t root_count,
	const char *const root_path[],
	char *(*require_resolver)(const char *module_name))
{
	char saved_error[CLI_MODULE_ERROR_SIZE];
	uint32_t artifact_index;
	uint32_t i;
	int existing_index;
	bool ok;
	bool succeeded;

	/* Clears any prior graph state before building the new closure. */
	cli_module_clear_graph();
	cli_module_error[0] = '\0';
#if defined(NOCT_USE_OPTIMIZER)
	hir_fast_checked_reset_prototypes();
#endif
	cli_module_mode = mode;
	cli_module_require_resolver = require_resolver;
	succeeded = false;

	/* Requires at least one explicit root module path. */
	if (root_count == 0 || root_path == NULL) {
		cli_module_set_error(N_TR("No input module was specified."), NULL);
		goto cleanup;
	}

	/* Adds every explicit root before traversing dependency edges. */
	for (i = 0; i < root_count; i++) {
		if (root_path[i] == NULL || root_path[i][0] == '\0') {
			cli_module_set_error(N_TR("Invalid input module path."), NULL);
			goto cleanup;
		}

		/* Rejects duplicate explicit root paths. */
		existing_index = cli_module_find_artifact(root_path[i]);
		if (existing_index >= 0) {
			if (mode == CLI_MODULE_GRAPH_APP)
				cli_module_set_error(N_TR("Duplicate Noct App input: %s"), root_path[i]);
			else
				cli_module_set_error(N_TR("Duplicate input module path: %s"), root_path[i]);
			goto cleanup;
		}

		/* Reads and retains the explicit root artifact. */
		ok = cli_module_add_artifact(root_path[i], true, i, NULL, &artifact_index);
		if (!ok)
			goto cleanup;

		/* Records the artifact index in the explicit root list. */
		ok = cli_module_grow_indices(&cli_module_root, &cli_module_root_capacity, cli_module_root_count + 1);
		if (!ok) {
			cli_module_set_error(N_TR("Out of memory building module graph."), NULL);
			goto cleanup;
		}
		cli_module_root[cli_module_root_count] = artifact_index;
		cli_module_root_count++;
	}

	/* Prepares each explicit root and its complete transitive closure. */
	for (i = 0; i < cli_module_root_count; i++) {
		ok = cli_module_prepare(cli_module_root[i]);
		if (!ok)
			goto cleanup;
	}

	/* Validates symbol uniqueness across each loadable root closure. */
	ok = cli_module_validate_symbols();
	if (!ok)
		goto cleanup;

	succeeded = true;

cleanup:
	/* Preserves the diagnostic message while clearing partial graph state. */
	if (!succeeded) {
		memcpy(saved_error, cli_module_error, sizeof(saved_error));
		cli_module_clear_graph();
#if defined(NOCT_USE_OPTIMIZER)
		hir_fast_checked_reset_prototypes();
#endif
		memcpy(cli_module_error, saved_error, sizeof(cli_module_error));
		return false;
	}

	/* Succeeded: the dependency graph and prototypes are ready. */
	return true;
}

/*
 * Builds the run graph around an input that the command has already read.
 */
bool
cli_module_build_input_graph(
	const char *root_path,
	const uint8_t *data,
	size_t size,
	char *(*require_resolver)(const char *module_name))
{
	char saved_error[CLI_MODULE_ERROR_SIZE];
	enum bytecode_file_kind kind;
	uint32_t artifact_index;
	bool ok;
	bool succeeded;

	/* Clears any prior graph state before inspecting the pre-read input. */
	cli_module_clear_graph();
	cli_module_error[0] = '\0';
#if defined(NOCT_USE_OPTIMIZER)
	hir_fast_checked_reset_prototypes();
#endif
	cli_module_mode = CLI_MODULE_GRAPH_RUN;
	cli_module_require_resolver = require_resolver;
	succeeded = false;

	/* Rejects missing root path or buffer arguments. */
	if (root_path == NULL || root_path[0] == '\0' || data == NULL) {
		cli_module_set_error(N_TR("Invalid input module."), NULL);
		goto cleanup;
	}

	/* Handles self-contained application containers directly. */
	kind = bytecode_file_detect(data, size);
	if (kind == BYTECODE_FILE_APP_1_0) {
		ok = cli_module_build_app(data, size);
		if (!ok)
			goto cleanup;
		succeeded = true;
		goto cleanup;
	}

	/* Rejects unrecognized application container versions. */
	if (kind == BYTECODE_FILE_APP_UNKNOWN) {
		cli_module_set_error(N_TR("Unsupported or malformed application version: %s"), root_path);
		goto cleanup;
	}

	/* Retains the borrowed input buffer as the single explicit root. */
	ok = cli_module_add_input_artifact(root_path, data, size, &artifact_index);
	if (!ok)
		goto cleanup;
	ok = cli_module_grow_indices(&cli_module_root, &cli_module_root_capacity, 1);
	if (!ok) {
		cli_module_set_error(N_TR("Out of memory building module graph."), NULL);
		goto cleanup;
	}
	cli_module_root[0] = artifact_index;
	cli_module_root_count = 1;

	/* Prepares the root and its transitive dependencies, then checks symbols. */
	ok = cli_module_prepare(artifact_index);
	if (!ok)
		goto cleanup;
	ok = cli_module_validate_symbols();
	if (!ok)
		goto cleanup;

	succeeded = true;

cleanup:
	/* Preserves the diagnostic message while clearing partial graph state. */
	if (!succeeded) {
		memcpy(saved_error, cli_module_error, sizeof(saved_error));
		cli_module_clear_graph();
#if defined(NOCT_USE_OPTIMIZER)
		hir_fast_checked_reset_prototypes();
#endif
		memcpy(cli_module_error, saved_error, sizeof(cli_module_error));
		return false;
	}

	/* Succeeded: the run graph is built around the pre-read input. */
	return true;
}

/*
 * Registers a fully inspected graph in dependency-first order.
 */
bool
cli_module_register_graph(
	struct rt_env *env)
{
	const struct cli_module_artifact *artifact;
	struct cli_module_record *record;
	uint32_t artifact_index;
	uint32_t i;
	bool registered;

	/* Rejects a null runtime environment. */
	if (env == NULL)
		return false;

	/* Registers every embedded module in dependency order for app runs. */
	if (cli_module_has_app) {
		for (i = 0; i < cli_module_app_order_count; i++) {
			registered = cli_module_register_bytecode(env, &cli_module_app.module[cli_module_app_order[i]]);
			if (!registered)
				return false;
		}

		/* Succeeded: all embedded application modules are registered. */
		return true;
	}

	/* Registers every filesystem artifact in dependency order. */
	for (i = 0; i < cli_module_postorder_count; i++) {
		artifact_index = cli_module_postorder[i];
		record = &cli_module_record_table[artifact_index];
		artifact = &record->artifact;

		/* Registers source text or precompiled bytecode according to kind. */
		if (artifact->kind == CLI_MODULE_SOURCE) {
			registered = noct_register_source(env, artifact->logical_source, (const char *)artifact->data);
			if (!registered)
				return false;
		} else if (artifact->kind == CLI_MODULE_BYTECODE) {
			registered = cli_module_register_bytecode(env, &record->bytecode);
			if (!registered)
				return false;
		} else {
			return false;
		}
	}

	/* Succeeded: all module graph artifacts are registered in the runtime. */
	return true;
}

/*
 * Returns the number of owned graph artifacts.
 */
uint32_t
cli_module_get_artifact_count(
	void)
{
	/* Returns the active count of retained graph artifacts. */
	return cli_module_record_count;
}

/*
 * Returns one borrowed graph artifact descriptor.
 */
const struct cli_module_artifact *
cli_module_get_artifact(
	uint32_t index)
{
	/* Rejects out-of-range artifact indices. */
	if (index >= cli_module_record_count)
		return NULL;

	/* Succeeded: returns the borrowed artifact descriptor. */
	return &cli_module_record_table[index].artifact;
}

/*
 * Returns the dependency-first artifact count.
 */
uint32_t
cli_module_get_postorder_count(
	void)
{
	/* Returns the number of entries in dependency-first postorder. */
	return cli_module_postorder_count;
}

/*
 * Returns one artifact index from dependency-first order.
 */
uint32_t
cli_module_get_postorder_artifact(
	uint32_t index)
{
	assert(index < cli_module_postorder_count);

	/* Returns the artifact index at the requested postorder position. */
	return cli_module_postorder[index];
}

/*
 * Returns the number of module-name bindings.
 */
uint32_t
cli_module_get_binding_count(
	void)
{
	/* Returns the number of resolved require-name bindings. */
	return cli_module_binding_count;
}

/*
 * Returns one borrowed module-name binding.
 */
const struct cli_module_binding *
cli_module_get_binding(
	uint32_t index)
{
	/* Rejects out-of-range binding indices. */
	if (index >= cli_module_binding_count)
		return NULL;

	/* Succeeded: returns the borrowed binding descriptor. */
	return &cli_module_binding_table[index].binding;
}

/*
 * Returns the number of explicit root modules.
 */
uint32_t
cli_module_get_root_count(
	void)
{
	/* Returns the count of explicit root modules. */
	return cli_module_root_count;
}

/*
 * Returns one explicit root artifact index.
 */
uint32_t
cli_module_get_root_artifact(
	uint32_t index)
{
	assert(index < cli_module_root_count);

	/* Returns the artifact index for the requested explicit root. */
	return cli_module_root[index];
}

/*
 * Returns the path that a diagnostic should show for one logical source name.
 */
const char *
cli_module_get_display_path(
	const char *source)
{
	int index;

	/* Keeps a name that belongs to no filesystem artifact. */
	index = cli_module_find_logical_source(source);
	if (index < 0)
		return source;

	/* Succeeded: returns the path that the artifact was read from. */
	return cli_module_record_table[index].artifact.physical_path;
}

/*
 * Returns the last graph-build diagnostic.
 */
const char *
cli_module_get_error(
	void)
{
	/* Returns the static error buffer contents. */
	return cli_module_error;
}

/* Release every graph-owned artifact, binding, and index table. */
static void
cli_module_clear_graph(
	void)
{
	struct cli_module_record *record;
	uint32_t i;
	uint32_t j;

	/* Releases every artifact and its detached metadata. */
	for (i = 0; i < cli_module_record_count; i++) {
		record = &cli_module_record_table[i];
		bytecode_file_cleanup_module(&record->bytecode);

		/* Releases source require names copied out of the AST. */
		if (record->require_name != NULL) {
			for (j = 0; j < record->require_count; j++)
				free(record->require_name[j]);
		}
		free(record->require_name);

		/* Releases every exact function link name copied for validation. */
		for (j = 0; j < record->function_count; j++)
			free(record->function_name[j]);
		free(record->function_name);
		free((char *)record->artifact.logical_source);
		free((char *)record->artifact.physical_path);
		if (record->owns_storage)
			free(record->storage);
	}
	free(cli_module_record_table);
	cli_module_record_table = NULL;
	cli_module_record_count = 0;
	cli_module_record_capacity = 0;

	/* Releases every binding name owned by the graph. */
	for (i = 0; i < cli_module_binding_count; i++)
		free(cli_module_binding_table[i].name);
	free(cli_module_binding_table);
	cli_module_binding_table = NULL;
	cli_module_binding_count = 0;
	cli_module_binding_capacity = 0;

	/* Releases the postorder index array. */
	free(cli_module_postorder);
	cli_module_postorder = NULL;
	cli_module_postorder_count = 0;
	cli_module_postorder_capacity = 0;

	/* Releases the explicit root index array. */
	free(cli_module_root);
	cli_module_root = NULL;
	cli_module_root_count = 0;
	cli_module_root_capacity = 0;

	/* Releases inspected application state and resolver callbacks. */
	bytecode_file_cleanup_app(&cli_module_app);
	memset(&cli_module_app, 0, sizeof(cli_module_app));
	free(cli_module_app_order);
	cli_module_app_order = NULL;
	cli_module_app_order_count = 0;
	cli_module_require_resolver = NULL;
	cli_module_has_app = false;
}

/* Store one fixed diagnostic with an optional string detail. */
static void
cli_module_set_error(
	const char *message,
	const char *detail)
{
	/* Preserves the first diagnostic recorded for the current build. */
	if (cli_module_error[0] != '\0')
		return;

	/* Formats either a plain message or one with a single string detail. */
	if (detail == NULL) {
		snprintf(cli_module_error, sizeof(cli_module_error), "%s", message);
	} else {
		snprintf(cli_module_error, sizeof(cli_module_error), message, detail);
	}
}

/* Preserve one exact frontend diagnostic across parser cleanup. */
static void
cli_module_set_frontend_error(
	const char *file,
	int line,
	const char *message)
{
	const char *safe_file;
	const char *safe_message;

	/* Preserves the first diagnostic recorded for the current build. */
	if (cli_module_error[0] != '\0')
		return;

	/* Substitutes defaults when frontend fields are unset. */
	safe_file = "";
	if (file != NULL)
		safe_file = file;
	safe_message = "Frontend compilation failed.";
	if (message != NULL)
		safe_message = message;

	/* Formats the file, line, and compiler error into cli_module_error. */
	snprintf(cli_module_error, sizeof(cli_module_error), "%s:%d: %s", safe_file, line, safe_message);
}

/* Preserve one exact CLI bytecode inspector diagnostic. */
static void
cli_module_set_bytecode_error(
	const char *path,
	const struct bytecode_file_error *error)
{
	/* Preserves the first diagnostic recorded for the current build. */
	if (cli_module_error[0] != '\0')
		return;

	/* Formats the bytecode path, offset, and inspector error message. */
	snprintf(cli_module_error,
		 sizeof(cli_module_error),
		 "Malformed bytecode module %s at byte %lu: %s",
		 path,
		 (unsigned long)error->offset,
		 error->message);
}

/* Check whether a module name is safe to append to a directory. */
static bool
cli_module_name_is_valid(
	const char *module_name)
{
	const unsigned char *cursor;

	/* Rejects null, empty, or digit-leading module names. */
	if (module_name == NULL || module_name[0] == '\0')
		return false;
	if (module_name[0] >= '0' && module_name[0] <= '9')
		return false;

	/* Accepts the same ASCII identifier characters as the lexer. */
	cursor = (const unsigned char *)module_name;
	while (*cursor != '\0') {
		if (!(*cursor >= 'A' && *cursor <= 'Z') &&
		    !(*cursor >= 'a' && *cursor <= 'z') &&
		    !(*cursor >= '0' && *cursor <= '9') &&
		    *cursor != '_') {
			return false;
		}
		cursor++;
	}

	/* Succeeded: the module name is a valid identifier. */
	return true;
}

/* Search one colon-separated path list. */
static bool
cli_module_try_path_list(
	const char *path_list,
	const char *module_name,
	char **resolved_path)
{
	const char *start;
	const char *cursor;
	bool drive_colon;
	bool found;

	/* Searches each non-empty directory in the path list. */
	start = path_list;
	cursor = path_list;
	for (;;) {
		/* Treats a Windows drive prefix colon as part of the directory. */
		drive_colon = false;
		if (*cursor == ':' &&
		    cursor == start + 1 &&
		    ((start[0] >= 'A' && start[0] <= 'Z') ||
		     (start[0] >= 'a' && start[0] <= 'z')) &&
		    (cursor[1] == '/' || cursor[1] == '\\')) {
			drive_colon = true;
		}

		/* Tests each directory slice when a separator or NUL is reached. */
		if ((*cursor == ':' && !drive_colon) || *cursor == '\0') {
			if (cursor != start) {
				found = cli_module_try_directory(start, (size_t)(cursor - start), module_name, resolved_path);
				if (found)
					return true;
			}

			if (*cursor == '\0')
				break;
			start = cursor + 1;
		}

		cursor++;
	}

	/* Reports that no directory in the path list contained the module. */
	return false;
}

/* Search source suffixes and then bytecode within one directory. */
static bool
cli_module_try_directory(
	const char *directory,
	size_t directory_length,
	const char *module_name,
	char **resolved_path)
{
	bool found;

	/* Checks .noct source files first. */
	found = cli_module_try_suffix(directory, directory_length, module_name, ".noct", resolved_path);
	if (found)
		return true;

	/* Checks .nct source files second. */
	found = cli_module_try_suffix(directory, directory_length, module_name, ".nct", resolved_path);
	if (found)
		return true;

	/* Checks .nbc bytecode files last. */
	found = cli_module_try_suffix(directory, directory_length, module_name, ".nbc", resolved_path);
	if (found)
		return true;

	/* Reports that the module was not found in this directory. */
	return false;
}

/* Test one directory, module name, and suffix. */
static bool
cli_module_try_suffix(
	const char *directory,
	size_t directory_length,
	const char *module_name,
	const char *suffix,
	char **resolved_path)
{
	FILE *stream;
	char *candidate;
	char *output;
	size_t module_length;
	size_t suffix_length;
	size_t candidate_size;
	bool needs_separator;
	bool exists;

	/* Determines whether a slash must be inserted after directory. */
	module_length = strlen(module_name);
	suffix_length = strlen(suffix);
	needs_separator = false;
	if (directory_length != 0) {
		if (directory[directory_length - 1] != '/' && directory[directory_length - 1] != '\\')
			needs_separator = true;
	}

	/* Computes the candidate path buffer size with overflow checks. */
	if (directory_length > SIZE_MAX - module_length)
		return false;
	candidate_size = directory_length + module_length;
	if (needs_separator) {
		if (candidate_size == SIZE_MAX)
			return false;
		candidate_size++;
	}
	if (candidate_size > SIZE_MAX - suffix_length)
		return false;
	candidate_size += suffix_length;
	if (candidate_size == SIZE_MAX)
		return false;
	candidate_size++;

	/* Allocates and assembles the candidate path string. */
	candidate = malloc(candidate_size);
	if (candidate == NULL)
		return false;
	output = candidate;
	memcpy(output, directory, directory_length);
	output += directory_length;
	if (needs_separator) {
		*output = '/';
		output++;
	}
	memcpy(output, module_name, module_length);
	output += module_length;
	memcpy(output, suffix, suffix_length + 1);

	/* Uses the test-hook existence callback when installed. */
	if (cli_module_file_exists != NULL) {
		exists = cli_module_file_exists(candidate);
		if (!exists) {
			free(candidate);
			return false;
		}
		*resolved_path = candidate;
		return true;
	}

	/* Probes the filesystem by opening the candidate path for reading. */
	stream = fopen(candidate, "rb");
	if (stream == NULL) {
		free(candidate);
		return false;
	}
	if (fclose(stream) != 0) {
		free(candidate);
		return false;
	}

	/* Publishes the resolved path to the caller. */
	*resolved_path = candidate;

	/* Succeeded: the candidate path exists and is readable. */
	return true;
}

/* Read one complete binary artifact into independently owned memory. */
static bool
cli_module_read_file(
	const char *path,
	uint8_t **storage,
	size_t *size)
{
	FILE *stream;
	long length;
	size_t read_size;
	size_t bytes_read;
	int seek_status;
	int close_status;
	bool reader_ok;
	bool succeeded;

	/* Initializes caller-owned output parameters. */
	*storage = NULL;
	*size = 0;
	succeeded = false;

	/* Uses the test-hook reader callback when installed. */
	if (cli_module_file_reader != NULL) {
		reader_ok = cli_module_file_reader(path, storage, size);
		if (reader_ok && *storage != NULL && *size != SIZE_MAX)
			return true;

		free(*storage);
		*storage = NULL;
		*size = 0;
		cli_module_set_error(N_TR("Cannot read module %s."), path);
		return false;
	}

	/* Opens the artifact file in binary mode. */
	stream = fopen(path, "rb");
	if (stream == NULL) {
		cli_module_set_error(N_TR("Cannot open module %s."), path);
		return false;
	}

	/* Measures the file size and rewinds to the start. */
	seek_status = fseek(stream, 0, SEEK_END);
	if (seek_status != 0)
		goto cleanup;
	length = ftell(stream);
	if (length < 0)
		goto cleanup;

	/* Rejects the length that some hosts report for a directory. */
	if (length == LONG_MAX)
		goto cleanup;
	seek_status = fseek(stream, 0, SEEK_SET);
	if (seek_status != 0)
		goto cleanup;

	/* Validates that the file length fits in size_t with a NUL sentinel. */
	read_size = (size_t)length;
	if ((long)read_size != length)
		goto cleanup;
	if (read_size == SIZE_MAX)
		goto cleanup;

	/* Allocates the file buffer and reads the entire payload. */
	*storage = malloc(read_size + 1);
	if (*storage == NULL) {
		cli_module_set_error(N_TR("Out of memory reading module %s."), path);
		goto cleanup;
	}
	bytes_read = fread(*storage, 1, read_size, stream);
	if (bytes_read != read_size)
		goto cleanup;

	/* Appends a NUL terminator for source-text consumers. */
	(*storage)[read_size] = '\0';
	*size = read_size;
	succeeded = true;

cleanup:
	/* Closes the file stream and releases partial storage on failure. */
	close_status = fclose(stream);
	if (close_status != 0)
		succeeded = false;
	if (!succeeded) {
		free(*storage);
		*storage = NULL;
		*size = 0;
		cli_module_set_error(N_TR("Cannot read module %s."), path);
		return false;
	}

	/* Succeeded: the artifact bytes are loaded into owned storage. */
	return true;
}

/* Test one exact case-sensitive path suffix. */
static bool
cli_module_has_suffix(
	const char *path,
	const char *suffix)
{
	size_t path_length;
	size_t suffix_length;
	int cmp;

	/* Rejects paths shorter than the suffix. */
	path_length = strlen(path);
	suffix_length = strlen(suffix);
	if (path_length < suffix_length)
		return false;

	/* Compares the trailing bytes against the suffix. */
	cmp = strcmp(path + path_length - suffix_length, suffix);
	if (cmp != 0)
		return false;

	/* Succeeded: the path ends with the requested suffix. */
	return true;
}

/* Check whether one path starts with a Windows drive qualification. */
static bool
cli_module_path_is_drive_qualified(
	const char *path)
{
	/* Rejects paths shorter than two characters or lacking a colon. */
	if (path[0] == '\0' || path[1] == '\0')
		return false;
	if (path[1] != ':')
		return false;

	/* Accepts ASCII uppercase or lowercase drive letters. */
	if (path[0] >= 'A' && path[0] <= 'Z')
		return true;
	if (path[0] >= 'a' && path[0] <= 'z')
		return true;

	/* Reports that the path does not begin with a drive letter. */
	return false;
}

/* Check whether one path has a parent-directory component. */
static bool
cli_module_path_has_parent(
	const char *path)
{
	const char *component;
	const char *cursor;

	/* Checks each path component at every separator or terminator. */
	component = path;
	cursor = path;
	for (;;) {
		if (*cursor == '/' || *cursor == '\\' || *cursor == '\0') {
			if (cursor - component == 2 && component[0] == '.' && component[1] == '.')
				return true;
			if (*cursor == '\0')
				break;
			component = cursor + 1;
		}
		cursor++;
	}

	/* Reports that no component names a parent directory. */
	return false;
}

/* Copy one NUL-terminated string with checked allocation arithmetic. */
static char *
cli_module_copy_string(
	const char *text)
{
	char *copy;
	size_t length;

	/* Guards against size_t wrap when adding the NUL terminator. */
	length = strlen(text);
	if (length == SIZE_MAX)
		return NULL;

	/* Allocates and copies the string including its terminator. */
	copy = malloc(length + 1);
	if (copy == NULL)
		return NULL;
	memcpy(copy, text, length + 1);

	/* Succeeded: returns the heap-allocated copy. */
	return copy;
}

/* Derive one portable logical name for an explicit app root. */
static char *
cli_module_make_app_root_source(
	const char *path,
	uint32_t root_index)
{
	const char *base;
	const char *component;
	const char *cursor;
	const char *slash;
	const char *backslash;
	char prefix[32];
	char *source;
	char *output;
	size_t path_length;
	size_t component_length;
	size_t prefix_length;
	size_t base_length;
	int prefix_result;
	bool drive_qualified;
	bool has_parent;

	/* Rejects empty paths and paths containing line breaks. */
	path_length = strlen(path);
	if (path_length == 0 || path_length == SIZE_MAX)
		return NULL;
	if (strchr(path, '\n') != NULL || strchr(path, '\r') != NULL)
		return NULL;

	/*
	 * Converts absolute, drive-qualified, and parent-relative root paths to
	 * "roots/<idx>/<base>".  A parent component is not folded into the path
	 * text, because the directory before it may be a symbolic link.
	 */
	drive_qualified = cli_module_path_is_drive_qualified(path);
	has_parent = cli_module_path_has_parent(path);
	if (path[0] == '/' || path[0] == '\\' || drive_qualified || has_parent) {
		base = path;
		slash = strrchr(path, '/');
		backslash = strrchr(path, '\\');
		if (slash != NULL)
			base = slash + 1;
		if (backslash != NULL && backslash + 1 > base)
			base = backslash + 1;
		if (base[0] == '\0' || strcmp(base, "..") == 0)
			return NULL;

		/* Formats the deterministic root-index prefix. */
		prefix_result = snprintf(prefix, sizeof(prefix), "roots/%u/", root_index);
		if (prefix_result < 0 || (size_t)prefix_result >= sizeof(prefix))
			return NULL;

		/* Checks length arithmetic and allocates the portable root name. */
		prefix_length = (size_t)prefix_result;
		base_length = strlen(base);
		if (prefix_length > SIZE_MAX - base_length)
			return NULL;
		if (prefix_length + base_length == SIZE_MAX)
			return NULL;
		source = malloc(prefix_length + base_length + 1);
		if (source == NULL)
			return NULL;
		memcpy(source, prefix, prefix_length);
		memcpy(source + prefix_length, base, base_length + 1);

		/* Succeeded: returns the normalized absolute root source name. */
		return source;
	}

	/* Allocates a buffer for normalizing relative path components. */
	source = malloc(path_length + 1);
	if (source == NULL)
		return NULL;

	/* Normalizes separators and removes empty and current-directory parts. */
	output = source;
	component = path;
	cursor = path;
	for (;;) {
		if (*cursor == '/' || *cursor == '\\' || *cursor == '\0') {
			component_length = (size_t)(cursor - component);
			if (component_length != 0 && !(component_length == 1 && component[0] == '.')) {
				if (output != source) {
					*output = '/';
					output++;
				}
				memcpy(output, component, component_length);
				output += component_length;
			}

			if (*cursor == '\0')
				break;
			component = cursor + 1;
		}
		cursor++;
	}

	/* Rejects relative paths that collapse to an empty string. */
	if (output == source) {
		free(source);
		return NULL;
	}
	*output = '\0';

	/* Succeeded: returns the normalized relative root source name. */
	return source;
}

/* Derive one deterministic portable name for a required app artifact. */
static char *
cli_module_make_app_required_source(
	const char *path,
	const char *module_name)
{
	const char *suffix;
	char *source;
	size_t prefix_length;
	size_t name_length;
	size_t suffix_length;
	size_t source_length;
	bool matched;

	/* Determines the canonical extension from the resolved artifact path. */
	suffix = NULL;
	matched = cli_module_has_suffix(path, ".noct");
	if (matched) {
		suffix = ".noct";
	} else {
		matched = cli_module_has_suffix(path, ".nct");
		if (matched) {
			suffix = ".nct";
		} else {
			matched = cli_module_has_suffix(path, ".nbc");
			if (matched)
				suffix = ".nbc";
		}
	}
	if (suffix == NULL || module_name == NULL)
		return NULL;

	/* Computes the "modules/<name><suffix>" buffer length safely. */
	prefix_length = strlen("modules/");
	name_length = strlen(module_name);
	suffix_length = strlen(suffix);
	if (prefix_length > SIZE_MAX - name_length)
		return NULL;
	source_length = prefix_length + name_length;
	if (source_length > SIZE_MAX - suffix_length)
		return NULL;
	source_length += suffix_length;
	if (source_length == SIZE_MAX)
		return NULL;

	/* Allocates and formats the portable required-module source name. */
	source = malloc(source_length + 1);
	if (source == NULL)
		return NULL;
	memcpy(source, "modules/", prefix_length);
	memcpy(source + prefix_length, module_name, name_length);
	memcpy(source + prefix_length + name_length, suffix, suffix_length + 1);

	/* Succeeded: returns the portable required-module source name. */
	return source;
}

/* Derive one logical source identity for the active graph mode. */
static char *
cli_module_make_logical_source(
	const char *path,
	bool explicit_root,
	uint32_t root_index,
	const char *module_name)
{
	char *source;

	/* Uses root-indexed naming for explicit roots and module naming otherwise. */
	if (explicit_root)
		source = cli_module_make_app_root_source(path, root_index);
	else
		source = cli_module_make_app_required_source(path, module_name);

	/* Reports failure when no portable logical source name could be derived. */
	if (source == NULL)
		return NULL;

	/* Succeeded: returns the derived logical source name. */
	return source;
}

/* Find an artifact by the resolver's exact constructed path identity. */
static int
cli_module_find_artifact(
	const char *path)
{
	uint32_t i;
	int cmp;

	/* Searches every already retained physical path. */
	for (i = 0; i < cli_module_record_count; i++) {
		cmp = strcmp(cli_module_record_table[i].artifact.physical_path, path);
		if (cmp == 0)
			return (int)i;
	}

	/* Reports that no retained artifact matches the path. */
	return -1;
}

/* Find an artifact by its portable application source identity. */
static int
cli_module_find_logical_source(
	const char *source)
{
	uint32_t i;
	int cmp;

	/* Compares each logical identity without normalizing it again. */
	for (i = 0; i < cli_module_record_count; i++) {
		cmp = strcmp(cli_module_record_table[i].artifact.logical_source, source);
		if (cmp == 0)
			return (int)i;
	}

	/* Reports that no retained artifact uses this logical source name. */
	return -1;
}

/* Find a require alias without invoking the resolver again. */
static int
cli_module_find_binding(
	const char *name)
{
	uint32_t i;
	int cmp;

	/* Searches every already resolved require alias. */
	for (i = 0; i < cli_module_binding_count; i++) {
		cmp = strcmp(cli_module_binding_table[i].name, name);
		if (cmp == 0)
			return (int)i;
	}

	/* Reports that the require alias has not been bound yet. */
	return -1;
}

/* Grow the artifact table for one additional record. */
static bool
cli_module_grow_records(
	void)
{
	struct cli_module_record *table;
	uint32_t capacity;

	/* Keeps the existing table when spare capacity remains. */
	if (cli_module_record_count < cli_module_record_capacity)
		return true;

	/* Doubles capacity from an initial size of 8 entries. */
	if (cli_module_record_capacity == 0)
		capacity = 8;
	else
		capacity = cli_module_record_capacity * 2;
	if (capacity < cli_module_record_capacity)
		return false;
	if (sizeof(*table) > SIZE_MAX / (size_t)capacity)
		return false;

	/* Reallocates the artifact record table. */
	table = realloc(cli_module_record_table, (size_t)capacity * sizeof(*table));
	if (table == NULL)
		return false;

	/* Publishes the grown table and capacity. */
	cli_module_record_table = table;
	cli_module_record_capacity = capacity;

	/* Succeeded: the artifact table can hold another record. */
	return true;
}

/* Grow the require-binding table for one additional alias. */
static bool
cli_module_grow_bindings(
	void)
{
	struct cli_module_owned_binding *table;
	uint32_t capacity;

	/* Keeps the existing table when spare capacity remains. */
	if (cli_module_binding_count < cli_module_binding_capacity)
		return true;

	/* Doubles capacity from an initial size of 8 entries. */
	if (cli_module_binding_capacity == 0)
		capacity = 8;
	else
		capacity = cli_module_binding_capacity * 2;
	if (capacity < cli_module_binding_capacity)
		return false;
	if (sizeof(*table) > SIZE_MAX / (size_t)capacity)
		return false;

	/* Reallocates the binding table. */
	table = realloc(cli_module_binding_table, (size_t)capacity * sizeof(*table));
	if (table == NULL)
		return false;

	/* Publishes the grown table and capacity. */
	cli_module_binding_table = table;
	cli_module_binding_capacity = capacity;

	/* Succeeded: the binding table can hold another entry. */
	return true;
}

/* Grow one uint32 index table to at least the requested count. */
static bool
cli_module_grow_indices(
	uint32_t **table,
	uint32_t *capacity,
	uint32_t count)
{
	uint32_t *new_table;
	uint32_t new_capacity;

	/* Keeps the existing table when count fits within capacity. */
	if (count <= *capacity)
		return true;

	/* Doubles capacity until the requested index count fits. */
	new_capacity = 8;
	if (*capacity != 0)
		new_capacity = *capacity;
	while (new_capacity < count) {
		if (new_capacity > UINT32_MAX / 2U)
			return false;
		new_capacity *= 2U;
	}
	if (sizeof(*new_table) > SIZE_MAX / (size_t)new_capacity)
		return false;

	/* Reallocates the index table to the new capacity. */
	new_table = realloc(*table, (size_t)new_capacity * sizeof(*new_table));
	if (new_table == NULL)
		return false;

	/* Publishes the grown table and capacity. */
	*table = new_table;
	*capacity = new_capacity;

	/* Succeeded: the index table can hold at least count elements. */
	return true;
}

/* Read and retain one artifact without classifying its payload yet. */
static bool
cli_module_add_artifact(
	const char *path,
	bool explicit_root,
	uint32_t root_index,
	const char *module_name,
	uint32_t *index)
{
	struct cli_module_record *record;
	char *physical_path;
	char *logical_source;
	uint8_t *storage;
	size_t size;
	size_t path_length;
	int existing_source;
	bool ok;

	/* Initializes cleanup-owned temporaries. */
	physical_path = NULL;
	logical_source = NULL;
	storage = NULL;
	size = 0;

	/* Ensures space in the graph artifact table before reading the file. */
	ok = cli_module_grow_records();
	if (!ok) {
		cli_module_set_error(N_TR("Out of memory building module graph."), NULL);
		return false;
	}

	/* Reads the raw artifact bytes from disk or the test hook. */
	ok = cli_module_read_file(path, &storage, &size);
	if (!ok)
		return false;

	/* Copies the physical path string into owned memory. */
	path_length = strlen(path);
	if (path_length == SIZE_MAX)
		goto oom;
	physical_path = malloc(path_length + 1);
	if (physical_path == NULL)
		goto oom;
	memcpy(physical_path, path, path_length + 1);

	/* Derives the portable logical source identity for this artifact. */
	logical_source = cli_module_make_logical_source(path, explicit_root, root_index, module_name);
	if (logical_source == NULL) {
		free(physical_path);
		free(storage);
		cli_module_set_error(N_TR("Cannot derive a portable source name for %s."), path);
		return false;
	}

	/* Rejects colliding logical source names in application build mode. */
	if (cli_module_mode == CLI_MODULE_GRAPH_APP) {
		existing_source = cli_module_find_logical_source(logical_source);
		if (existing_source >= 0) {
			free(logical_source);
			free(physical_path);
			free(storage);
			cli_module_set_error(N_TR("Duplicate logical source name for %s."), path);
			return false;
		}
	}

	/* Populates the new graph record and returns its index. */
	record = &cli_module_record_table[cli_module_record_count];
	memset(record, 0, sizeof(*record));
	record->artifact.physical_path = physical_path;
	record->artifact.logical_source = logical_source;
	record->artifact.data = storage;
	record->artifact.data_size = size;
	record->artifact.is_explicit_root = explicit_root;
	record->storage = storage;
	record->storage_size = size;
	record->owns_storage = true;
	*index = cli_module_record_count;
	cli_module_record_count++;

	/* Succeeded: the artifact is retained in the graph table. */
	return true;

oom:
	/* Releases temporary strings and storage on out-of-memory failure. */
	free(logical_source);
	free(physical_path);
	free(storage);
	cli_module_set_error(N_TR("Out of memory building module graph."), NULL);

	return false;
}

/* Retain an already-read root without taking ownership of its byte buffer. */
static bool
cli_module_add_input_artifact(
	const char *path,
	const uint8_t *data,
	size_t size,
	uint32_t *index)
{
	struct cli_module_record *record;
	char *physical_path;
	char *logical_source;
	bool ok;

	/* Initializes cleanup-owned path copies. */
	physical_path = NULL;
	logical_source = NULL;

	/* Ensures space in the graph artifact table. */
	ok = cli_module_grow_records();
	if (!ok)
		goto oom;

	/* Copies the physical and logical source names for the root artifact. */
	physical_path = cli_module_copy_string(path);
	if (physical_path == NULL)
		goto oom;
	logical_source = cli_module_make_logical_source(path, true, 0, NULL);
	if (logical_source == NULL) {
		free(physical_path);
		cli_module_set_error(N_TR("Cannot derive a portable source name for %s."), path);
		return false;
	}

	/* Populates the borrowed-storage root record and returns its index. */
	record = &cli_module_record_table[cli_module_record_count];
	memset(record, 0, sizeof(*record));
	record->artifact.physical_path = physical_path;
	record->artifact.logical_source = logical_source;
	record->artifact.data = data;
	record->artifact.data_size = size;
	record->artifact.is_explicit_root = true;
	record->storage = (uint8_t *)(void *)data;
	record->storage_size = size;
	record->owns_storage = false;
	*index = cli_module_record_count;
	cli_module_record_count++;

	/* Succeeded: the pre-read input artifact is retained. */
	return true;

oom:
	/* Releases temporary path strings on allocation failure. */
	free(logical_source);
	free(physical_path);
	cli_module_set_error(N_TR("Out of memory building module graph."), NULL);

	return false;
}

/* Retain one unique require alias and its artifact index. */
static bool
cli_module_add_binding(
	const char *name,
	uint32_t artifact_index)
{
	struct cli_module_owned_binding *binding;
	char *copy;
	bool ok;

	/* Ensures space in the binding table. */
	ok = cli_module_grow_bindings();
	if (!ok)
		return false;

	/* Copies the require alias name into owned memory. */
	copy = malloc(strlen(name) + 1);
	if (copy == NULL)
		return false;
	strcpy(copy, name);

	/* Appends the binding entry. */
	binding = &cli_module_binding_table[cli_module_binding_count];
	memset(binding, 0, sizeof(*binding));
	binding->name = copy;
	binding->binding.module_name = copy;
	binding->binding.artifact_index = artifact_index;
	cli_module_binding_count++;

	/* Succeeded: the require binding is recorded. */
	return true;
}

/* Copy one require list beyond the parser or AST lifetime. */
static bool
cli_module_copy_requires(
	struct cli_module_record *record,
	uint32_t count,
	const char *const name[])
{
	uint32_t i;

	/* Records the count and handles modules with no require edges. */
	record->require_count = count;
	if (count == 0)
		return true;
	if (name == NULL)
		return false;
	if (sizeof(*record->require_name) > SIZE_MAX / (size_t)count)
		return false;

	/* Allocates the require name pointer array. */
	record->require_name = calloc((size_t)count, sizeof(*record->require_name));
	if (record->require_name == NULL)
		return false;

	/* Copies every require name in declaration order. */
	for (i = 0; i < count; i++) {
		record->require_name[i] = malloc(strlen(name[i]) + 1);
		if (record->require_name[i] == NULL)
			return false;
		strcpy(record->require_name[i], name[i]);
	}

	/* Succeeded: the require list is owned by the graph record. */
	return true;
}

/* Copy every source AST function link name for closure validation. */
static bool
cli_module_copy_source_functions(
	struct cli_module_record *record)
{
	struct ast_func_list *function_list;
	struct ast_func *function;
	uint32_t count;
	uint32_t i;

	/* Counts every user, static, and synthesized initializer function. */
	function_list = ast_get_func_list();
	count = 0;
	for (function = function_list->list;
	     function != NULL;
	     function = function->next) {
		if (count == UINT32_MAX)
			return false;
		count++;
	}

	/* Records the count and handles source modules with no functions. */
	record->function_count = count;
	if (count == 0)
		return true;
	if (sizeof(*record->function_name) > SIZE_MAX / (size_t)count)
		return false;

	/* Allocates the function name array. */
	record->function_name = calloc((size_t)count, sizeof(*record->function_name));
	if (record->function_name == NULL)
		return false;

	/* Deep-copies names before releasing the AST arena. */
	function = function_list->list;
	for (i = 0; i < count; i++) {
		if (function == NULL || function->name == NULL)
			return false;
		record->function_name[i] = cli_module_copy_string(function->name);
		if (record->function_name[i] == NULL)
			return false;
		function = function->next;
	}

	/* Succeeded: all AST function link names are copied. */
	return true;
}

/* Copy every inspected bytecode function link name for validation. */
static bool
cli_module_copy_bytecode_functions(
	struct cli_module_record *record,
	const struct bytecode_file_module *module)
{
	uint32_t i;

	/* Records the count and handles bytecode modules with no functions. */
	record->function_count = module->function_count;
	if (module->function_count == 0)
		return true;
	if (sizeof(*record->function_name) > SIZE_MAX / (size_t)module->function_count)
		return false;

	/* Allocates the function name array. */
	record->function_name = calloc((size_t)module->function_count, sizeof(*record->function_name));
	if (record->function_name == NULL)
		return false;

	/* Deep-copies every exact name from the detached descriptor. */
	for (i = 0; i < module->function_count; i++) {
		record->function_name[i] = cli_module_copy_string(module->function[i].name);
		if (record->function_name[i] == NULL)
			return false;
	}

	/* Succeeded: all bytecode function link names are copied. */
	return true;
}

/* Validate each independently loadable root closure's link names. */
static bool
cli_module_validate_symbols(
	void)
{
	unsigned char *reachable;
	uint32_t i;
	bool ok;
	bool succeeded;

	/* Allocates the per-artifact reachability bitmap. */
	reachable = calloc((size_t)cli_module_record_count, sizeof(*reachable));
	if (reachable == NULL) {
		cli_module_set_error(N_TR("Out of memory validating module graph."), NULL);
		return false;
	}
	succeeded = false;

	/* Validates either the unified app closure or each standalone root. */
	if (cli_module_mode == CLI_MODULE_GRAPH_APP) {
		/* Marks the union embedded in one application container. */
		for (i = 0; i < cli_module_root_count; i++) {
			ok = cli_module_mark_reachable(cli_module_root[i], reachable);
			if (!ok)
				goto cleanup;
		}
		ok = cli_module_validate_reachable_symbols(reachable);
		if (!ok)
			goto cleanup;
	} else {
		/* Validates every standalone root and its dependencies separately. */
		for (i = 0; i < cli_module_root_count; i++) {
			memset(reachable, 0, (size_t)cli_module_record_count * sizeof(*reachable));
			ok = cli_module_mark_reachable(cli_module_root[i], reachable);
			if (!ok)
				goto cleanup;
			ok = cli_module_validate_reachable_symbols(reachable);
			if (!ok)
				goto cleanup;
		}
	}

	succeeded = true;

cleanup:
	/* Releases the temporary reachability bitmap. */
	free(reachable);

	/* Reports symbol validation or allocation failure. */
	if (!succeeded)
		return false;

	/* Succeeded: all closure link names are unique and valid. */
	return true;
}

/* Mark one artifact's complete require closure. */
static bool
cli_module_mark_reachable(
	uint32_t artifact_index,
	unsigned char reachable[])
{
	struct cli_module_record *record;
	int binding_index;
	uint32_t dependency_index;
	uint32_t i;
	bool ok;

	/* Rejects invalid indices and short-circuits already marked artifacts. */
	if (artifact_index >= cli_module_record_count)
		return false;
	if (reachable[artifact_index] != 0)
		return true;

	/* Marks this artifact and traverses its resolved require bindings. */
	reachable[artifact_index] = 1;
	record = &cli_module_record_table[artifact_index];
	for (i = 0; i < record->require_count; i++) {
		binding_index = cli_module_find_binding(record->require_name[i]);
		if (binding_index < 0)
			return false;
		dependency_index = cli_module_binding_table[(uint32_t)binding_index].binding.artifact_index;
		ok = cli_module_mark_reachable(dependency_index, reachable);
		if (!ok)
			return false;
	}

	/* Succeeded: the artifact and its transitive dependencies are marked. */
	return true;
}

/* Validate exact names inside one marked root closure. */
static bool
cli_module_validate_reachable_symbols(
	const unsigned char reachable[])
{
	struct cli_module_record *record;
	const char *name;
	uint32_t initializer_count;
	uint32_t i;
	uint32_t j;
	uint32_t previous_artifact;
	uint32_t previous_function;
	uint32_t limit;
	int cmp;

	/* Checks every artifact belonging to this root closure. */
	for (i = 0; i < cli_module_record_count; i++) {
		if (reachable[i] == 0)
			continue;

		record = &cli_module_record_table[i];
		initializer_count = 0;

		/* Compares each exact link name with every preceding function. */
		for (j = 0; j < record->function_count; j++) {
			name = record->function_name[j];
			cmp = strncmp(name, "$init.", 6);
			if (cmp == 0)
				initializer_count++;

			/* Searches preceding functions in this root closure. */
			for (previous_artifact = 0;
			     previous_artifact <= i;
			     previous_artifact++) {
				if (reachable[previous_artifact] == 0)
					continue;

				limit = cli_module_record_table[previous_artifact].function_count;
				if (previous_artifact == i)
					limit = j;

				/* Searches every preceding name in this artifact. */
				for (previous_function = 0;
				     previous_function < limit;
				     previous_function++) {
					cmp = strcmp(cli_module_record_table[previous_artifact].function_name[previous_function], name);
					if (cmp == 0) {
						cli_module_set_error(
							N_TR("Duplicate public symbol \"%s\" (Duplicate function in module closure)."),
							name);
						return false;
					}
				}
			}
		}

		/* Rejects modules that define more than one initializer. */
		if (initializer_count > 1) {
			cli_module_set_error(N_TR("Multiple initializers in module: %s"), record->artifact.physical_path);
			return false;
		}
	}

	/* Succeeded: all symbols in the marked closure are unique. */
	return true;
}

/* Parse one source artifact and collect its external prototypes. */
static bool
cli_module_prepare_source(
	uint32_t artifact_index)
{
	struct cli_module_record *record;
	const char **require_name;
	uint32_t require_count;
	uint32_t i;
	bool ok;
	bool succeeded;

	/* Initializes cleanup-owned require list state. */
	record = &cli_module_record_table[artifact_index];
	require_name = NULL;
	require_count = 0;
	succeeded = false;

	/* Parses the source text into the global AST arena. */
	ok = ast_build(record->artifact.logical_source, (const char *)record->artifact.data);
	if (!ok) {
		cli_module_set_frontend_error(record->artifact.physical_path, ast_get_error_line(), ast_get_error_message());
		ast_cleanup();
		return false;
	}

#if defined(NOCT_USE_OPTIMIZER)
	/* Collects checked-function prototypes for cross-module optimization. */
	ok = hir_fast_checked_collect_prototypes();
	if (!ok) {
		cli_module_set_frontend_error(record->artifact.physical_path, hir_get_error_line(), hir_get_error_message());
		goto cleanup;
	}
#endif

	/* Copies AST function link names before cleaning up the AST arena. */
	ok = cli_module_copy_source_functions(record);
	if (!ok)
		goto cleanup;

	/* Copies AST require dependencies into detached record storage. */
	require_count = ast_get_require_count();
	if (require_count > 0) {
		if (sizeof(*require_name) > SIZE_MAX / (size_t)require_count)
			goto cleanup;

		require_name = malloc((size_t)require_count * sizeof(*require_name));
		if (require_name == NULL)
			goto cleanup;
	}

	/* Borrows every AST require name for one immediate deep copy. */
	for (i = 0; i < require_count; i++)
		require_name[i] = ast_get_require_name(i);

	ok = cli_module_copy_requires(record, require_count, require_name);
	if (!ok)
		goto cleanup;

	record->artifact.kind = CLI_MODULE_SOURCE;
	succeeded = true;

cleanup:
	/* Releases temporary require pointers and the AST arena. */
	free(require_name);
	ast_cleanup();

	/* Records a fallback diagnostic if preparation failed without one. */
	if (!succeeded) {
		cli_module_set_error(N_TR("Cannot inspect source module %s."), record->artifact.physical_path);
		return false;
	}

	/* Succeeded: the source module's functions and requires are recorded. */
	return true;
}

/* Parse one detached bytecode artifact and collect its prototypes. */
static bool
cli_module_prepare_bytecode(
	uint32_t artifact_index,
	enum bytecode_file_kind kind)
{
	struct cli_module_record *record;
	struct bytecode_file_error error;
	bool ok;

	/* Rejects legacy 1.0 bytecode when building an application container. */
	record = &cli_module_record_table[artifact_index];
	if (cli_module_mode == CLI_MODULE_GRAPH_APP && kind == BYTECODE_FILE_MODULE_1_0) {
		cli_module_set_error(
			N_TR("Legacy 1.0 bytecode cannot be embedded in an application: %s"),
			record->artifact.physical_path);
		return false;
	}

	/* Inspects and validates the raw bytecode module payload. */
	ok = bytecode_file_inspect_module(record->artifact.data, record->artifact.data_size, &record->bytecode, &error);
	if (!ok) {
		cli_module_set_bytecode_error(record->artifact.physical_path, &error);
		return false;
	}

	/* Copies exact function link names for closure uniqueness validation. */
	ok = cli_module_copy_bytecode_functions(record, &record->bytecode);
	if (!ok) {
		cli_module_set_error(N_TR("Cannot collect bytecode link names from %s."), record->artifact.physical_path);
		return false;
	}

	/* Registers external fast prototypes exposed by the bytecode module. */
	ok = cli_module_add_bytecode_prototypes(&record->bytecode);
	if (!ok) {
		cli_module_set_error(N_TR("Cannot collect bytecode prototypes from %s."), record->artifact.physical_path);
		return false;
	}

	/* Copies require dependencies into the graph record. */
	ok = cli_module_copy_requires(record, record->bytecode.require_count, (const char *const *)record->bytecode.require_name);
	if (!ok) {
		cli_module_set_error(N_TR("Out of memory building module graph."), NULL);
		return false;
	}

	record->artifact.kind = CLI_MODULE_BYTECODE;

	/* Succeeded: the bytecode artifact is inspected and indexed. */
	return true;
}

/* Classify one raw artifact after exact executable-shebang stripping. */
static bool
cli_module_classify(
	uint32_t artifact_index)
{
	struct cli_module_record *record;
	const uint8_t *payload;
	size_t payload_size;
	size_t shebang_size;
	enum bytecode_file_kind kind;
	uint32_t registration_size;
	bool has_shebang;
	bool has_nbc_suffix;
	bool size_ok;
	bool ok;
	int cmp;

	/* Strips an exact leading app shebang before detecting the file kind. */
	record = &cli_module_record_table[artifact_index];
	payload = record->storage;
	payload_size = record->storage_size;
	shebang_size = strlen(NOCT_APP_SHEBANG);
	has_shebang = false;
	if (payload_size >= shebang_size) {
		cmp = memcmp(payload, NOCT_APP_SHEBANG, shebang_size);
		if (cmp == 0) {
			payload += shebang_size;
			payload_size -= shebang_size;
			has_shebang = true;
		}
	}

	/* Records the post-shebang payload slice and detects its format. */
	record->artifact.data = payload;
	record->artifact.data_size = payload_size;
	kind = bytecode_file_detect(payload, payload_size);

	/* Rejects .nbc inputs when compiling source modules. */
	if (cli_module_mode == CLI_MODULE_GRAPH_COMPILE && record->artifact.is_explicit_root) {
		has_nbc_suffix = cli_module_has_suffix(record->artifact.physical_path, ".nbc");
		if (has_nbc_suffix) {
			cli_module_set_error(N_TR("Bytecode input is not recompiled: %s"), record->artifact.physical_path);
			return false;
		}
	}

	/* Rejects unrecognized bytecode versions and nested app containers. */
	if (kind == BYTECODE_FILE_MODULE_UNKNOWN) {
		cli_module_set_error(
			N_TR("Unsupported or malformed bytecode version: %s"),
			record->artifact.physical_path);
		return false;
	}
	if (kind == BYTECODE_FILE_APP_UNKNOWN || kind == BYTECODE_FILE_APP_1_0) {
		cli_module_set_error(
			N_TR("Application container cannot be used as a module: %s"),
			record->artifact.physical_path);
		return false;
	}

	/* Handles plain source files after rejecting embedded NUL bytes. */
	if (kind == BYTECODE_FILE_UNKNOWN) {
		if (memchr(payload, '\0', payload_size) != NULL) {
			cli_module_set_error(N_TR("NUL in source module: %s"), record->artifact.physical_path);
			return false;
		}

		ok = cli_module_prepare_source(artifact_index);
		if (!ok)
			return false;

		/* Succeeded: the source module was classified and prepared. */
		return true;
	}

	/* Rejects bytecode roots in compile mode and shebangs on required modules. */
	if (record->artifact.is_explicit_root && cli_module_mode == CLI_MODULE_GRAPH_COMPILE) {
		cli_module_set_error(N_TR("Bytecode input is not recompiled: %s"), record->artifact.physical_path);
		return false;
	}
	if (has_shebang && !record->artifact.is_explicit_root) {
		cli_module_set_error(
			N_TR("Executable bytecode wrapper cannot be required: %s"),
			record->artifact.physical_path);
		return false;
	}

	/* Checks that the payload size fits the runtime registration interface. */
	size_ok = bytecode_file_check_registration_size(payload_size, &registration_size);
	if (!size_ok) {
		cli_module_set_error(N_TR("Bytecode module is too large: %s"), record->artifact.physical_path);
		return false;
	}

	/* Inspects and indexes the classified bytecode module. */
	ok = cli_module_prepare_bytecode(artifact_index, kind);
	if (!ok)
		return false;

	/* Succeeded: the bytecode module was classified and prepared. */
	return true;
}

/* Add externally visible prototypes from one inspected bytecode module. */
static bool
cli_module_add_bytecode_prototypes(
	const struct bytecode_file_module *module)
{
#if defined(NOCT_USE_OPTIMIZER)
	const struct bytecode_file_function *function;
	const struct fast_signature *signature;
	uint32_t i;
	int cmp;
	bool added;

	/* Adds every non-static, non-initializer link name. */
	for (i = 0; i < module->function_count; i++) {
		function = &module->function[i];
		cmp = strncmp(function->name, "$static.", 8);
		if (cmp == 0)
			continue;
		cmp = strncmp(function->name, "$init.", 6);
		if (cmp == 0)
			continue;

		signature = NULL;
		if (function->is_fast)
			signature = fast_info_signature(function->fast_info);
		added = hir_fast_checked_add_prototype(function->name, function->is_fast, signature);
		if (!added)
			return false;
	}
#else
	UNUSED_PARAMETER(module);
#endif

	/* Succeeded: all external prototypes were registered. */
	return true;
}

/* Prepare one artifact and append it after all of its dependencies. */
static bool
cli_module_prepare(
	uint32_t artifact_index)
{
	struct cli_module_record *record;
	const char *require_name;
	char *resolved_path;
	uint32_t dependency_index;
	uint32_t require_count;
	uint32_t i;
	int binding_index;
	int existing_index;
	bool ok;

	/* Returns immediately if visited or rejects circular require chains. */
	record = &cli_module_record_table[artifact_index];
	if (record->state == CLI_MODULE_VISITED)
		return true;
	if (record->state == CLI_MODULE_VISITING) {
		cli_module_set_error(N_TR("Circular require involving %s."), record->artifact.physical_path);
		return false;
	}

	/* Classifies and parses this artifact before visiting its dependencies. */
	record->state = CLI_MODULE_VISITING;
	ok = cli_module_classify(artifact_index);
	if (!ok)
		return false;

	/* Resolves and prepares every require edge in declaration order. */
	require_count = cli_module_record_table[artifact_index].require_count;
	for (i = 0; i < require_count; i++) {
		require_name = cli_module_record_table[artifact_index].require_name[i];
		binding_index = cli_module_find_binding(require_name);
		if (binding_index >= 0) {
			dependency_index = cli_module_binding_table[(uint32_t)binding_index].binding.artifact_index;
		} else {
			if (cli_module_require_resolver == NULL) {
				cli_module_set_error(
					N_TR("No resolver is available for required module '%s'."),
					require_name);
				return false;
			}
			resolved_path = cli_module_require_resolver(require_name);
			if (resolved_path == NULL) {
				cli_module_set_error(N_TR("Cannot resolve required module '%s'."), require_name);
				return false;
			}

			/* Reuses an existing artifact or adds a newly resolved one. */
			existing_index = cli_module_find_artifact(resolved_path);
			if (existing_index >= 0) {
				dependency_index = (uint32_t)existing_index;
				free(resolved_path);
			} else {
				ok = cli_module_add_artifact(resolved_path, false, 0, require_name, &dependency_index);
				free(resolved_path);
				if (!ok)
					return false;
			}

			/* Records the unique binding for this require name. */
			ok = cli_module_add_binding(require_name, dependency_index);
			if (!ok) {
				cli_module_set_error(N_TR("Out of memory building module graph."), NULL);
				return false;
			}
		}

		/* Recursively prepares the dependency before appending this module. */
		ok = cli_module_prepare(dependency_index);
		if (!ok)
			return false;
	}

	/* Appends this artifact to the dependency-first postorder list. */
	ok = cli_module_grow_indices(&cli_module_postorder, &cli_module_postorder_capacity, cli_module_postorder_count + 1);
	if (!ok) {
		cli_module_set_error(N_TR("Out of memory building module graph."), NULL);
		return false;
	}
	cli_module_postorder[cli_module_postorder_count] = artifact_index;
	cli_module_postorder_count++;
	cli_module_record_table[artifact_index].state = CLI_MODULE_VISITED;

	/* Succeeded: the artifact and all dependencies are in postorder. */
	return true;
}

/* Find one embedded application binding without filesystem lookup. */
static int
cli_module_find_app_binding(
	const char *name)
{
	uint32_t i;
	int cmp;

	/* Searches every validated name-to-module binding. */
	for (i = 0; i < cli_module_app.binding_count; i++) {
		cmp = strcmp(cli_module_app.binding[i].module_name, name);
		if (cmp == 0)
			return (int)cli_module_app.binding[i].module_index;
	}

	/* Reports that no embedded binding matches name. */
	return -1;
}

/* Append one embedded module after recursively visiting its dependencies. */
static bool
cli_module_visit_app(
	uint32_t module_index,
	unsigned char state[])
{
	const struct bytecode_file_module *module;
	int dependency_index;
	uint32_t i;
	bool ok;

	/* Validates index bounds and handles already visited or cyclic nodes. */
	if (module_index >= cli_module_app.module_count)
		return false;
	if (state[module_index] == CLI_MODULE_VISITED)
		return true;
	if (state[module_index] == CLI_MODULE_VISITING)
		return false;

	/* Marks the module visiting and recurses on its embedded dependencies. */
	state[module_index] = CLI_MODULE_VISITING;
	module = &cli_module_app.module[module_index];
	for (i = 0; i < module->require_count; i++) {
		dependency_index = cli_module_find_app_binding(module->require_name[i]);
		if (dependency_index < 0)
			return false;
		ok = cli_module_visit_app((uint32_t)dependency_index, state);
		if (!ok)
			return false;
	}

	/* Appends the module to the registration order list. */
	if (cli_module_app_order_count >= cli_module_app.module_count)
		return false;
	cli_module_app_order[cli_module_app_order_count] = module_index;
	cli_module_app_order_count++;
	state[module_index] = CLI_MODULE_VISITED;

	/* Succeeded: the embedded module and its dependencies are ordered. */
	return true;
}

/* Inspect and order one self-contained application container. */
static bool
cli_module_build_app(
	const uint8_t *data,
	size_t size)
{
	struct bytecode_file_error error;
	unsigned char *state;
	uint32_t i;
	bool ok;
	bool succeeded;

	/* Initializes cleanup-owned DFS state. */
	state = NULL;
	succeeded = false;

	/* Inspects and validates the application container payload. */
	ok = bytecode_file_inspect_app(data, size, &cli_module_app, &error);
	if (!ok) {
		cli_module_set_error(N_TR("Malformed application container."), NULL);
		goto cleanup;
	}

	/* Allocates the dependency-first module order and DFS state arrays. */
	cli_module_app_order = malloc((size_t)cli_module_app.module_count * sizeof(*cli_module_app_order));
	if (cli_module_app_order == NULL) {
		cli_module_set_error(N_TR("Out of memory inspecting application."), NULL);
		goto cleanup;
	}
	state = calloc((size_t)cli_module_app.module_count, sizeof(*state));
	if (state == NULL) {
		cli_module_set_error(N_TR("Out of memory inspecting application."), NULL);
		goto cleanup;
	}

	/* Traverses every application root through embedded bindings. */
	for (i = 0; i < cli_module_app.root_count; i++) {
		ok = cli_module_visit_app(cli_module_app.root_index[i], state);
		if (!ok) {
			cli_module_set_error(N_TR("Invalid application dependency graph."), NULL);
			goto cleanup;
		}
	}

	/* Requires every embedded module to appear in the topological order. */
	if (cli_module_app_order_count != cli_module_app.module_count) {
		cli_module_set_error(N_TR("Application contains an unreachable module."), NULL);
		goto cleanup;
	}

	cli_module_has_app = true;
	succeeded = true;

cleanup:
	/* Releases the temporary DFS state array. */
	free(state);

	/* Reports inspection or ordering failure. */
	if (!succeeded)
		return false;

	/* Succeeded: the application container is ordered for registration. */
	return true;
}

/* Convert one inspected bytecode function to the runtime's LIR view. */
static bool
cli_module_make_lir(
	const struct bytecode_file_function *function,
	struct lir_func *lir)
{
	uint32_t i;

	/* Rejects parameter counts exceeding LIR or runtime argument limits. */
	if (function->param_count > LIR_PARAM_SIZE || function->param_count > NOCT_ARG_MAX)
		return false;

	/* Copies the function identity, bytecode slice, and parameter contracts. */
	memset(lir, 0, sizeof(*lir));
	lir->tmpvar_size = function->tmpvar_size;
	lir->bytecode_size = function->bytecode.size;
	lir->bytecode = (uint8_t *)(void *)function->bytecode.data;
	lir->file_name = function->source;
	lir->func_name = function->name;
	lir->param_count = function->param_count;
	for (i = 0; i < function->param_count; i++) {
		lir->param_name[i] = function->param_name[i];
		lir->param_type[i] = function->param_type[i];
		lir->param_packed_type[i] = function->param_packed_type[i];
		lir->param_restricted[i] = function->param_restricted[i];
	}

	/* Copies return metadata and optimizer flags. */
	lir->return_type = function->return_type;
	lir->return_packed_type = function->return_packed_type;
	lir->return_type_checked = function->return_type_checked;
	lir->has_vector_ops = function->has_vector_ops;
	lir->is_fast = function->is_fast;
#if defined(NOCT_USE_OPTIMIZER)
	lir->fast_info = NULL;
	if (function->is_fast)
		lir->fast_info = function->fast_info;
#else
	lir->is_fast = false;
	lir->fast_info = NULL;
#endif
	lir->has_fma_ops = function->has_fma_ops;

	/* Succeeded: the LIR function descriptor is populated. */
	return true;
}

/* Register one inspected module without exposing its file record to core. */
static bool
cli_module_register_bytecode(
	struct rt_env *env,
	const struct bytecode_file_module *module)
{
	struct lir_func *function;
	size_t data_size;
	uint32_t registration_size;
	uint32_t i;
	bool size_ok;
	bool ok;
	bool succeeded;

	/* Initializes cleanup-owned descriptor array. */
	function = NULL;
	succeeded = false;

	/* Succeeds immediately for modules with no functions. */
	if (module->function_count == 0)
		return true;

	/* Guards the LIR descriptor array size against overflow. */
	if (sizeof(*function) > SIZE_MAX / (size_t)module->function_count)
		return false;
	data_size = (size_t)module->function_count * sizeof(*function);
	size_ok = bytecode_file_check_registration_size(data_size, &registration_size);
	if (!size_ok)
		return false;

	/* Allocates the temporary LIR descriptor array. */
	function = calloc((size_t)module->function_count, sizeof(*function));
	if (function == NULL)
		return false;

	/* Builds one file-independent descriptor for every function. */
	for (i = 0; i < module->function_count; i++) {
		ok = cli_module_make_lir(&module->function[i], &function[i]);
		if (!ok)
			goto cleanup;
	}

	/* Registers the LIR descriptor array with the runtime environment. */
	succeeded = noct_register_bytecode(env, (uint8_t *)(void *)function, registration_size);

cleanup:
	/* Releases the temporary LIR descriptor array. */
	free(function);

	/* Reports registration or conversion failure. */
	if (!succeeded)
		return false;

	/* Succeeded: the bytecode module is registered in the runtime. */
	return true;
}
