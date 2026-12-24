/* -*- coding: utf-8; tab-width: 8; indent-tabs-mode: t; -*- */

/*
 * Noct Programming Language
 * Copyright (c) 2025, 2026, Awe Morris
 */

/*
 * CLI: Run Mode
 */

#include <noct/noct.h>
#include "bytecode.h"
#include "bytecode_file.h"
#include "cli-main.h"

#if defined(NOCT_USE_ACCEL)
#include "accel_cli.h"
#endif

#if defined(NOCT_TARGET_WINDOWS)
#include "cli-win32.h"
#endif

#include <limits.h>

/*
 * Classification of the primary program input passed to run mode.
 */
enum cli_program_kind {
	CLI_PROGRAM_SOURCE,
	CLI_PROGRAM_BYTECODE
};

/*
 * Owned buffer and classification metadata for the entry program payload.
 *
 * Populated by prepare_program_input() and released by cleanup_program_input()
 * when command_run() exits.
 */
struct cli_program_input {
	uint8_t *storage;
	size_t storage_size;
	const uint8_t *payload;
	size_t payload_size;
	const char *file_name;
	enum bytecode_file_kind bytecode_kind;
	enum cli_program_kind kind;
	bool has_shebang;
};

/*
 * Active VM instance created for the current run invocation; NULL before
 * VM creation or after cleanup.
 */
static NoctVM *vm;

/*
 * Active execution environment bound to vm; NULL when vm is NULL.
 */
static NoctEnv *env;

/*
 * VM configuration populated from command-line options before VM creation.
 */
static NoctConfig config;

/*
 * Noct array holding the script arguments passed to main().
 */
static NoctValue arg;

/*
 * Index in argv of the program file (or first script argument after -e).
 */
static int file_arg;

/*
 * Index in argv of the inline command string when is_oneliner is true.
 */
static int prog_arg;

/*
 * Number of parameters declared by the entry function main().
 */
static size_t param_count;

/*
 * True when the user supplied an inline program via -e or --one-line.
 */
static bool is_oneliner;

/*
 * True when --gpu or --gpu=SELECTOR was specified on the command line.
 */
static bool gpu_requested;

/*
 * True when --gpu-list was specified to enumerate accelerator devices.
 */
static bool gpu_list_requested;

/*
 * Heap-allocated UTF-8 GPU selector string when --gpu=SELECTOR was given;
 * NULL when using the default device or when GPU acceleration is off.
 */
static char *gpu_name;

/*
 * Owned descriptor for the loaded entry program (file or one-liner).
 */
static struct cli_program_input program_input;

static bool parse_options(int argc, char *argv[]);
static bool parse_gpu_option(int argc, char *argv[], int index);
static int list_gpu_devices(void);
#if defined(NOCT_USE_ACCEL)
static bool print_gpu_device(const char *selector, void *userdata);
#endif
static bool prepare_program_input(int argc, char *argv[]);
static bool prepare_file_input(const char *path);
static bool prepare_oneliner_input(const char *command);
static bool classify_program_input(void);
static void cleanup_program_input(void);
static bool load_program(void);
static bool load_args(int argc, char *argv[]);
static bool check_params(const char *entry_name);

/*
 * Executes a Noct source, bytecode, or application program.
 *
 * Parses VM and runtime options, resolves module dependencies, initializes
 * native libraries and optional GPU acceleration, and invokes main().
 */
