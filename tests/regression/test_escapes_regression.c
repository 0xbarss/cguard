#include "../unit/test_harness.h"
#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/diagnostic.h"
#include "cguard/escape.h"
#include "cguard/frontend.h"
#include "cguard/ir.h"
#include "cguard/memory_safety.h"
#include "cguard/ownership.h"
#include "cguard/project.h"
#include "cguard/summaries.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Escape regression suite: the full pipeline — frontend parse, IR lowering,
 * per-function CFGs, flow-sensitive points-to, resource model, ownership
 * inference, function summaries, memory-safety scan — runs over the escape
 * fixtures.
 *
 * The clean fixture carries the three escape patterns the expansion models:
 * a store into global storage, a store into the field slot of an object
 * that leaves with the caller (kept because its base escapes), and a store
 * into a callback registration at an unmodeled callee. Every escape unlinks
 * its leak: the plain scan reports the four unescaped leaks, the scan with
 * the summaries linked reports none. The buggy fixture pins the field
 * mechanism's precision: the field-stored resource whose base is released
 * inside the function keeps its leak finding (the field dies with the
 * base), while the global store and the callback registration still unlink
 * theirs. The thread fixture pins the thread-spawn mechanism: the owned
 * context argument of a thread-spawn call at an unmodeled callee escapes
 * under the thread mechanism and unlinks its leak.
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
} regression_run_t;

static const cg_cfg_t *const *run_cfg_view(const regression_run_t *run) {
    return (const cg_cfg_t *const *)run->cfgs;
}

static void run_free(regression_run_t *run) {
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
    return true;
}

/* The module index of the function named `name`, or SIZE_MAX. */
static size_t function_index_of(const regression_run_t *run, const char *name) {
    for (size_t idx = 0; idx < cg_ir_module_function_count(run->module); idx++) {
        cg_ir_function_t *function = cg_ir_module_function_at(run->module, idx);
        if (function != NULL && function->name != NULL && strcmp(function->name, name) == 0) {
            return idx;
        }
    }
    return SIZE_MAX;
}

/* Pins one escape record: the function's record at `index` carries the
 * mechanism, resource, target, callee name, and site line. */
static bool pin_escape(const regression_run_t *run, const char *function_name, size_t index,
                       cg_escape_mechanism_t mechanism, size_t resource, size_t target,
                       const char *callee_name, unsigned int site_line) {
    size_t function = function_index_of(run, function_name);
    if (function == SIZE_MAX || index >= cg_sum_escape_count(run->summaries, function)) {
        (void)fprintf(stderr, "missing escape %zu of %s\n", index, function_name);
        return false;
    }
    const cg_escape_record_t *record = cg_sum_escape_at(run->summaries, function, index);
    if (record == NULL) {
        (void)fprintf(stderr, "missing escape record %zu of %s\n", index, function_name);
        return false;
    }
    bool callee_ok = callee_name == NULL ? record->callee_name == NULL
                                         : record->callee_name != NULL &&
                                               strcmp(record->callee_name, callee_name) == 0;
    bool matched = record->mechanism == mechanism && record->resource == resource &&
                   record->target == target && record->site.begin.line == site_line && callee_ok;
    if (!matched) {
        (void)fprintf(stderr,
                      "escape %zu of %s mismatched (mechanism %d, resource %zu, target "
                      "%zu, line %u)\n",
                      index, function_name, (int)record->mechanism, record->resource,
                      record->target, record->site.begin.line);
    }
    return matched;
}

/* Pins one leak finding: the function's leak at the allocation-site line. */
static bool pin_leak(const cg_diag_report_t *report, const regression_run_t *run,
                     const char *function_name, unsigned int location_line) {
    size_t function = function_index_of(run, function_name);
    if (function == SIZE_MAX) {
        return false;
    }
    for (size_t idx = 0; idx < report->finding_count; idx++) {
        const cg_diag_finding_t *finding = &report->findings[idx];
        if (finding->kind != CG_DIAG_MEMORY_LEAK || finding->function != function ||
            finding->confidence != CG_DIAG_POTENTIAL) {
            continue;
        }
        if (finding->location.begin.line == location_line) {
            return true;
        }
    }
    (void)fprintf(stderr, "missing leak finding for %s at line %u\n", function_name, location_line);
    return false;
}

/* The clean fixture: the three escape patterns unlink every leak; the plain
 * scan reports the four unescaped leaks the summaries suppress. */
