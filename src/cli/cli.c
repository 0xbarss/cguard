#include "cguard/cli.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "cguard/cguard.h"
#include "cguard/project.h"

const char *cguard_version(void) {
    return CGUARD_VERSION;
}

static bool cg_is_help_flag(const char *arg) {
    return strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0;
}

static bool cg_is_version_flag(const char *arg) {
    return strcmp(arg, "-V") == 0 || strcmp(arg, "--version") == 0;
}

static bool cg_is_option(const char *arg) {
    return arg[0] == '-' && arg[1] != '\0';
}

static cg_exit_code_t cg_cli_parse_scan(int argc, const char *const *argv, int start_index,
                                        cg_cli_options_t *out_opts) {
    for (int i = start_index; i < argc; i++) {
        const char *arg = argv[i];
        if (arg == NULL) {
            out_opts->error_message = "null argument";
            return CGUARD_EXIT_USAGE;
        }
        if (cg_is_help_flag(arg)) {
            out_opts->action = CGUARD_CLI_ACTION_HELP;
            out_opts->target_path = NULL;
            out_opts->compile_commands_path = NULL;
            return CGUARD_EXIT_OK;
        }
        if (strcmp(arg, "--compile-commands") == 0) {
            if (i + 1 >= argc || argv[i + 1] == NULL || argv[i + 1][0] == '\0') {
                out_opts->error_message = "missing argument for --compile-commands";
                return CGUARD_EXIT_USAGE;
            }
            out_opts->compile_commands_path = argv[++i];
            continue;
        }
        if (strncmp(arg, "--compile-commands=", 19) == 0) {
            const char *val = arg + 19;
            if (val[0] == '\0') {
                out_opts->error_message = "missing argument for --compile-commands";
                return CGUARD_EXIT_USAGE;
            }
            out_opts->compile_commands_path = val;
            continue;
        }
        if (cg_is_option(arg)) {
            out_opts->error_message = "unknown option";
            return CGUARD_EXIT_USAGE;
        }
        if (out_opts->target_path != NULL) {
            out_opts->error_message = "unexpected extra argument";
            return CGUARD_EXIT_USAGE;
        }
        out_opts->target_path = arg;
    }

    if (out_opts->target_path == NULL) {
        out_opts->error_message = "missing target path";
        return CGUARD_EXIT_USAGE;
    }

    out_opts->action = CGUARD_CLI_ACTION_SCAN;
    return CGUARD_EXIT_OK;
}

cg_exit_code_t cg_cli_parse(int argc, const char *const *argv, cg_cli_options_t *out_opts) {
    if (out_opts == NULL) {
        return CGUARD_EXIT_ERROR;
    }

    out_opts->action = CGUARD_CLI_ACTION_NONE;
    out_opts->target_path = NULL;
    out_opts->compile_commands_path = NULL;
    out_opts->error_message = NULL;

    if (argc <= 1 || argv == NULL) {
        out_opts->error_message = "missing command or target path";
        return CGUARD_EXIT_USAGE;
    }

    const char *first = argv[1];
    if (first == NULL || first[0] == '\0') {
        out_opts->error_message = "empty argument";
        return CGUARD_EXIT_USAGE;
    }

    if (cg_is_help_flag(first)) {
        out_opts->action = CGUARD_CLI_ACTION_HELP;
        return CGUARD_EXIT_OK;
    }

    if (cg_is_version_flag(first)) {
        if (argc > 2) {
            out_opts->error_message = "unexpected argument after --version";
            return CGUARD_EXIT_USAGE;
        }
        out_opts->action = CGUARD_CLI_ACTION_VERSION;
        return CGUARD_EXIT_OK;
    }

    if (strcmp(first, "scan") == 0) {
        return cg_cli_parse_scan(argc, argv, 2, out_opts);
    }

    if (cg_is_option(first)) {
        out_opts->error_message = "unknown option";
        return CGUARD_EXIT_USAGE;
    }

    return cg_cli_parse_scan(argc, argv, 1, out_opts);
}

void cg_cli_print_help(FILE *stream, const char *program_name) {
    if (stream == NULL) {
        return;
    }
    const char *name = (program_name != NULL && program_name[0] != '\0') ? program_name : "cguard";
    (void)fprintf(stream,
                  "Usage:\n"
                  "  %s [scan] [options] <path>\n"
                  "  %s --help | -h\n"
                  "  %s --version | -V\n"
                  "\n"
                  "Options:\n"
                  "  --compile-commands <path>  Path to compile_commands.json or its directory\n"
                  "  -h, --help                 Show this help message and exit\n"
                  "  -V, --version              Show version information and exit\n",
                  name, name, name);
}

void cg_cli_print_version(FILE *stream) {
    if (stream == NULL) {
        return;
    }
    (void)fprintf(stream, "cguard %s\n", cguard_version());
}

cg_exit_code_t cg_cli_run(int argc, const char *const *argv, FILE *out, FILE *err) {
    cg_cli_options_t opts;
    cg_exit_code_t status = cg_cli_parse(argc, argv, &opts);
    const char *program_name = (argc > 0 && argv != NULL) ? argv[0] : "cguard";

    if (status != CGUARD_EXIT_OK) {
        if (err != NULL && opts.error_message != NULL) {
            (void)fprintf(err, "cguard: %s\n", opts.error_message);
        }
        if (status == CGUARD_EXIT_USAGE) {
            cg_cli_print_help(err, program_name);
        }
        return status;
    }

    switch (opts.action) {
    case CGUARD_CLI_ACTION_HELP:
        cg_cli_print_help(out, program_name);
        return CGUARD_EXIT_OK;
    case CGUARD_CLI_ACTION_VERSION:
        cg_cli_print_version(out);
        return CGUARD_EXIT_OK;
    case CGUARD_CLI_ACTION_SCAN: {
        cg_project_t project;
        char discover_err[256];
        if (!cg_project_discover(opts.target_path, opts.compile_commands_path, &project,
                                 discover_err, sizeof(discover_err))) {
            if (err != NULL) {
                (void)fprintf(err, "cguard: %s\n", discover_err);
            }
            return CGUARD_EXIT_ERROR;
        }
        if (out != NULL) {
            (void)fprintf(out, "cguard: target '%s' (%zu translation unit(s))\n", opts.target_path,
                          project.unit_count);
        }
        cg_project_free(&project);
        return CGUARD_EXIT_OK;
    }
    case CGUARD_CLI_ACTION_NONE:
    default:
        return CGUARD_EXIT_ERROR;
    }
}
