#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "cguard/project.h"
#include "test_harness.h"

#ifndef CGUARD_TEST_FIXTURES_DIR
#define CGUARD_TEST_FIXTURES_DIR "tests/fixtures"
#endif

static int cg_expect_discover_error(cg_test_runner_t *runner, const char *target_path,
                                    const char *cc_path, const char *expected_err) {
    cg_project_t project;
    char err_buf[256];
    CG_TEST_ASSERT(runner,
                   !cg_project_discover(target_path, cc_path, &project, err_buf, sizeof(err_buf)));
    CG_TEST_ASSERT_STR_CONTAINS(runner, err_buf, expected_err);
    return 0;
}

static int test_project_discover_directory(cg_test_runner_t *runner) {
    cg_project_t project;
    char err_buf[256];
    const char *dir_path = CGUARD_TEST_FIXTURES_DIR "/project_dir";

    CG_TEST_ASSERT(runner, cg_project_discover(dir_path, NULL, &project, err_buf, sizeof(err_buf)));
    CG_TEST_ASSERT_EQ_INT(runner, 2, (int)project.unit_count);
    CG_TEST_ASSERT(runner, project.compile_commands_path == NULL);
    CG_TEST_ASSERT_STR_CONTAINS(runner, project.units[0].file, "project_dir/b.c");
    CG_TEST_ASSERT_STR_CONTAINS(runner, project.units[1].file, "project_dir/sub/a.c");

    cg_project_free(&project);
    return 0;
}

static int test_project_discover_cc_auto(cg_test_runner_t *runner) {
    cg_project_t project;
    char err_buf[256];
    const char *dir_path = CGUARD_TEST_FIXTURES_DIR "/project_cc";

    CG_TEST_ASSERT(runner, cg_project_discover(dir_path, NULL, &project, err_buf, sizeof(err_buf)));
    CG_TEST_ASSERT(runner, project.compile_commands_path != NULL);
    CG_TEST_ASSERT_EQ_INT(runner, 2, (int)project.unit_count);
    CG_TEST_ASSERT_EQ_INT(runner, 0, strcmp(project.units[0].file, "/abs/a.c"));
    CG_TEST_ASSERT_EQ_INT(runner, 0, strcmp(project.units[1].file, "/tmp/proj/src/z.c"));

    cg_project_free(&project);
    return 0;
}

static int test_project_discover_cc_args(cg_test_runner_t *runner) {
    cg_project_t project;
    char err_buf[256];
    const char *dir_path = CGUARD_TEST_FIXTURES_DIR "/project_cc";

    CG_TEST_ASSERT(runner, cg_project_discover(dir_path, NULL, &project, err_buf, sizeof(err_buf)));
    CG_TEST_ASSERT_EQ_INT(runner, 5, (int)project.units[0].argument_count);
    CG_TEST_ASSERT_EQ_INT(runner, 0, strcmp(project.units[0].arguments[1], "-DSTR=hello world"));
    CG_TEST_ASSERT_EQ_INT(runner, 5, (int)project.units[1].argument_count);
    CG_TEST_ASSERT_EQ_INT(runner, 0, strcmp(project.units[1].arguments[0], "clang"));

    cg_project_free(&project);
    return 0;
}

static int test_project_discover_explicit_compile_commands(cg_test_runner_t *runner) {
    cg_project_t project;
    char err_buf[256];
    const char *dir_path = CGUARD_TEST_FIXTURES_DIR "/project_dir";
    const char *cc_path = CGUARD_TEST_FIXTURES_DIR "/project_cc/compile_commands.json";

    CG_TEST_ASSERT(runner,
                   cg_project_discover(dir_path, cc_path, &project, err_buf, sizeof(err_buf)));
    CG_TEST_ASSERT_EQ_INT(runner, 2, (int)project.unit_count);
    CG_TEST_ASSERT_EQ_INT(runner, 0, strcmp(project.compile_commands_path, cc_path));

    cg_project_free(&project);
    return 0;
}

static int test_project_error_cases(cg_test_runner_t *runner) {
    if (cg_expect_discover_error(runner, CGUARD_TEST_FIXTURES_DIR "/does_not_exist", NULL,
                                 "does not exist") != 0) {
        return 1;
    }
    if (cg_expect_discover_error(runner, CGUARD_TEST_FIXTURES_DIR "/project_dir",
                                 CGUARD_TEST_FIXTURES_DIR "/bad_cc/missing.json",
                                 "failed to open") != 0) {
        return 1;
    }
    if (cg_expect_discover_error(runner, CGUARD_TEST_FIXTURES_DIR "/project_dir",
                                 CGUARD_TEST_FIXTURES_DIR "/bad_cc/malformed.json",
                                 "expected top-level array") != 0) {
        return 1;
    }
    if (cg_expect_discover_error(runner, CGUARD_TEST_FIXTURES_DIR "/project_dir",
                                 CGUARD_TEST_FIXTURES_DIR "/bad_cc/missing_field.json",
                                 "missing 'directory' or 'file'") != 0) {
        return 1;
    }
    return cg_expect_discover_error(runner, CGUARD_TEST_FIXTURES_DIR "/project_dir",
                                    CGUARD_TEST_FIXTURES_DIR "/bad_cc/unterminated.json",
                                    "invalid compile_commands.json");
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};

    CG_TEST_RUN(&runner, test_project_discover_directory);
    CG_TEST_RUN(&runner, test_project_discover_cc_auto);
    CG_TEST_RUN(&runner, test_project_discover_cc_args);
    CG_TEST_RUN(&runner, test_project_discover_explicit_compile_commands);
    CG_TEST_RUN(&runner, test_project_error_cases);

    (void)printf("test_project: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}
