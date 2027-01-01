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
 * Compatibility regression suite: the full production pipeline — frontend
 * parse, IR lowering, per-function CFGs, flow-sensitive points-to, resource
 * model, ownership inference, function summaries, memory-safety scan with
 * the summaries linked — runs over the compatibility fixtures. The clean
 * fixture carries the C17/GNU idiom battery (and the replacement-idiom
 * false-positive gates) and requires zero findings; the buggy fixture pins
 * one finding per defect scenario, including the stale-alias shape of the
 * conditional-replacement idiom (the discrimination the cross-block
 * replaced-release check makes).
 */

#define REGRESSION_CFG_CAPACITY 32

typedef struct regression_run {
    cg_frontend_unit_t unit;
    cg_ir_module_t *module;
    cg_cfg_t *cfgs[REGRESSION_CFG_CAPACITY];
    size_t cfg_count;
    cg_pt_flow_solution_t *points_to;
    cg_resource_solution_t *resources;
    cg_own_solution_t *ownership;
    cg_sum_solution_t *summaries;
    cg_diag_report_t *report;
} regression_run_t;

static const cg_cfg_t *const *run_cfg_view(const regression_run_t *run) {
    return (const cg_cfg_t *const *)run->cfgs;
}

static void run_free(regression_run_t *run) {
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

/* Runs the production pipeline over `fixture_name` and scans. The buggy
 * fixture carries an intentional stack-free pattern the compiler warns
 * about, so `allow_warnings` gates the zero-diagnostics requirement: clean
 * fixtures must parse without any diagnostic, buggy fixtures only without
 * errors (warnings are printed for visibility). On failure the partial run
 * is freed and false is reported (the caller returns). */
static bool run_pipeline(regression_run_t *run, const char *fixture_name, bool allow_warnings) {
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
    if (!allow_warnings && run->unit.diagnostic_count > 0) {
        (void)fprintf(stderr, "unexpected diagnostics for %s\n", fixture_name);
        run_free(run);
        return false;
    }
    for (size_t idx = 0; idx < run->unit.diagnostic_count; idx++) {
        (void)fprintf(stderr, "fixture diagnostic[%zu]: %s\n", idx,
                      run->unit.diagnostics[idx].message);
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

/* The module function name at `index`, or NULL. */
static const char *function_name_at(const regression_run_t *run, size_t index) {
    cg_ir_function_t *function = cg_ir_module_function_at(run->module, index);
    return function != NULL ? function->name : NULL;
}

typedef struct expected_finding {
    const char *function;
    cg_diag_finding_kind_t kind;
    cg_diag_confidence_t confidence;
    unsigned int line;
} expected_finding_t;

static const expected_finding_t buggy_expected[] = {
    {"bug_invalid_free_cast", CG_DIAG_INVALID_FREE, CG_DIAG_HIGH, 20},
    {"bug_stale_after_conditional_realloc", CG_DIAG_INVALID_FREE, CG_DIAG_POTENTIAL, 35},
    {"bug_stale_after_conditional_realloc", CG_DIAG_MEMORY_LEAK, CG_DIAG_POTENTIAL, 33},
    {"bug_uaf_field", CG_DIAG_USE_AFTER_FREE, CG_DIAG_PROVEN, 46},
};

/* Matches one expected finding against the report (greedy, each report
 * finding matches at most once); false when no finding matches. */
static bool match_expected(const regression_run_t *run, const expected_finding_t *expected,
                           bool *matched) {
    for (size_t idx = 0; idx < run->report->finding_count; idx++) {
        if (matched[idx]) {
            continue;
        }
        const cg_diag_finding_t *finding = &run->report->findings[idx];
        const char *name = function_name_at(run, finding->function);
        if (finding->kind == expected->kind && finding->confidence == expected->confidence &&
            finding->location.begin.line == expected->line && name != NULL &&
            strcmp(name, expected->function) == 0) {
            matched[idx] = true;
            return true;
        }
    }
    return false;
}

/* Every expected finding appears exactly once, and no unexpected finding
 * does. */
static int test_buggy_fixture(cg_test_runner_t *runner) {
    regression_run_t run;
    if (!run_pipeline(&run, "compat_buggy.c", true)) {
        return 1;
    }
    size_t expected_count = sizeof(buggy_expected) / sizeof(buggy_expected[0]);
    bool status = run.report->finding_count == expected_count;
    bool *matched = (bool *)calloc(run.report->finding_count > 0 ? run.report->finding_count : 1,
                                   sizeof(*matched));
    if (matched == NULL) {
        run_free(&run);
        return 1;
    }
    for (size_t idx = 0; status && idx < expected_count; idx++) {
        if (!match_expected(&run, &buggy_expected[idx], matched)) {
            (void)fprintf(stderr, "missing finding: %s %s confidence %d line %u\n",
                          buggy_expected[idx].function, cg_diag_id(buggy_expected[idx].kind),
                          (int)buggy_expected[idx].confidence, buggy_expected[idx].line);
            status = false;
        }
    }
    for (size_t idx = 0; status && idx < run.report->finding_count; idx++) {
        if (!matched[idx]) {
            const cg_diag_finding_t *finding = &run.report->findings[idx];
            (void)fprintf(stderr, "unexpected finding: %s at %s line %u\n",
                          cg_diag_id(finding->kind), function_name_at(&run, finding->function),
                          finding->location.begin.line);
            status = false;
        }
    }
    free(matched);
    run_free(&run);
    CG_TEST_ASSERT_EQ_INT(runner, 1, status ? 1 : 0);
    return 0;
}

/* The compatibility false-positive gate: the C17/GNU idiom battery (and the
 * replacement-idiom gates) produce no findings. */
static int test_clean_fixture(cg_test_runner_t *runner) {
    regression_run_t run;
    if (!run_pipeline(&run, "compat_clean.c", false)) {
        return 1;
    }
    size_t count = run.report->finding_count;
    run_free(&run);
    CG_TEST_ASSERT_EQ_INT(runner, 0, count);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};

    CG_TEST_RUN(&runner, test_buggy_fixture);
    CG_TEST_RUN(&runner, test_clean_fixture);

    (void)printf("regression_compat: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}