#include "../unit/test_harness.h"
#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/diagnostic.h"
#include "cguard/frontend.h"
#include "cguard/ir.h"
#include "cguard/memory_safety.h"
#include "cguard/ownership.h"
#include "cguard/project.h"
#include "cguard/summaries.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Quality-measurement harness: the aggregate false-positive and
 * false-negative measurement over the regression fixture corpus, run under
 * the production pipeline (the summaries-linked memory-safety scan the
 * incremental driver ships).
 *
 * The clean-side fixtures are the false-positive corpus: valid programs
 * whose designated scanners require zero findings — the production scan
 * must also report nothing on them (a finding here is a false positive).
 * The buggy-side fixtures are the false-negative corpus: the expected
 * counts pin what the production scan must detect per fixture (the
 * per-suite regression tests pin finding identity; this harness pins the
 * aggregate counts and prints the measured rates). Fixtures whose defect
 * classes belong to other scanners (borrow policy, contracts, lifetimes)
 * carry expected count 0 here — their suites measure those classes.
 *
 * The recorded rates live in tests/regression/QUALITY.md with methodology
 * and provenance.
 */

#define REGRESSION_CFG_CAPACITY 32

typedef struct quality_fixture {
    const char *name;
    size_t expected_findings;
    bool clean_side;
} quality_fixture_t;

static const quality_fixture_t corpus[] = {
    {"ms_clean.c", 0, true},        {"borrows_clean.c", 0, true},    {"contracts_clean.c", 0, true},
    {"escapes_clean.c", 0, true},   {"escapes_thread.c", 0, true},   {"ip_clean.c", 0, true},
    {"lifetimes_clean.c", 0, true}, {"compat_clean.c", 0, true},     {"ms_buggy.c", 9, false},
    {"borrows_buggy.c", 0, false},  {"contracts_buggy.c", 0, false}, {"escapes_buggy.c", 1, false},
    {"ip_buggy.c", 5, false},       {"lifetimes_buggy.c", 0, false}, {"compat_buggy.c", 4, false},
};

#define CORPUS_COUNT (sizeof(corpus) / sizeof(corpus[0]))

typedef struct quality_run {
    cg_frontend_unit_t unit;
    cg_ir_module_t *module;
    cg_cfg_t *cfgs[REGRESSION_CFG_CAPACITY];
    size_t cfg_count;
    cg_pt_flow_solution_t *points_to;
    cg_resource_solution_t *resources;
    cg_own_solution_t *ownership;
    cg_sum_solution_t *summaries;
    cg_diag_report_t *report;
} quality_run_t;

static const cg_cfg_t *const *run_cfg_view(const quality_run_t *run) {
    return (const cg_cfg_t *const *)run->cfgs;
}

static void run_free(quality_run_t *run) {
    cg_diag_report_free(run->report);
    run->report = NULL;
    cg_sum_solution_free(run->summaries);
    run->summaries = NULL;
    cg_own_solution_free(run->ownership);
    run->ownership = NULL;
    cg_resource_solution_free(run->resources);
    run->resources = NULL;
    cg_pt_flow_solution_free(run->points_to);
    run->points_to = NULL;
    for (size_t idx = 0; idx < run->cfg_count; idx++) {
        cg_cfg_free(run->cfgs[idx]);
        run->cfgs[idx] = NULL;
    }
    run->cfg_count = 0;
    cg_ir_module_free(run->module);
    run->module = NULL;
    cg_frontend_unit_free(&run->unit);
}

/* Runs the production pipeline over `fixture_name`; false on any failure
 * (the partial run is freed). Buggy fixtures carry intentional compiler
 * warnings, so frontend warnings never fail the run (errors do). */
