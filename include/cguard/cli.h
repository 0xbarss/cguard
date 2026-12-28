#ifndef CGUARD_CLI_H
#define CGUARD_CLI_H

#include <stdio.h>

#include "cguard/cguard.h"

typedef enum cg_cli_action {
    CGUARD_CLI_ACTION_NONE = 0,
    CGUARD_CLI_ACTION_HELP,
    CGUARD_CLI_ACTION_VERSION,
    CGUARD_CLI_ACTION_SCAN,
} cg_cli_action_t;

typedef struct cg_cli_options {
    cg_cli_action_t action;
    const char *target_path;
    const char *compile_commands_path;
    const char *error_message;
} cg_cli_options_t;

cg_exit_code_t cg_cli_parse(int argc, const char *const *argv, cg_cli_options_t *out_opts);
void cg_cli_print_help(FILE *stream, const char *program_name);
void cg_cli_print_version(FILE *stream);
cg_exit_code_t cg_cli_run(int argc, const char *const *argv, FILE *out, FILE *err);

#endif
