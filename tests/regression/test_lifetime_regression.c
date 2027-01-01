#include "../unit/test_harness.h"
#include "cguard/analysis.h"
#include "cguard/borrow.h"
#include "cguard/cfg.h"
#include "cguard/diagnostic.h"
#include "cguard/frontend.h"
#include "cguard/ir.h"
#include "cguard/lifetime.h"
#include "cguard/ownership.h"
#include "cguard/project.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Lifetime regression suite: the full pipeline — frontend parse, IR
 * lowering, per-function CFGs, flow-sensitive points-to, resource model,
 * ownership inference, lifetime solve, borrow solve (lexical and
 * liveness-backed) — runs over the lifetime fixtures.
 *
 * The buggy fixture carries two dangling returns (direct and set-based
 * resolutions of local storage) and two non-lexical borrow scenarios: the
 * lexical borrow solve records both policy violations, the liveness-backed
 * solve records none (each borrow ends at its last use) — pinning the
 * lexical-vs-NLL delta on identical code. The dangling findings are native
 * C lifetime defects, kept separated from the ownership-policy borrow
 * findings. The clean fixture produces no findings under any scan.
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
    cg_lifetime_solution_t *lifetimes;
    /* The lexical borrow solve and the liveness-backed solve. */
    cg_borrow_solution_t *borrows;
    cg_borrow_solution_t *nll_borrows;
} regression_run_t;

static const cg_cfg_t *const *run_cfg_view(const regression_run_t *run) {
    return (const cg_cfg_t *const *)run->cfgs;
}