int
command_run(
	int argc,
	char *argv[])
{
	NoctValue ret;
	const char *file;
	const char *message;
	int line;
	int result;
	uint32_t arg_count;
	bool ok;

	vm = NULL;
	env = NULL;
	gpu_name = NULL;
	result = 1;
	memset(&program_input, 0, sizeof(program_input));
	noct_set_default_config(&config);
	cli_module_reset();
	config.require_resolver = cli_module_resolve;

	/* Parses command-line options before inspecting program arguments. */
	ok = parse_options(argc, argv);
	if (!ok)
		goto cleanup;

	/* Lists devices before creating source, module, or VM state. */
	if (gpu_list_requested) {
		if (gpu_requested || argc != 2 || file_arg != argc || is_oneliner) {
			wide_printf(N_TR("--gpu-list must be used by itself.\n"));
			cli_module_reset();
			return 1;
		}

		result = list_gpu_devices();
		cli_module_reset();

		/* Reports device enumeration failure if non-zero. */
		if (result != 0)
			return result;

		/* Succeeded: listed suitable GPU devices. */
		return 0;
	}

	/* Falls back to REPL or usage when no program input was provided. */
	if (file_arg == argc && !is_oneliner) {
		if (argc == 1) {
#if defined(NOCT_USE_REPL)
			result = command_repl();
			goto cleanup;
#else
			show_usage();
			goto cleanup;
#endif
		}
		goto cleanup;
	}

	/* Loads and classifies the entry file or one-liner source. */
	ok = prepare_program_input(argc, argv);
	if (!ok)
		goto cleanup;

	/* Builds the module dependency graph rooted at the entry input. */
	ok = cli_module_build_input_graph(program_input.file_name,
					  program_input.payload,
					  program_input.payload_size,
					  config.require_resolver);
	if (!ok) {
		wide_printf(N_TR("%s\n"), cli_module_get_error());
		goto cleanup;
	}

	/* Rejects GPU acceleration when running precompiled bytecode. */
	if (gpu_requested && program_input.kind != CLI_PROGRAM_SOURCE) {
		wide_printf(N_TR("GPU acceleration is available only when running Noct source.\n"));
		goto cleanup;
	}

#if !defined(NOCT_USE_ACCEL)
	/* Rejects GPU acceleration when built without accelerator support. */
	if (gpu_requested) {
		wide_printf(N_TR("GPU acceleration is not available in this build.\n"));
		goto cleanup;
	}
#endif

	/* Creates the Noct VM and execution environment. */
	ok = noct_create_vm(&vm, &env, &config);
	if (!ok) {
		wide_printf(N_TR("Out of memory.\n"));
		goto cleanup;
	}

	/* Registers CLI native functions such as print(). */
	ok = register_cli_cfunc(env);
	if (!ok) {
		wide_printf(N_TR("Out of memory.\n"));
		goto cleanup;
	}

#if defined(NOCT_USE_SYSTEM)
	/* Registers the system API. */
	ok = noct_register_api_system(env);
	if (!ok) {
		wide_printf(N_TR("Out of memory.\n"));
		goto cleanup;
	}
#endif

#if defined(NOCT_USE_CONSOLE)
	/* Registers the console API. */
	ok = noct_register_api_console(env);
	if (!ok) {
		wide_printf(N_TR("Out of memory.\n"));
		goto cleanup;
	}
#endif

#if defined(NOCT_USE_FILE)
	/* Registers the file I/O API. */
	ok = noct_register_api_file(env);
	if (!ok) {
		wide_printf(N_TR("Out of memory.\n"));
		goto cleanup;
	}
#endif

#if defined(NOCT_USE_TERM)
	/* Registers the regular expression API. */
	ok = noct_register_api_regex(env);
	if (!ok) {
		wide_printf(N_TR("Out of memory.\n"));
		goto cleanup;
	}
#endif

#if defined(NOCT_USE_MULTITHREAD)
	/* Registers the multithreading API. */
	ok = noct_register_api_thread(env);
	if (!ok) {
		wide_printf(N_TR("Out of memory.\n"));
		goto cleanup;
	}
#endif

#if defined(NOCT_USE_HTTPSERVER)
	/* Registers the HTTP server API. */
	ok = noct_register_api_httpserver(env);
	if (!ok) {
		wide_printf(N_TR("Out of memory.\n"));
		goto cleanup;
	}
#endif

#if defined(NOCT_USE_TERM)
	/* Registers the terminal API. */
	ok = noct_register_api_term(env);
	if (!ok) {
		wide_printf(N_TR("Out of memory.\n"));
		goto cleanup;
	}
#endif

#if defined(NOCT_USE_BEUI)
	/* Registers the BEUI API. */
	ok = noct_register_api_beui(env);
	if (!ok) {
		wide_printf(N_TR("Out of memory.\n"));
		goto cleanup;
	}
#endif

#if defined(NOCT_USE_PROCESS)
	/* Registers the process API. */
	ok = noct_register_api_process(env);
	if (!ok) {
		wide_printf(N_TR("Out of memory.\n"));
		goto cleanup;
	}
#endif

#if defined(NOCT_USE_ACCEL)
	/* Initializes GPU acceleration when requested by the user. */
	if (gpu_requested) {
		ok = accel_initialize(vm, env, gpu_name);
		if (!ok)
			goto runtime_error;
	}
#endif

	/* Registers all modules in the dependency graph into the VM. */
	ok = load_program();
	if (!ok)
		goto runtime_error;

	/* Builds the script argument array for main(). */
	ok = load_args(argc, argv);
	if (!ok)
		goto runtime_error;

	/* Validates that main() exists and takes zero or one parameter. */
	ok = check_params("main");
	if (!ok)
		goto cleanup;

	/* Invokes main() with zero or one argument according to its signature. */
	if (param_count == 0) {
		arg_count = 0;
	} else {
		arg_count = 1;
	}
	ok = noct_enter_vm(env, "main", arg_count, &arg, &ret);
	if (!ok)
		goto runtime_error;

	result = 0;
	goto cleanup;

runtime_error:
	noct_get_error_file(env, &file);
	file = cli_module_get_display_path(file);
	noct_get_error_line(env, &line);
	noct_get_error_message(env, &message);
	wide_printf(N_TR("%s:%d: Error: %s\n"), file, line, message);

cleanup:
	if (vm != NULL) {
#if defined(NOCT_USE_ACCEL)
		accel_finalize(vm);
#endif
		ok = noct_destroy_vm(vm);
		if (!ok)
			result = 1;
		vm = NULL;
		env = NULL;
	}

	free(gpu_name);
	gpu_name = NULL;

	cleanup_program_input();
	cli_module_reset();

	/* Reports runtime or initialization failure. */
	if (result != 0)
		return result;

	/* Succeeded: the program ran to completion. */
	return 0;
}

