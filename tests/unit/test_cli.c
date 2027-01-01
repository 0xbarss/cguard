#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cguard/cguard.h"
#include "cguard/cli.h"
#include "test_harness.h"

static void cg_read_stream(FILE *stream, char *buf, size_t buf_size) {
    if (buf_size == 0) {
        return;
    }
    if (fseek(stream, 0, SEEK_SET) != 0) {
        buf[0] = '\0';
        return;
    }
    size_t nread = fread(buf, 1, buf_size - 1, stream);
    buf[nread] = '\0';
}

static int cg_run_and_capture(cg_test_runner_t *runner, int argc, const char *const *argv,
                              cg_exit_code_t expected_exit, char *out_buf, size_t out_size,
                              char *err_buf, size_t err_size) {
    FILE *out = tmpfile();
    if (out == NULL) {
        CG_TEST_ASSERT(runner, out != NULL);
    }
    FILE *err = tmpfile();
    if (err == NULL) {
        (void)fclose(out);
        CG_TEST_ASSERT(runner, err != NULL);
    }

    cg_exit_code_t exit_code = cg_cli_run(argc, argv, out, err);
    cg_read_stream(out, out_buf, out_size);
    cg_read_stream(err, err_buf, err_size);
    (void)fclose(out);
    (void)fclose(err);

    CG_TEST_ASSERT_EQ_INT(runner, expected_exit, exit_code);
    return 0;
}

static int test_cli_help_flag(cg_test_runner_t *runner) {
    const char *argv[] = {"cguard", "--help"};
    cg_cli_options_t opts;
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_EXIT_OK, cg_cli_parse(2, argv, &opts));
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_CLI_ACTION_HELP, opts.action);

    char out_buf[512];
    char err_buf[128];
    if (cg_run_and_capture(runner, 2, argv, CGUARD_EXIT_OK, out_buf, sizeof(out_buf), err_buf,
                           sizeof(err_buf)) != 0) {
        return 1;
    }

    CG_TEST_ASSERT_STR_CONTAINS(runner, out_buf, "Usage:");
    CG_TEST_ASSERT_STR_CONTAINS(runner, out_buf, "--help");
    CG_TEST_ASSERT_EQ_INT(runner, 0, (int)strlen(err_buf));
    return 0;
}

static int test_cli_version_flag(cg_test_runner_t *runner) {
    const char *argv[] = {"cguard", "--version"};
    cg_cli_options_t opts;
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_EXIT_OK, cg_cli_parse(2, argv, &opts));
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_CLI_ACTION_VERSION, opts.action);

    char out_buf[128];
    char err_buf[128];
    if (cg_run_and_capture(runner, 2, argv, CGUARD_EXIT_OK, out_buf, sizeof(out_buf), err_buf,
                           sizeof(err_buf)) != 0) {
        return 1;
    }

    CG_TEST_ASSERT_STR_CONTAINS(runner, out_buf, "cguard ");
    CG_TEST_ASSERT_STR_CONTAINS(runner, out_buf, cguard_version());
    return 0;
}

static int test_cli_scan_subcommand(cg_test_runner_t *runner) {
    const char *argv_scan[] = {"cguard", "scan", "src/"};
    cg_cli_options_t opts;
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_EXIT_OK, cg_cli_parse(3, argv_scan, &opts));
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_CLI_ACTION_SCAN, opts.action);
    CG_TEST_ASSERT(runner, opts.target_path != NULL);
    CG_TEST_ASSERT_EQ_INT(runner, 0, strcmp(opts.target_path, "src/"));
    return 0;
}

/* Creates a temp dir with one fixture file (a leak and a clean function);
 * returns 0 on success. */
static int cg_make_scan_dir(char *out, size_t out_size) {
    (void)snprintf(out, out_size, "/tmp/cguard_cli_test_XXXXXX");
    if (mkdtemp(out) == NULL) {
        return -1;
    }
    char path[512];
    (void)snprintf(path, sizeof(path), "%s/scan_fixture.c", out);
    FILE *file = fopen(path, "w");
    if (file == NULL) {
        return -1;
    }
    (void)fputs("void *malloc(unsigned long size);\n"
                "void free(void *ptr);\n"
                "\n"
                "void scan_fixture_leak(void) {\n"
                "    void *p = malloc(4);\n"
                "    *(int *)p = 1;\n"
                "}\n"
                "\n"
                "void scan_fixture_clean(void) {\n"
                "    void *p = malloc(4);\n"
                "    *(int *)p = 1;\n"
                "    free(p);\n"
                "}\n",
                file);
    (void)fclose(file);
    return 0;
}

static int test_cli_bare_target(cg_test_runner_t *runner) {
    cg_cli_options_t opts;
    const char *argv_bare[] = {"cguard", "."};
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_EXIT_OK, cg_cli_parse(2, argv_bare, &opts));
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_CLI_ACTION_SCAN, opts.action);
    CG_TEST_ASSERT(runner, opts.target_path != NULL);
    CG_TEST_ASSERT_EQ_INT(runner, 0, strcmp(opts.target_path, "."));
    return 0;
}

