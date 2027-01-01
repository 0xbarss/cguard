#include "../unit/test_harness.h"
#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/config.h"
#include "cguard/contracts.h"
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
 * User-contract regression suite: the full pipeline — frontend parse, IR
 * lowering, per-function CFGs, flow-sensitive points-to, resource model,
 * ownership inference, function summaries, memory-safety scan — runs over the
 * contracts fixtures with a user-contract registry loaded from a
 * configuration document.
 *
 * The registry models two external APIs: my_alloc (owned return — its result
 * is a tracked resource) and my_free (consumed parameter — the call releases
 * the argument's resource). The clean fixture proves the user contracts model
 * the calls (the allocation is tracked and the release consumes it, so the
 * program produces no findings); the buggy fixture proves the contract is
 * actually applied (the unreleased my_alloc result is a leak at the call
 * site). Together they pin that user-defined contracts apply reproducibly
 * through the real pipeline.
 */

#define REGRESSION_CFG_CAPACITY 32

/* The configuration document modeling the two external APIs. */
static const char CONTRACTS_CONFIG[] = "[functions.my_alloc]\n"
                                       "return = \"owned\"\n"
                                       "\n"
                                       "[functions.my_free]\n"
                                       "parameters = [\n"
                                       "    { index = 0, behavior = \"consume\" }\n"
                                       "]\n";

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
    /* The registry loaded from the configuration document. */
    cg_contract_registry_t *registry;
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
    cg_contract_registry_free(run->registry);
    run->registry = NULL;
    for (size_t idx = 0; idx < run->cfg_count; idx++) {
        cg_cfg_free(run->cfgs[idx]);
        run->cfgs[idx] = NULL;
    }
    run->cfg_count = 0;
    cg_ir_module_free(run->module);
    run->module = NULL;
    cg_frontend_unit_free(&run->unit);
}

/* Loads the user-contract registry from the configuration document. */
static bool run_load_registry(regression_run_t *run) {
    cg_config_t *config = cg_config_parse_string(CONTRACTS_CONFIG, NULL, NULL);
    if (config == NULL) {
        return false;
    }
    run->registry = cg_contract_registry_from_config(config);
    cg_config_free(config);
    return run->registry != NULL;
}

/* Runs the full pipeline over `fixture_name` with the registry loaded, and
 * scans with the summaries. On failure the partial run is freed and false is
 * reported (the caller returns). */
static bool run_pipeline(regression_run_t *run, const char *fixture_name) {
    memset(run, 0, sizeof(*run));
    cg_frontend_unit_init(&run->unit);
    if (!run_load_registry(run)) {
        run_free(run);
        return false;
    }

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

    /* The registry is threaded through every stage that recognizes calls. */
    run->points_to =
        cg_pt_solve_flow(run->module, run_cfg_view(run), run->cfg_count, run->registry);
    if (run->points_to == NULL) {
        run_free(run);
        return false;
    }
    run->resources = cg_resource_solve(run->points_to, run->registry);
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
        cg_sum_solve(run->module, run_cfg_view(run), run->cfg_count, run->resources, run->registry);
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

/* The buggy fixture pins the single leak the user contract makes visible:
 * the unreleased my_alloc result at its call site. */
static int test_buggy_fixture(cg_test_runner_t *runner) {
    regression_run_t run;
    if (!run_pipeline(&run, "contracts_buggy.c")) {
        return 1;
    }
    CG_TEST_ASSERT_EQ_INT(runner, 1, run.report->finding_count);
    bool found = false;
    for (size_t idx = 0; idx < run.report->finding_count; idx++) {
        const cg_diag_finding_t *finding = &run.report->findings[idx];
        const char *name = function_name_at(&run, finding->function);
        if (finding->kind == CG_DIAG_MEMORY_LEAK && finding->confidence == CG_DIAG_POTENTIAL &&
            finding->location.begin.line == 17 && name != NULL &&
            strcmp(name, "bug_user_leak") == 0) {
            found = true;
            break;
        }
    }
    if (!found) {
        (void)fprintf(stderr, "missing leak finding in bug_user_leak at line 17\n");
    }
    run_free(&run);
    CG_TEST_ASSERT_EQ_INT(runner, 1, found ? 1 : 0);
    return 0;
}

/* The clean fixture is the core correctness suite: the user-contract
 * allocation tracked and the user-contract release consuming it produce no
 * findings. */
static int test_clean_fixture(cg_test_runner_t *runner) {
    regression_run_t run;
    if (!run_pipeline(&run, "contracts_clean.c")) {
        return 1;
    }
    CG_TEST_ASSERT_EQ_INT(runner, 0, run.report->finding_count);
    run_free(&run);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};
    CG_TEST_RUN(&runner, test_buggy_fixture);
    CG_TEST_RUN(&runner, test_clean_fixture);
    printf("regression_contracts: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}