static void run_free(regression_run_t *run) {
    cg_borrow_solution_free(run->nll_borrows);
    run->nll_borrows = NULL;
    cg_borrow_solution_free(run->borrows);
    run->borrows = NULL;
    cg_lifetime_solution_free(run->lifetimes);
    run->lifetimes = NULL;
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
    run->lifetimes = cg_lifetime_solve(run->ownership);
    if (run->lifetimes == NULL) {
        run_free(run);
        return false;
    }
    run->borrows = cg_borrow_solve(run->ownership);
    if (run->borrows == NULL) {
        run_free(run);
        return false;
    }
    run->nll_borrows = cg_borrow_solve_with_lifetimes(run->ownership, run->lifetimes);
    if (run->nll_borrows == NULL) {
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

/* Pins one expected dangling finding: the function, the return's location
 * line, the referenced storage's line, the subject variable's name, and the
 * native-defect classification. Returns false when the finding is missing
 * or mismatched. */
static bool pin_dangling(const cg_diag_report_t *report, const regression_run_t *run,
                         const char *function_name, unsigned int location_line,
                         unsigned int related_line, const char *variable) {
    bool found = false;
    for (size_t idx = 0; idx < report->finding_count; idx++) {
        const cg_diag_finding_t *finding = &report->findings[idx];
        const char *name = function_name_at(run, finding->function);
        if (finding->kind != CG_DIAG_DANGLING_REFERENCE ||
            finding->category != CG_DIAG_CATEGORY_NATIVE ||
            finding->severity != CG_DIAG_SEVERITY_ERROR || finding->confidence != CG_DIAG_PROVEN ||
            name == NULL || strcmp(name, function_name) != 0) {
            continue;
        }
        found = finding->location.begin.line == location_line && finding->has_related &&
                finding->related.begin.line == related_line && finding->expression != NULL &&
                strcmp(finding->expression, variable) == 0;
        break;
    }
    if (!found) {
        (void)fprintf(stderr,
                      "missing or mismatched dangling finding for %s at lines %u/%u via '%s'\n",
                      function_name, location_line, related_line, variable);
    }
    return found;
}

/* Pins one expected lexical borrow finding: the function, the second
 * access's location line, the first access's related line, the borrowing
 * pointer's name, and the confidence tier. Returns false when the finding
 * is missing or mismatched. */
static bool pin_conflict(const cg_diag_report_t *report, const regression_run_t *run,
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

/* The buggy fixture: two dangling returns (native lifetime defects) and two
 * lexical borrow violations that the liveness-backed solve terminates (each
 * borrow ends at its last use). The dangling findings and the borrow
 * findings keep their category separation on identical code. */
static int test_buggy_fixture(cg_test_runner_t *runner) {
    regression_run_t run;
    if (!run_pipeline(&run, "lifetimes_buggy.c")) {
        return 1;
    }
    /* The dangling scan: both dangling returns, native category. */
    cg_diag_report_t *dangling = cg_lifetime_scan(run.lifetimes);
    CG_TEST_ASSERT(runner, dangling != NULL && dangling->finding_count == 2);
    bool solved = dangling != NULL && dangling->finding_count == 2 &&
                  pin_dangling(dangling, &run, "lif_bad_local", 17, 16, "value") &&
                  pin_dangling(dangling, &run, "lif_bad_via_alias", 26, 24, "value");
    cg_diag_report_free(dangling);

    /* The lexical borrow solve: two policy violations (the terminated-view
     * pair proven by statement order, the cross-block may-overlap). */
    CG_TEST_ASSERT_EQ_INT(runner, 2, cg_borrow_conflict_count(run.borrows));
    cg_diag_report_t *strict = cg_borrow_scan(run.borrows, CG_BORROW_POLICY_STRICT);
    solved = solved && strict != NULL && strict->finding_count == 2 &&
             pin_conflict(strict, &run, "lif_nll_terminated", 36, 35, "data", CG_DIAG_PROVEN) &&
             pin_conflict(strict, &run, "lif_nll_cross", 50, 48, "alias", CG_DIAG_POTENTIAL);
    cg_diag_report_free(strict);

    /* The liveness-backed solve: the terminated-view pair ends at its last
     * use and drops out, but the cross-block pair survives — `data` is
     * still live at the tail write (the free that follows it), so the
     * branch write and the tail write may overlap. */
    CG_TEST_ASSERT_EQ_INT(runner, 1, cg_borrow_conflict_count(run.nll_borrows));
    cg_diag_report_t *nll_strict = cg_borrow_scan(run.nll_borrows, CG_BORROW_POLICY_STRICT);
    solved = solved && nll_strict != NULL && nll_strict->finding_count == 1 &&
             pin_conflict(nll_strict, &run, "lif_nll_cross", 50, 48, "alias", CG_DIAG_POTENTIAL);
    cg_diag_report_free(nll_strict);

    run_free(&run);
    CG_TEST_ASSERT_EQ_INT(runner, 1, solved ? 1 : 0);
    return 0;
}

/* The clean fixture: no dangling references and no borrow findings under
 * any policy (lexical and liveness-backed). */
static int test_clean_fixture(cg_test_runner_t *runner) {
    regression_run_t run;
    if (!run_pipeline(&run, "lifetimes_clean.c")) {
        return 1;
    }
    CG_TEST_ASSERT_EQ_INT(runner, 0, cg_lifetime_dangling_count(run.lifetimes));
    CG_TEST_ASSERT_EQ_INT(runner, 0, cg_borrow_conflict_count(run.borrows));
    CG_TEST_ASSERT_EQ_INT(runner, 0, cg_borrow_conflict_count(run.nll_borrows));

    cg_diag_report_t *dangling = cg_lifetime_scan(run.lifetimes);
    cg_diag_report_t *strict = cg_borrow_scan(run.borrows, CG_BORROW_POLICY_STRICT);
    cg_diag_report_t *nll_strict = cg_borrow_scan(run.nll_borrows, CG_BORROW_POLICY_STRICT);
    bool solved = dangling != NULL && strict != NULL && nll_strict != NULL &&
                  dangling->finding_count == 0 && strict->finding_count == 0 &&
                  nll_strict->finding_count == 0;
    cg_diag_report_free(dangling);
    cg_diag_report_free(strict);
    cg_diag_report_free(nll_strict);
    run_free(&run);
    CG_TEST_ASSERT_EQ_INT(runner, 1, solved ? 1 : 0);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};
    CG_TEST_RUN(&runner, test_buggy_fixture);
    CG_TEST_RUN(&runner, test_clean_fixture);
    printf("regression_lifetime: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}

// NOLINTEND(readability-function-cognitive-complexity)