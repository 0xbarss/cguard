#include "cguard/cli.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cguard/cguard.h"
#include "cguard/diagnostic.h"
#include "cguard/incremental.h"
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

/* Maps a --format value to its format token; false for an unknown value. */
static bool cg_parse_format_value(const char *value, cg_cli_format_t *out_format) {
    if (strcmp(value, "text") == 0) {
        *out_format = CGUARD_CLI_FORMAT_TEXT;
        return true;
    }
    if (strcmp(value, "json") == 0) {
        *out_format = CGUARD_CLI_FORMAT_JSON;
        return true;
    }
    return false;
}

// NOLINTBEGIN(readability-function-cognitive-complexity)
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
        if (strcmp(arg, "--format") == 0) {
            if (i + 1 >= argc || argv[i + 1] == NULL || argv[i + 1][0] == '\0') {
                out_opts->error_message = "missing argument for --format";
                return CGUARD_EXIT_USAGE;
            }
            if (!cg_parse_format_value(argv[++i], &out_opts->format)) {
                out_opts->error_message = "unknown format (expected text or json)";
                return CGUARD_EXIT_USAGE;
            }
            continue;
        }
        if (strncmp(arg, "--format=", 9) == 0) {
            const char *val = arg + 9;
            if (val[0] == '\0') {
                out_opts->error_message = "missing argument for --format";
                return CGUARD_EXIT_USAGE;
            }
            if (!cg_parse_format_value(val, &out_opts->format)) {
                out_opts->error_message = "unknown format (expected text or json)";
                return CGUARD_EXIT_USAGE;
            }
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
// NOLINTEND(readability-function-cognitive-complexity)

static cg_exit_code_t cg_cli_parse_explain(int argc, const char *const *argv, int start_index,
                                           cg_cli_options_t *out_opts) {
    for (int i = start_index; i < argc; i++) {
        const char *arg = argv[i];
        if (arg == NULL) {
            out_opts->error_message = "null argument";
            return CGUARD_EXIT_USAGE;
        }
        if (cg_is_help_flag(arg)) {
            out_opts->action = CGUARD_CLI_ACTION_HELP;
            out_opts->explain_id = NULL;
            return CGUARD_EXIT_OK;
        }
        if (cg_is_option(arg)) {
            out_opts->error_message = "unknown option";
            return CGUARD_EXIT_USAGE;
        }
        if (out_opts->explain_id != NULL) {
            out_opts->error_message = "unexpected argument after finding identifier";
            return CGUARD_EXIT_USAGE;
        }
        out_opts->explain_id = arg;
    }

    if (out_opts->explain_id == NULL) {
        out_opts->error_message = "missing finding identifier";
        return CGUARD_EXIT_USAGE;
    }

    out_opts->action = CGUARD_CLI_ACTION_EXPLAIN;
    return CGUARD_EXIT_OK;
}

cg_exit_code_t cg_cli_parse(int argc, const char *const *argv, cg_cli_options_t *out_opts) {
    if (out_opts == NULL) {
        return CGUARD_EXIT_ERROR;
    }

    out_opts->action = CGUARD_CLI_ACTION_NONE;
    out_opts->target_path = NULL;
    out_opts->compile_commands_path = NULL;
    out_opts->format = CGUARD_CLI_FORMAT_TEXT;
    out_opts->explain_id = NULL;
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

    if (strcmp(first, "explain") == 0) {
        return cg_cli_parse_explain(argc, argv, 2, out_opts);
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
                  "  %s explain <finding-id>\n"
                  "  %s --help | -h\n"
                  "  %s --version | -V\n"
                  "\n"
                  "Options:\n"
                  "  --compile-commands <path>  Path to compile_commands.json or its directory\n"
                  "  --format <text|json>       Findings output format (default: text)\n"
                  "  -h, --help                 Show this help message and exit\n"
                  "  -V, --version              Show version information and exit\n",
                  name, name, name, name);
}

void cg_cli_print_version(FILE *stream) {
    if (stream == NULL) {
        return;
    }
    (void)fprintf(stream, "cguard %s\n", cguard_version());
}

/* Analyzes every discovered unit through `cache`. A unit that fails is
 * reported on `err` and skipped (its result keeps findings == NULL); partial
 * project failures do not stop the scan. Returns the failure count. */
static size_t cg_cli_analyze_all(const cg_project_t *project, cg_incr_unit_result_t *results,
                                 cg_incr_cache_t *cache, FILE *err) {
    size_t failed = 0;
    for (size_t i = 0; i < project->unit_count; i++) {
        char err_buf[256];
        if (!cg_incr_analyze_unit(&project->units[i], NULL, NULL, cache, &results[i], err_buf,
                                  sizeof(err_buf))) {
            if (err != NULL) {
                (void)fprintf(err, "cguard: %s: %s\n", project->units[i].file, err_buf);
            }
            failed++;
        }
    }
    return failed;
}

/* Collects the analyzed results' findings into records. The records borrow
 * the cache-owned identity strings, so the cache must outlive them. Returns
 * false on allocation failure. */
static bool cg_cli_collect_records(const cg_project_t *project,
                                   const cg_incr_unit_result_t *results, size_t unit_count,
                                   cg_diag_record_t **out_records, size_t *out_count) {
    size_t total = 0;
    for (size_t i = 0; i < unit_count; i++) {
        if (results[i].findings != NULL) {
            total += results[i].findings->count;
        }
    }
    cg_diag_record_t *records = (cg_diag_record_t *)calloc(total > 0 ? total : 1, sizeof(*records));
    if (records == NULL) {
        return false;
    }
    size_t pos = 0;
    for (size_t i = 0; i < unit_count; i++) {
        const cg_incr_findings_t *findings = results[i].findings;
        if (findings == NULL || findings->items == NULL) {
            continue;
        }
        for (size_t j = 0; j < findings->count; j++) {
            const cg_incr_finding_t *finding = &findings->items[j];
            records[pos].file = project->units[i].file;
            records[pos].kind = finding->kind;
            records[pos].severity = finding->severity;
            records[pos].confidence = finding->confidence;
            records[pos].category = finding->category;
            records[pos].function = finding->function;
            records[pos].line = finding->line;
            records[pos].expression = finding->expression;
            pos++;
        }
    }
    *out_records = records;
    *out_count = total;
    return true;
}

/* Renders the collected records in the requested format and writes them to
 * `out`. Returns false on allocation or rendering failure (message in
 * `err_buf`). */
static bool cg_cli_render_records(const cg_diag_record_t *records, size_t count,
                                  cg_cli_format_t format, FILE *out, char *err_buf,
                                  size_t err_buf_size) {
    char *rendered = format == CGUARD_CLI_FORMAT_JSON
                         ? cg_diag_render_json(records, count, err_buf, err_buf_size)
                         : cg_diag_render_text(records, count, err_buf, err_buf_size);
    if (rendered == NULL) {
        return false;
    }
    if (out != NULL) {
        (void)fputs(rendered, out);
    }
    free(rendered);
    return true;
}

/* One scan: discovery, per-unit analysis through a fresh incremental cache,
 * and findings rendering. Units that fail are reported and skipped; the scan
 * exits with an error when any unit failed (the analysis was incomplete). */
static cg_exit_code_t cg_cli_run_scan(const cg_cli_options_t *opts, FILE *out, FILE *err) {
    cg_project_t project;
    char discover_err[256];
    if (!cg_project_discover(opts->target_path, opts->compile_commands_path, &project, discover_err,
                             sizeof(discover_err))) {
        if (err != NULL) {
            (void)fprintf(err, "cguard: %s\n", discover_err);
        }
        return CGUARD_EXIT_ERROR;
    }

    cg_incr_cache_t cache;
    cg_incr_cache_init(&cache);
    cg_incr_unit_result_t *results = (cg_incr_unit_result_t *)calloc(
        project.unit_count > 0 ? project.unit_count : 1, sizeof(*results));
    cg_diag_record_t *records = NULL;
    size_t record_count = 0;
    cg_exit_code_t status = CGUARD_EXIT_OK;
    if (results == NULL) {
        if (err != NULL) {
            (void)fprintf(err, "cguard: allocation failed\n");
        }
        status = CGUARD_EXIT_ERROR;
    } else {
        size_t failed = cg_cli_analyze_all(&project, results, &cache, err);
        if (!cg_cli_collect_records(&project, results, project.unit_count, &records,
                                    &record_count)) {
            if (err != NULL) {
                (void)fprintf(err, "cguard: allocation failed\n");
            }
            status = CGUARD_EXIT_ERROR;
        } else if (!cg_cli_render_records(records, record_count, opts->format, out, discover_err,
                                          sizeof(discover_err))) {
            if (err != NULL) {
                (void)fprintf(err, "cguard: %s\n", discover_err);
            }
            status = CGUARD_EXIT_ERROR;
        } else if (failed > 0) {
            status = CGUARD_EXIT_ERROR;
        }
        free(records);
        free(results);
    }
    cg_incr_cache_free(&cache);
    cg_project_free(&project);
    return status;
}

/* The explain subcommand: the knowledge-base entry of a finding identifier.
 * An unknown identifier is a usage error listing the known ones. */
static cg_exit_code_t cg_cli_run_explain(const cg_cli_options_t *opts, FILE *out, FILE *err) {
    cg_diag_id_info_t info;
    if (!cg_diag_id_info_lookup(opts->explain_id, &info)) {
        if (err != NULL) {
            (void)fprintf(err, "cguard: unknown finding identifier '%s'\n",
                          opts->explain_id != NULL ? opts->explain_id : "");
            (void)fprintf(err, "known identifiers:\n");
            for (size_t i = 0; i < cg_diag_id_info_count(); i++) {
                cg_diag_id_info_t entry;
                if (cg_diag_id_info_at(i, &entry)) {
                    (void)fprintf(err, "  %s\n", entry.id);
                }
            }
        }
        return CGUARD_EXIT_USAGE;
    }
    if (out != NULL) {
        (void)fprintf(out, "%s\n\n%s\n\nSuggested correction:\n    %s\n", info.id, info.description,
                      info.correction);
    }
    return CGUARD_EXIT_OK;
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
    case CGUARD_CLI_ACTION_SCAN:
        return cg_cli_run_scan(&opts, out, err);
    case CGUARD_CLI_ACTION_EXPLAIN:
        return cg_cli_run_explain(&opts, out, err);
    case CGUARD_CLI_ACTION_NONE:
    default:
        return CGUARD_EXIT_ERROR;
    }
}