static int test_clean_fixture(cg_test_runner_t *runner) {
    regression_run_t run;
    if (!run_pipeline(&run, "escapes_clean.c")) {
        return 1;
    }
    cg_diag_report_t *plain = cg_memory_safety_scan(run.ownership);
    CG_TEST_ASSERT(runner, plain != NULL && plain->finding_count == 4);
    cg_diag_report_free(plain);
    CG_TEST_ASSERT_EQ_INT(runner, 0, run.safety_report->finding_count);

    /* Resource indices follow the module-wide heap-site order: the global
     * store allocates first, make_box its box and then the field value, the
     * callback registration last. */
    size_t make_box = function_index_of(&run, "make_box");
    bool solved =
        pin_escape(&run, "store_globally", 0, CG_ESCAPE_MECHANISM_GLOBAL, 0, 0, NULL, 24) &&
        make_box != SIZE_MAX && cg_sum_escape_count(run.summaries, make_box) == 2 &&
        pin_escape(&run, "make_box", 0, CG_ESCAPE_MECHANISM_FIELD, 2, 0, NULL, 35) &&
        pin_escape(&run, "make_box", 1, CG_ESCAPE_MECHANISM_RETURN, 1, CG_ESCAPE_NO_TARGET, NULL,
                   37) &&
        pin_escape(&run, "use_callback", 0, CG_ESCAPE_MECHANISM_CALLBACK, 3, CG_ESCAPE_NO_TARGET,
                   "register_handler", 42);
    /* The callback call site at the unmodeled callee records its
     * uncertainty. */
    size_t use_callback = function_index_of(&run, "use_callback");
    bool uncertainty =
        use_callback != SIZE_MAX && cg_sum_unresolved_call_count(run.summaries, use_callback) == 1;
    run_free(&run);
    CG_TEST_ASSERT_EQ_INT(runner, 1, solved && uncertainty ? 1 : 0);
    return 0;
}

/* The buggy fixture: the field-stored resource whose base does not escape
 * keeps its leak finding; the global store and the callback registration
 * still unlink theirs. */
static int test_buggy_fixture(cg_test_runner_t *runner) {
    regression_run_t run;
    if (!run_pipeline(&run, "escapes_buggy.c")) {
        return 1;
    }
    cg_diag_report_t *plain = cg_memory_safety_scan(run.ownership);
    CG_TEST_ASSERT(runner, plain != NULL && plain->finding_count == 3);
    cg_diag_report_free(plain);
    CG_TEST_ASSERT_EQ_INT(runner, 1, run.safety_report->finding_count);

    bool solved = run.safety_report->finding_count == 1 &&
                  pin_leak(run.safety_report, &run, "leak_field_data", 28);
    /* The field-escape candidate is dropped (the base does not escape); the
     * other two escapes record. */
    /* Resource indices: leak_field_data allocates the box and the field
     * value first, then the global store, then the callback registration. */
    size_t leak_field_data = function_index_of(&run, "leak_field_data");
    bool dropped =
        leak_field_data != SIZE_MAX && cg_sum_escape_count(run.summaries, leak_field_data) == 0 &&
        pin_escape(&run, "keep_globally", 0, CG_ESCAPE_MECHANISM_GLOBAL, 2, 0, NULL, 34) &&
        pin_escape(&run, "keep_callback", 0, CG_ESCAPE_MECHANISM_CALLBACK, 3, CG_ESCAPE_NO_TARGET,
                   "register_handler", 42);
    run_free(&run);
    CG_TEST_ASSERT_EQ_INT(runner, 1, solved && dropped ? 1 : 0);
    return 0;
}

/* The thread fixture: the thread-spawn escape unlinks the exit leak; the
 * plain scan reports it. */
static int test_thread_fixture(cg_test_runner_t *runner) {
    regression_run_t run;
    if (!run_pipeline(&run, "escapes_thread.c")) {
        return 1;
    }
    cg_diag_report_t *plain = cg_memory_safety_scan(run.ownership);
    CG_TEST_ASSERT(runner, plain != NULL && plain->finding_count == 1);
    cg_diag_report_free(plain);
    CG_TEST_ASSERT_EQ_INT(runner, 0, run.safety_report->finding_count);

    /* The context argument (the only heap site, resource 0) escapes under
     * the thread mechanism; the call site records its uncertainty. */
    size_t use_thread = function_index_of(&run, "use_thread");
    bool solved = use_thread != SIZE_MAX && cg_sum_escape_count(run.summaries, use_thread) == 1 &&
                  pin_escape(&run, "use_thread", 0, CG_ESCAPE_MECHANISM_THREAD, 0,
                             CG_ESCAPE_NO_TARGET, "pthread_create", 21);
    bool uncertainty =
        use_thread != SIZE_MAX && cg_sum_unresolved_call_count(run.summaries, use_thread) == 1;
    run_free(&run);
    CG_TEST_ASSERT_EQ_INT(runner, 1, solved && uncertainty ? 1 : 0);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};
    CG_TEST_RUN(&runner, test_clean_fixture);
    CG_TEST_RUN(&runner, test_buggy_fixture);
    CG_TEST_RUN(&runner, test_thread_fixture);
    printf("regression_escapes: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}

// NOLINTEND(readability-function-cognitive-complexity)