/* Parse leading VM and runtime options from argv. */
static bool
parse_options(
	int argc,
	char *argv[])
{
	int i;
	int optimize_level;
	int match;
	bool lineinfo;
	bool ok;
	enum cli_optimize_level_result optimize_result;

	file_arg = 1;
	is_oneliner = false;
	gpu_requested = false;
	gpu_list_requested = false;

	/* Scans options until the first non-option positional argument. */
	for (i = 1; i < argc; i++) {
		if (argv[i][0] != '-')
			break;

		/* Disables JIT compilation when -j0 is given. */
		match = strcmp(argv[i], "-j0");
		if (match == 0) {
			config.jit_enable = false;
			file_arg++;
			continue;
		}

		/* Enables JIT compilation when -j is given. */
		match = strcmp(argv[i], "-j");
		if (match == 0) {
			config.jit_enable = true;
			file_arg++;
			continue;
		}

		/* Overrides the JIT code buffer size. */
		match = strncmp(argv[i], "--jit-code-size=", 16);
		if (match == 0) {
			config.jit_code_size = (size_t)atoi(argv[i] + 16);
			file_arg++;
			continue;
		}

		/* Parses -O optimization preset flags. */
		optimize_result = parse_optimize_level_option(argv[i], &optimize_level, &lineinfo);
		if (optimize_result == CLI_OPTIMIZE_LEVEL_VALID) {
			config.optimize_level = optimize_level;
			config.line_info = lineinfo;
			file_arg++;
			continue;
		}
		if (optimize_result == CLI_OPTIMIZE_LEVEL_INVALID) {
			wide_printf(N_TR("Invalid optimize-level option %s.\n"), argv[i]);
			return false;
		}

		/* Enables SIMD loop vectorization diagnostics. */
		match = strcmp(argv[i], "--simd-info");
		if (match == 0) {
			config.simd_info = true;
			file_arg++;
			continue;
		}

		/* Parses --gpu or --gpu=SELECTOR accelerator selection. */
		if (strcmp(argv[i], "--gpu") == 0 || strncmp(argv[i], "--gpu=", 6) == 0) {
			ok = parse_gpu_option(argc, argv, i);
			if (!ok)
				return false;
			file_arg++;
			continue;
		}

		/* Requests GPU device enumeration. */
		match = strcmp(argv[i], "--gpu-list");
		if (match == 0) {
			if (gpu_list_requested) {
				wide_printf(N_TR("--gpu-list may be specified only once.\n"));
				return false;
			}
			gpu_list_requested = true;
			file_arg++;
			continue;
		}

		/* Appends module search directories from --path=. */
		match = strncmp(argv[i], "--path=", 7);
		if (match == 0) {
			ok = cli_module_add_path(argv[i] + 7);
			if (!ok) {
				wide_printf(N_TR("Invalid --path option.\n"));
				return false;
			}
			file_arg++;
			continue;
		}

		/* Configures GC nursery space size. */
		match = strncmp(argv[i], "--gc-nursery-size=", 18);
		if (match == 0) {
			config.gc_nursery_size = (size_t)atoi(argv[i] + 18);
			file_arg++;
			continue;
		}

		/* Configures GC graduate space size. */
		match = strncmp(argv[i], "--gc-graduate-size=", 19);
		if (match == 0) {
			config.gc_graduate_size = (size_t)atoi(argv[i] + 19);
			file_arg++;
			continue;
		}

		/* Configures GC tenure space size. */
		match = strncmp(argv[i], "--gc-tenure-size=", 17);
		if (match == 0) {
			config.gc_tenure_size = (size_t)atoi(argv[i] + 17);
			file_arg++;
			continue;
		}

		/* Configures the large-object promotion threshold. */
		match = strncmp(argv[i], "--gc-lop-threshold=", 19);
		if (match == 0) {
			config.gc_lop_threshold = (size_t)atoi(argv[i] + 19);
			file_arg++;
			continue;
		}

		/* Configures the GC promotion threshold. */
		match = strncmp(argv[i], "--gc-promotion-threshold=", 25);
		if (match == 0) {
			config.gc_promotion_threshold = (size_t)atoi(argv[i] + 25);
			file_arg++;
			continue;
		}

		/* Handles inline one-liner execution via -e or --one-line. */
		if (strncmp(argv[i], "--one-line", 10) == 0 || strcmp(argv[i], "-e") == 0) {
			if (argc <= (int)i + 1) {
				wide_printf(N_TR("Specify a command.\n"));
				return true;
			}
			is_oneliner = true;
			prog_arg = i + 1;
			i++;
			file_arg++;
			continue;
		}

		wide_printf(N_TR("Unknown option %s.\n"), argv[i]);
		return false;
	}

	/* Succeeded: all leading options were parsed. */
	return true;
}