/* The scan subcommand analyzes the discovered units and prints the findings
 * in the requested format (text summary lines + trailer; the versioned JSON
 * document). A fixture with one leak and one clean function yields exactly
 * the leak; both renders are deterministic. */
// NOLINTBEGIN(readability-function-cognitive-complexity)
static int test_cli_scan_analysis(cg_test_runner_t *runner) {
    char dir[64];
    if (cg_make_scan_dir(dir, sizeof(dir)) != 0) {
        CG_TEST_ASSERT(runner, 0);
        return 1;
    }

    const char *argv_scan[] = {"cguard", "scan", dir};
    char out_buf[2048];
    char err_buf[512];
    if (cg_run_and_capture(runner, 3, argv_scan, CGUARD_EXIT_OK, out_buf, sizeof(out_buf), err_buf,
                           sizeof(err_buf)) != 0) {
        goto cleanup;
    }
    CG_TEST_ASSERT_STR_CONTAINS(runner, out_buf, "scan_fixture.c:5: Warning: CGRD-MEMORY-LEAK");
    CG_TEST_ASSERT_STR_CONTAINS(runner, out_buf, "(in 'scan_fixture_leak')");
    CG_TEST_ASSERT_STR_CONTAINS(runner, out_buf,
                                "cguard: 1 finding (0 errors, 1 warning, 0 notes)");

    /* Determinism: an identical re-run. */
    char out_again[2048];
    if (cg_run_and_capture(runner, 3, argv_scan, CGUARD_EXIT_OK, out_again, sizeof(out_again),
                           err_buf, sizeof(err_buf)) != 0) {
        goto cleanup;
    }
    CG_TEST_ASSERT(runner, strcmp(out_buf, out_again) == 0);

    /* JSON format: the versioned document with the finding. */
    const char *argv_json[] = {"cguard", "scan", "--format", "json", dir};
    char json_buf[4096];
    if (cg_run_and_capture(runner, 5, argv_json, CGUARD_EXIT_OK, json_buf, sizeof(json_buf),
                           err_buf, sizeof(err_buf)) != 0) {
        goto cleanup;
    }
    CG_TEST_ASSERT_STR_CONTAINS(runner, json_buf, "\"schema\": \"cguard.diagnostics\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json_buf, "\"version\": 1");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json_buf, "\"id\": \"CGRD-MEMORY-LEAK\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json_buf, "\"function\": \"scan_fixture_leak\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json_buf, "\"line\": 5");

    /* The = form of the format flag renders identically. */
    const char *argv_eq[] = {"cguard", "scan", "--format=json", dir};
    char eq_buf[4096];
    if (cg_run_and_capture(runner, 4, argv_eq, CGUARD_EXIT_OK, eq_buf, sizeof(eq_buf), err_buf,
                           sizeof(err_buf)) != 0) {
        goto cleanup;
    }
    CG_TEST_ASSERT(runner, strcmp(json_buf, eq_buf) == 0);

    /* An unknown format value is a usage error. */
    const char *argv_bad[] = {"cguard", "scan", "--format", "xml", dir};
    if (cg_run_and_capture(runner, 5, argv_bad, CGUARD_EXIT_USAGE, out_buf, sizeof(out_buf),
                           err_buf, sizeof(err_buf)) != 0) {
        goto cleanup;
    }
    CG_TEST_ASSERT_STR_CONTAINS(runner, err_buf, "unknown format");

    /* A nonexistent target is a discovery error. */
    const char *argv_missing[] = {"cguard", "scan", "/tmp/cguard_cli_test_no_such_dir"};
    if (cg_run_and_capture(runner, 3, argv_missing, CGUARD_EXIT_ERROR, out_buf, sizeof(out_buf),
                           err_buf, sizeof(err_buf)) != 0) {
        goto cleanup;
    }
    return 0;

cleanup:
    CG_TEST_ASSERT(runner, 0);
    return 1;
}
// NOLINTEND(readability-function-cognitive-complexity)

/* The explain subcommand parses a single finding identifier. */
// NOLINTBEGIN(readability-function-cognitive-complexity)
static int test_cli_explain_parsing(cg_test_runner_t *runner) {
    cg_cli_options_t opts;
    const char *argv_explain[] = {"cguard", "explain", "CGRD-USE-AFTER-FREE"};
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_EXIT_OK, cg_cli_parse(3, argv_explain, &opts));
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_CLI_ACTION_EXPLAIN, opts.action);
    CG_TEST_ASSERT(runner, opts.explain_id != NULL);
    CG_TEST_ASSERT_EQ_INT(runner, 0, strcmp(opts.explain_id, "CGRD-USE-AFTER-FREE"));

    const char *argv_missing[] = {"cguard", "explain"};
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_EXIT_USAGE, cg_cli_parse(2, argv_missing, &opts));
    CG_TEST_ASSERT(runner, opts.error_message != NULL);
    CG_TEST_ASSERT_EQ_INT(runner, 0, strcmp(opts.error_message, "missing finding identifier"));

    const char *argv_extra[] = {"cguard", "explain", "CGRD-DOUBLE-FREE", "extra"};
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_EXIT_USAGE, cg_cli_parse(4, argv_extra, &opts));

    const char *argv_help[] = {"cguard", "explain", "--help"};
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_EXIT_OK, cg_cli_parse(3, argv_help, &opts));
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_CLI_ACTION_HELP, opts.action);

    /* The default format is text. */
    const char *argv_scan[] = {"cguard", "scan", "."};
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_EXIT_OK, cg_cli_parse(3, argv_scan, &opts));
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_CLI_FORMAT_TEXT, opts.format);
    return 0;
}
// NOLINTEND(readability-function-cognitive-complexity)