static bool run_pipeline(quality_run_t *run, const char *fixture_name) {
    memset(run, 0, sizeof(*run));
    cg_frontend_unit_init(&run->unit);

    char fixture_path[512];
    (void)snprintf(fixture_path, sizeof(fixture_path), "%s/%s", CGUARD_TEST_FIXTURES_DIR,
                   fixture_name);
    const char *args[] = {"cc", "-std=c17", "-c", fixture_name};
    cg_translation_unit_t trans_unit = {
        .file = fixture_path,
        .directory = NULL,
        .arguments = (char **)args,
        .argument_count = sizeof(args) / sizeof(args[0]),
    };
    char err_buf[256] = {0};
    if (!cg_frontend_parse_unit(&trans_unit, &run->unit, err_buf, sizeof(err_buf)) ||
        run->unit.has_errors) {
        (void)fprintf(stderr, "parse failed for %s\n", fixture_name);
        run_free(run);
        return false;
    }

    run->module = cg_ir_module_new();
    if (run->module == NULL ||
        !cg_frontend_lower_unit(&run->unit, run->module, err_buf, sizeof(err_buf))) {
        run_free(run);
        return false;
    }

    size_t function_count = cg_ir_module_function_count(run->module);
    if (function_count > REGRESSION_CFG_CAPACITY) {
        run_free(run);
        return false;
    }
    for (size_t idx = 0; idx < function_count; idx++) {
        cg_ir_function_t *function = cg_ir_module_function_at(run->module, idx);
        cg_cfg_t *cfg = function != NULL ? cg_cfg_build(function) : NULL;
        if (cfg == NULL) {
            run_free(run);
            return false;
        }
        run->cfgs[run->cfg_count++] = cfg;
    }

    run->points_to = cg_pt_solve_flow(run->module, run_cfg_view(run), run->cfg_count, NULL);
    if (run->points_to == NULL) {
        run_free(run);
        return false;
    }
    run->resources = cg_resource_solve(run->points_to, NULL);
    if (run->resources == NULL) {
        run_free(run);
        return false;
    }
    run->ownership = cg_own_solve(run->resources);
    if (run->ownership == NULL) {
        run_free(run);
        return false;
    }
    run->summaries =
        cg_sum_solve(run->module, run_cfg_view(run), run->cfg_count, run->resources, NULL);
    if (run->summaries == NULL) {
        run_free(run);
        return false;
    }
    run->report = cg_memory_safety_scan_with_summaries(run->ownership, run->summaries);
    if (run->report == NULL) {
        run_free(run);
        return false;
    }
    return true;
}

/* The false-positive measurement: every clean-side fixture must produce no
 * findings under the production scan. */
static int test_clean_corpus(cg_test_runner_t *runner) {
    size_t clean_count = 0;
    size_t false_positives = 0;
    for (size_t idx = 0; idx < CORPUS_COUNT; idx++) {
        if (!corpus[idx].clean_side) {
            continue;
        }
        quality_run_t run;
        if (!run_pipeline(&run, corpus[idx].name)) {
            return 1;
        }
        size_t count = run.report->finding_count;
        (void)printf("quality: clean %s: %zu finding(s)\n", corpus[idx].name, count);
        false_positives += count;
        clean_count++;
        run_free(&run);
    }
    (void)printf("quality: clean corpus: %zu fixture(s), %zu finding(s)\n", clean_count,
                 false_positives);
    CG_TEST_ASSERT_EQ_INT(runner, 0, false_positives);
    return 0;
}

/* The false-negative measurement: every buggy-side fixture must produce
 * exactly its expected number of findings (the per-suite tests pin
 * identity; this pins the aggregate counts). */
static int test_buggy_corpus(cg_test_runner_t *runner) {
    size_t buggy_count = 0;
    size_t expected_total = 0;
    size_t missed_total = 0;
    bool status = true;
    for (size_t idx = 0; idx < CORPUS_COUNT; idx++) {
        if (corpus[idx].clean_side) {
            continue;
        }
        quality_run_t run;
        if (!run_pipeline(&run, corpus[idx].name)) {
            return 1;
        }
        size_t count = run.report->finding_count;
        size_t expected = corpus[idx].expected_findings;
        size_t missed = count > expected ? 0 : expected - count;
        size_t extra = count > expected ? count - expected : 0;
        (void)printf("quality: buggy %s: %zu finding(s), %zu expected%s%s\n", corpus[idx].name,
                     count, expected, missed > 0 ? " MISSED" : "", extra > 0 ? " EXTRA" : "");
        if (count != expected) {
            status = false;
        }
        missed_total += missed;
        expected_total += expected;
        buggy_count++;
        run_free(&run);
    }
    (void)printf("quality: buggy corpus: %zu fixture(s), %zu/%zu expected finding(s) detected, "
                 "%zu missed\n",
                 buggy_count, expected_total - missed_total, expected_total, missed_total);
    CG_TEST_ASSERT_EQ_INT(runner, 1, status ? 1 : 0);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};

    CG_TEST_RUN(&runner, test_clean_corpus);
    CG_TEST_RUN(&runner, test_buggy_corpus);

    (void)printf("regression_quality: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}