/* List every suitable accelerator device in canonical selector form. */
static int
list_gpu_devices(
	void)
{
#if defined(NOCT_USE_ACCEL)
	char error[256];
	size_t device_count;
	bool ok;

	error[0] = '\0';
	device_count = 0;

	/* Enumerates devices through the private CLI accelerator boundary. */
	ok = accel_list_devices(print_gpu_device,
				NULL,
				error,
				sizeof(error),
				&device_count);
	if (!ok) {
		if (error[0] != '\0') {
			wide_printf(N_TR("GPU enumeration failed: %s\n"), error);
		} else {
			wide_printf(N_TR("GPU enumeration failed.\n"));
		}
		return 1;
	}

	/* Distinguishes an empty suitable-device set from an API failure. */
	if (device_count == 0) {
		wide_printf(N_TR("No suitable GPU device is available.\n"));
		return 1;
	}

	/* Succeeded: listed at least one suitable GPU device. */
	return 0;
#else
	wide_printf(N_TR("GPU acceleration is not available in this build.\n"));

	return 1;
#endif
}

#if defined(NOCT_USE_ACCEL)
/* Print one canonical accelerator selector. */
static bool
print_gpu_device(
	const char *selector,
	void *userdata)
{
	UNUSED_PARAMETER(userdata);

	/* Rejects a missing selector string. */
	if (selector == NULL)
		return false;

	/* Prints the selector line. */
	wide_printf("%s\n", selector);

	/* Succeeded: printed the device selector. */
	return true;
}
#endif

/* Parse one accelerator selection without making it build-dependent. */
static bool
parse_gpu_option(
	int argc,
	char *argv[],
	int index)
{
	const char *option;
	const char *name;
	int match;
#if !defined(NOCT_TARGET_WINDOWS)
	size_t name_size;
#else
	bool ok;
#endif

#if !defined(NOCT_TARGET_WINDOWS)
	UNUSED_PARAMETER(argc);
#endif

	/* Rejects duplicate GPU selection options. */
	if (gpu_requested) {
		wide_printf(N_TR("GPU acceleration may be selected only once.\n"));
		return false;
	}

	/* Accepts bare --gpu using the default device. */
	option = argv[index];
	match = strcmp(option, "--gpu");
	if (match == 0) {
		gpu_requested = true;
		return true;
	}

	/* Rejects an empty selector after --gpu=. */
	name = option + 6;
	if (name[0] == '\0') {
		wide_printf(N_TR("GPU device name must not be empty.\n"));
		return false;
	}

#if defined(NOCT_TARGET_WINDOWS)
	/* Reads the UTF-16 selector from the Windows command line. */
	ok = cli_windows_gpu_name_utf8(argc, index, &gpu_name);
	if (!ok) {
		wide_printf(N_TR("Invalid GPU device name.\n"));
		return false;
	}
#else
	/* Copies the UTF-8 selector on non-Windows platforms. */
	name_size = strlen(name);
	gpu_name = malloc(name_size + 1);
	if (gpu_name == NULL) {
		wide_printf(N_TR("Out of memory.\n"));
		return false;
	}
	memcpy(gpu_name, name, name_size + 1);
#endif

	gpu_requested = true;

	/* Succeeded: recorded the GPU selection. */
	return true;
}