/* The explain subcommand prints the knowledge-base entry of a known
 * identifier; an unknown one is a usage error listing the known ones. */
static int test_cli_explain_run(cg_test_runner_t *runner) {
    const char *argv_known[] = {"cguard", "explain", "CGRD-DOUBLE-FREE"};
    char out_buf[1024];
    char err_buf[1024];
    if (cg_run_and_capture(runner, 3, argv_known, CGUARD_EXIT_OK, out_buf, sizeof(out_buf), err_buf,
                           sizeof(err_buf)) != 0) {
        return 1;
    }
    CG_TEST_ASSERT_STR_CONTAINS(runner, out_buf, "CGRD-DOUBLE-FREE");
    CG_TEST_ASSERT_STR_CONTAINS(runner, out_buf, "Suggested correction:");
    CG_TEST_ASSERT_EQ_INT(runner, 0, (int)strlen(err_buf));

    const char *argv_unknown[] = {"cguard", "explain", "CGRD-NO-SUCH"};
    if (cg_run_and_capture(runner, 3, argv_unknown, CGUARD_EXIT_USAGE, out_buf, sizeof(out_buf),
                           err_buf, sizeof(err_buf)) != 0) {
        return 1;
    }
    CG_TEST_ASSERT_STR_CONTAINS(runner, err_buf, "unknown finding identifier 'CGRD-NO-SUCH'");
    CG_TEST_ASSERT_STR_CONTAINS(runner, err_buf, "CGRD-USE-AFTER-FREE");
    CG_TEST_ASSERT_STR_CONTAINS(runner, err_buf, "CGRD-DANGLING-REFERENCE");
    return 0;
}

static int test_cli_compile_commands_flag(cg_test_runner_t *runner) {
    cg_cli_options_t opts;
    const char *argv_cc[] = {
        "cguard", "scan", "--compile-commands", "build/compile_commands.json", ".",
    };
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_EXIT_OK, cg_cli_parse(5, argv_cc, &opts));
    CG_TEST_ASSERT(runner, opts.compile_commands_path != NULL);
    CG_TEST_ASSERT_EQ_INT(runner, 0,
                          strcmp(opts.compile_commands_path, "build/compile_commands.json"));
    return 0;
}

static int test_cli_invalid_inputs(cg_test_runner_t *runner) {
    cg_cli_options_t opts;
    const char *argv_empty[] = {"cguard"};
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_EXIT_USAGE, cg_cli_parse(1, argv_empty, &opts));

    const char *argv_unknown[] = {"cguard", "--bogus-flag"};
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_EXIT_USAGE, cg_cli_parse(2, argv_unknown, &opts));

    const char *argv_scan_missing[] = {"cguard", "scan"};
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_EXIT_USAGE, cg_cli_parse(2, argv_scan_missing, &opts));

    const char *argv_cc_missing[] = {"cguard", "scan", "--compile-commands"};
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_EXIT_USAGE, cg_cli_parse(3, argv_cc_missing, &opts));

    const char *argv_extra[] = {"cguard", "a", "b"};
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_EXIT_USAGE, cg_cli_parse(3, argv_extra, &opts));

    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_EXIT_ERROR, cg_cli_parse(1, argv_empty, NULL));

    char out_buf[128];
    char err_buf[512];
    if (cg_run_and_capture(runner, 2, argv_unknown, CGUARD_EXIT_USAGE, out_buf, sizeof(out_buf),
                           err_buf, sizeof(err_buf)) != 0) {
        return 1;
    }

    CG_TEST_ASSERT_STR_CONTAINS(runner, err_buf, "unknown option");
    CG_TEST_ASSERT_STR_CONTAINS(runner, err_buf, "Usage:");
    return 0;
}

// NOLINTBEGIN(readability-function-cognitive-complexity)
int main(void) {
    cg_test_runner_t runner = {0, 0, 0};
    CG_TEST_RUN(&runner, test_cli_help_flag);
    CG_TEST_RUN(&runner, test_cli_version_flag);
    CG_TEST_RUN(&runner, test_cli_scan_subcommand);
    CG_TEST_RUN(&runner, test_cli_bare_target);
    CG_TEST_RUN(&runner, test_cli_compile_commands_flag);
    CG_TEST_RUN(&runner, test_cli_invalid_inputs);
    CG_TEST_RUN(&runner, test_cli_scan_analysis);
    CG_TEST_RUN(&runner, test_cli_explain_parsing);
    CG_TEST_RUN(&runner, test_cli_explain_run);

    (void)fprintf(stdout, "unit_cli: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}
// NOLINTEND(readability-function-cognitive-complexity)
