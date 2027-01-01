#include "../unit/test_harness.h"
#include "cguard/analysis.h"
#include "cguard/borrow.h"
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
 * Borrow regression suite: the full pipeline — frontend parse, IR lowering,
 * per-function CFGs, flow-sensitive points-to, resource model, ownership
 * inference, function summaries, borrow solve — runs over the borrow
 * fixtures.
 *
 * The buggy fixture carries three overlapping-access scenarios (two writes
 * through aliasing pointers, a read-then-write through aliasing pointers,
 * and a cross-block write pair): every function releases its resource, so
 * the memory-safety scan finds no native defect, while the borrow scan
 * finds the policy violations — pinning the separation of ownership-policy
 * findings from native memory-safety findings on identical code. The clean
 * fixture carries only policy-legal patterns (reborrow, simultaneous
 * immutable borrows, disjoint resources) and produces no findings under any
 * policy.
 *
 * Test bodies are flat, assert-dense sequences by design; the cognitive
 * complexity they carry comes from CG_TEST_ASSERT/CG_TEST_RUN expansions,
 * so the check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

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
    cg_diag_report_t *safety_report;
    cg_borrow_solution_t *borrows;
} regression_run_t;

static const cg_cfg_t *const *run_cfg_view(const regression_run_t *run) {
    return (const cg_cfg_t *const *)run->cfgs;
}

static void run_free(regression_run_t *run) {
    cg_borrow_solution_free(run->borrows);
    run->borrows = NULL;
    cg_diag_report_free(run->safety_report);
    run->safety_report = NULL;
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

/* Runs the full pipeline over `fixture_name`. On failure the partial run is
 * freed and false is reported (the caller returns). */
static bool run_pipeline(regression_run_t *run, const char *fixture_name) {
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
    if (run->unit.diagnostic_count > 0) {
        (void)fprintf(stderr, "unexpected diagnostics for %s\n", fixture_name);
        for (size_t idx = 0; idx < run->unit.diagnostic_count; idx++) {
            (void)fprintf(stderr, "fixture diagnostic[%zu]: %s\n", idx,
                          run->unit.diagnostics[idx].message);
        }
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
    run->safety_report = cg_memory_safety_scan_with_summaries(run->ownership, run->summaries);
    if (run->safety_report == NULL) {
        run_free(run);
        return false;
    }
    run->borrows = cg_borrow_solve(run->ownership);
    if (run->borrows == NULL) {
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

/* Pins one expected borrow finding: the function, the second access's
 * location line, the first access's related line, the borrowing pointer's
 * name, and the confidence tier. Returns false when the finding is missing
 * or mismatched. */
static bool pin_finding(const cg_diag_report_t *report, const regression_run_t *run,
                        const char *function_name, unsigned int location_line,
                        unsigned int related_line, const char *pointer,
                        cg_diag_confidence_t confidence) {
    bool found = false;
    for (size_t idx = 0; idx < report->finding_count; idx++) {
        const cg_diag_finding_t *finding = &report->findings[idx];
        const char *name = function_name_at(run, finding->function);
        if (finding->kind != CG_DIAG_CONFLICTING_BORROW ||
            finding->category != CG_DIAG_CATEGORY_OWNERSHIP ||
            finding->severity != CG_DIAG_SEVERITY_WARNING || name == NULL ||
            strcmp(name, function_name) != 0) {
            continue;
        }
        found = finding->location.begin.line == location_line && finding->has_related &&
                finding->related.begin.line == related_line && finding->confidence == confidence &&
                finding->expression != NULL && strcmp(finding->expression, pointer) == 0;
        break;
    }
    if (!found) {
        (void)fprintf(stderr,
                      "missing or mismatched borrow finding for %s at lines %u/%u via '%s'\n",
                      function_name, location_line, related_line, pointer);
    }
    return found;
}

/* The buggy fixture: three overlapping-access scenarios — two definite
 * (same-block) and one path-qualified (cross-block). Every function frees
 * its resource, so the memory-safety scan finds no native defect: the
 * violations are policy violations only. Inference reports nothing, checked
 * reports the definite tier, strict reports all three. */
static int test_buggy_fixture(cg_test_runner_t *runner) {
    regression_run_t run;
    if (!run_pipeline(&run, "borrows_buggy.c")) {
        return 1;
    }
    /* The separation pin: identical code yields no native defect, only
     * policy violations. */
    CG_TEST_ASSERT_EQ_INT(runner, 0, run.safety_report->finding_count);
    CG_TEST_ASSERT_EQ_INT(runner, 3, cg_borrow_conflict_count(run.borrows));

    cg_diag_report_t *inference = cg_borrow_scan(run.borrows, CG_BORROW_POLICY_INFERENCE);
    CG_TEST_ASSERT(runner, inference != NULL && inference->finding_count == 0);
    cg_diag_report_free(inference);

    cg_diag_report_t *checked = cg_borrow_scan(run.borrows, CG_BORROW_POLICY_CHECKED);
    CG_TEST_ASSERT(runner, checked != NULL);
    if (checked == NULL) {
        run_free(&run);
        return 1;
    }
    CG_TEST_ASSERT_EQ_INT(runner, 2, checked->finding_count);
    cg_diag_report_free(checked);

    cg_diag_report_t *strict = cg_borrow_scan(run.borrows, CG_BORROW_POLICY_STRICT);
    CG_TEST_ASSERT(runner, strict != NULL && strict->finding_count == 3);
    bool solved =
        strict != NULL && strict->finding_count == 3 &&
        pin_finding(strict, &run, "bug_two_writes", 13, 12, "alias", CG_DIAG_PROVEN) &&
        pin_finding(strict, &run, "bug_read_then_write", 23, 22, "alias", CG_DIAG_PROVEN) &&
        pin_finding(strict, &run, "bug_cross_block", 35, 33, "alias", CG_DIAG_POTENTIAL);
    cg_diag_report_free(strict);
    run_free(&run);
    CG_TEST_ASSERT_EQ_INT(runner, 1, solved ? 1 : 0);
    return 0;
}

/* The clean fixture: policy-legal patterns produce no borrow findings under
 * any policy (and no native findings either). */
static int test_clean_fixture(cg_test_runner_t *runner) {
    regression_run_t run;
    if (!run_pipeline(&run, "borrows_clean.c")) {
        return 1;
    }
    CG_TEST_ASSERT_EQ_INT(runner, 0, run.safety_report->finding_count);
    CG_TEST_ASSERT_EQ_INT(runner, 0, cg_borrow_conflict_count(run.borrows));

    cg_diag_report_t *inference = cg_borrow_scan(run.borrows, CG_BORROW_POLICY_INFERENCE);
    cg_diag_report_t *checked = cg_borrow_scan(run.borrows, CG_BORROW_POLICY_CHECKED);
    cg_diag_report_t *strict = cg_borrow_scan(run.borrows, CG_BORROW_POLICY_STRICT);
    bool solved = inference != NULL && checked != NULL && strict != NULL &&
                  inference->finding_count == 0 && checked->finding_count == 0 &&
                  strict->finding_count == 0;
    cg_diag_report_free(inference);
    cg_diag_report_free(checked);
    cg_diag_report_free(strict);
    run_free(&run);
    CG_TEST_ASSERT_EQ_INT(runner, 1, solved ? 1 : 0);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};
    CG_TEST_RUN(&runner, test_buggy_fixture);
    CG_TEST_RUN(&runner, test_clean_fixture);
    printf("regression_borrow: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}

// NOLINTEND(readability-function-cognitive-complexity)