/* Dispatch input loading to either one-liner wrapping or file reading. */
static bool
prepare_program_input(
	int argc,
	char *argv[])
{
	bool ok;

	/* Wraps inline one-liner commands in a synthetic main(). */
	if (is_oneliner) {
		ok = prepare_oneliner_input(argv[prog_arg]);
		if (!ok)
			return false;

		/* Succeeded: prepared the one-liner source input. */
		return true;
	}

	/* Requires a positional file argument when not in one-liner mode. */
	if (file_arg >= argc)
		return false;

	/* Loads and classifies the entry program file. */
	ok = prepare_file_input(argv[file_arg]);
	if (!ok)
		return false;

	/* Succeeded: prepared the file program input. */
	return true;
}

/* Read one program file once into an owned binary descriptor. */
static bool
prepare_file_input(
	const char *path)
{
	FILE *stream;
	long file_size;
	size_t read_size;
	size_t actual_read;
	int seek_rc;
	int close_rc;
	bool succeeded;

	stream = NULL;
	succeeded = false;

	/* Opens the program file in binary mode. */
	stream = fopen(path, "rb");
	if (stream == NULL)
		goto failure;

	/* Measures the file length. */
	seek_rc = fseek(stream, 0, SEEK_END);
	if (seek_rc != 0)
		goto failure;
	file_size = ftell(stream);
	if (file_size < 0)
		goto failure;

	/* Rejects the length that some hosts report for a directory. */
	if (file_size == LONG_MAX)
		goto failure;
	seek_rc = fseek(stream, 0, SEEK_SET);
	if (seek_rc != 0)
		goto failure;

	/* Allocates the file buffer after checking size_t conversion. */
	read_size = (size_t)file_size;
	if ((long)read_size != file_size || read_size == SIZE_MAX)
		goto failure;
	program_input.storage = malloc(read_size + 1);
	if (program_input.storage == NULL) {
		wide_printf(N_TR("Out of memory.\n"));
		goto cleanup;
	}

	/* Reads the entire file payload and closes the stream. */
	actual_read = fread(program_input.storage, 1, read_size, stream);
	if (actual_read != read_size)
		goto failure;
	program_input.storage[read_size] = '\0';
	program_input.storage_size = read_size;
	program_input.file_name = path;
	close_rc = fclose(stream);
	if (close_rc != 0) {
		stream = NULL;
		goto failure;
	}
	stream = NULL;

	/* Classifies the loaded payload as source, bytecode, or application. */
	succeeded = classify_program_input();
	goto cleanup;

failure:
	wide_printf(N_TR("Cannot read file %s.\n"), path);

cleanup:
	if (stream != NULL)
		fclose(stream);
	if (!succeeded) {
		cleanup_program_input();
		return false;
	}

	/* Succeeded: program_input holds the classified file payload. */
	return true;
}

/* Wrap one command-line expression in an owned source descriptor. */
static bool
prepare_oneliner_input(
	const char *command)
{
	const char *prefix;
	const char *suffix;
	size_t prefix_size;
	size_t command_size;
	size_t suffix_size;
	size_t source_size;

	prefix = "func main() { ";
	suffix = "; }";
	prefix_size = strlen(prefix);
	command_size = strlen(command);
	suffix_size = strlen(suffix);

	/* Guards against size_t overflow when computing the wrapped length. */
	if (prefix_size > SIZE_MAX - command_size)
		return false;
	source_size = prefix_size + command_size;
	if (source_size > SIZE_MAX - suffix_size)
		return false;
	source_size += suffix_size;
	if (source_size == SIZE_MAX)
		return false;

	/* Allocates and populates the wrapped one-liner source buffer. */
	program_input.storage = malloc(source_size + 1);
	if (program_input.storage == NULL) {
		wide_printf(N_TR("Out of memory.\n"));
		return false;
	}
	memcpy(program_input.storage, prefix, prefix_size);
	memcpy(program_input.storage + prefix_size, command, command_size);
	memcpy(program_input.storage + prefix_size + command_size, suffix, suffix_size + 1);
	program_input.storage_size = source_size;
	program_input.payload = program_input.storage;
	program_input.payload_size = source_size;
	program_input.file_name = "oneliner";
	program_input.bytecode_kind = BYTECODE_FILE_UNKNOWN;
	program_input.kind = CLI_PROGRAM_SOURCE;

	/* Succeeded: program_input holds the wrapped one-liner source. */
	return true;
}

