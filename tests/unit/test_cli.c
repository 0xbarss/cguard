#include <stddef.h>
#include <stdio.h>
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

static int test_cli_bare_target(cg_test_runner_t *runner) {
    cg_cli_options_t opts;
    const char *argv_bare[] = {"cguard", "."};
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_EXIT_OK, cg_cli_parse(2, argv_bare, &opts));
    CG_TEST_ASSERT_EQ_INT(runner, CGUARD_CLI_ACTION_SCAN, opts.action);
    CG_TEST_ASSERT(runner, opts.target_path != NULL);
    CG_TEST_ASSERT_EQ_INT(runner, 0, strcmp(opts.target_path, "."));

    char out_buf[256];
    char err_buf[256];
    if (cg_run_and_capture(runner, 2, argv_bare, CGUARD_EXIT_OK, out_buf, sizeof(out_buf), err_buf,
                           sizeof(err_buf)) != 0) {
        return 1;
    }
    CG_TEST_ASSERT_STR_CONTAINS(runner, out_buf, "cguard: target '.'");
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

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};
    CG_TEST_RUN(&runner, test_cli_help_flag);
    CG_TEST_RUN(&runner, test_cli_version_flag);
    CG_TEST_RUN(&runner, test_cli_scan_subcommand);
    CG_TEST_RUN(&runner, test_cli_bare_target);
    CG_TEST_RUN(&runner, test_cli_compile_commands_flag);
    CG_TEST_RUN(&runner, test_cli_invalid_inputs);

    (void)fprintf(stdout, "unit_cli: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}