/* Classify one file payload by exact shebang and content magic. */
static bool
classify_program_input(
	void)
{
	size_t shebang_size;
	uint32_t registration_size;
	int match;
	const void *nul_pos;
	bool ok;

	/* Strips the optional Noct application shebang prefix if present. */
	program_input.payload = program_input.storage;
	program_input.payload_size = program_input.storage_size;
	shebang_size = strlen(NOCT_APP_SHEBANG);
	if (program_input.payload_size >= shebang_size) {
		match = memcmp(program_input.payload, NOCT_APP_SHEBANG, shebang_size);
		if (match == 0) {
			program_input.payload += shebang_size;
			program_input.payload_size -= shebang_size;
			program_input.has_shebang = true;
		}
	}

	/* Detects bytecode or application container magic headers. */
	program_input.bytecode_kind = bytecode_file_detect(program_input.payload, program_input.payload_size);
	if (program_input.bytecode_kind == BYTECODE_FILE_MODULE_UNKNOWN) {
		wide_printf(N_TR("Unsupported or malformed bytecode version.\n"));
		return false;
	}
	if (program_input.bytecode_kind == BYTECODE_FILE_APP_UNKNOWN) {
		wide_printf(N_TR("Unsupported or malformed application version.\n"));
		return false;
	}

	/* Treats non-bytecode payloads as Noct source after rejecting NUL bytes. */
	if (program_input.bytecode_kind == BYTECODE_FILE_UNKNOWN) {
		nul_pos = memchr(program_input.payload, '\0', program_input.payload_size);
		if (nul_pos != NULL) {
			wide_printf(N_TR("NUL byte in source program.\n"));
			return false;
		}
		program_input.kind = CLI_PROGRAM_SOURCE;

		/* Succeeded: classified payload as Noct source text. */
		return true;
	}

	/* Verifies that the bytecode payload fits within VM registration limits. */
	ok = bytecode_file_check_registration_size(program_input.payload_size, &registration_size);
	if (!ok) {
		wide_printf(N_TR("Bytecode program is too large.\n"));
		return false;
	}
	program_input.kind = CLI_PROGRAM_BYTECODE;

	/* Succeeded: classified payload as Noct bytecode. */
	return true;
}

/* Release the current owned program descriptor exactly once. */
static void
cleanup_program_input(
	void)
{
	free(program_input.storage);
	memset(&program_input, 0, sizeof(program_input));
}

/* Register the already classified source, bytecode, or application payload. */
static bool
load_program(
	void)
{
	bool ok;

	/* Registers all modules in the resolved dependency graph. */
	ok = cli_module_register_graph(env);
	if (!ok)
		return false;

	/* Succeeded: all program modules are registered in the VM. */
	return true;
}

/* Build the Noct string array of command-line arguments for main(). */
static bool
load_args(
	int argc,
	char *argv[])
{
	NoctValue val;
	int i;
	size_t index;
	bool ok;

	/* Creates an empty array for the script arguments. */
	ok = noct_make_empty_array(env, &arg);
	if (!ok)
		return false;

	/* Preserves the CRT narrow argv byte contract on every platform. */
	index = 0;
	for (i = file_arg + 1; i < argc; i++) {
		ok = noct_set_array_elem_make_string(env, &arg, index, &val, argv[i]);
		if (!ok)
			return false;
		index++;
	}

	/* Succeeded: populated the argument array for main(). */
	return true;
}

/* Verify that the entry function exists and accepts zero or one parameter. */
static bool
check_params(
	const char *entry_name)
{
	NoctValue main_val;
	NoctFunc *main_func;
	bool ok;

	/* Looks up the entry function global in the VM environment. */
	ok = noct_get_global(env, entry_name, &main_val);
	if (!ok) {
		wide_printf(N_TR("%s() is not defined\n"), entry_name);
		return false;
	}

	/* Extracts the function handle and checks its parameter count. */
	ok = noct_get_func(env, &main_val, &main_func);
	if (!ok)
		return false;

	ok = noct_get_func_param_count(env, main_func, &param_count);
	if (!ok)
		return false;
	if (param_count > 1) {
		wide_printf(N_TR("%s() must have zero or one parameter\n"), entry_name);
		return false;
	}

	/* Succeeded: the entry function signature is valid. */
	return true;
}
