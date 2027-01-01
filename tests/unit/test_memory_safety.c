#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/diagnostic.h"
#include "cguard/ir.h"
#include "cguard/memory_safety.h"
#include "cguard/ownership.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Memory-safety detector tests over hand-built IR modules with per-function
 * CFGs. The contract under test is documented in cguard/memory_safety.h:
 * within one straight-line block the statement order proves the finding
 * (Proven under model), across blocks may-facts bound it (Potential),
 * releases of non-heap storage ride the resolved effects, and a clean
 * program produces no findings.
 *
 * Test bodies are flat, assert-dense sequences by design; the cognitive
 * complexity they carry comes from CG_TEST_ASSERT/CG_TEST_RUN expansions,
 * so the check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

/* Tests build at most a handful of functions; a fixed CFG array keeps the
 * environment stack-owned. */
#define MS_ENV_CFG_CAPACITY 8

typedef struct ms_env {
    cg_ir_module_t *module;
    const cg_ir_type_t *int_type;
    const cg_ir_type_t *ptr_type;
    const cg_ir_type_t *fn_type;
    /* One CFG per module function, indexed like the functions. */
    cg_cfg_t *cfgs[MS_ENV_CFG_CAPACITY];
    size_t cfg_count;
} ms_env_t;

/* The three linked solutions a test scans through. */
typedef struct ms_chain {
    cg_pt_flow_solution_t *points_to;
    cg_resource_solution_t *resources;
    cg_own_solution_t *ownership;
} ms_chain_t;

static cg_ir_span_t span_on_line(unsigned int line) {
    cg_ir_span_t span;
    memset(&span, 0, sizeof(span));
    span.begin.line = line;
    span.end.line = line;
    span.end.column = 1;
    return span;
}

static bool env_init(ms_env_t *env) {
    memset(env, 0, sizeof(*env));
    env->module = cg_ir_module_new();
    if (env->module == NULL) {
        return false;
    }
    env->int_type = cg_ir_type_integer(env->module, 32, true);
    env->ptr_type = env->int_type != NULL ? cg_ir_type_pointer(env->module, env->int_type) : NULL;
    env->fn_type =
        env->int_type != NULL ? cg_ir_type_function(env->module, env->int_type, NULL, 0) : NULL;
    return env->ptr_type != NULL && env->fn_type != NULL;
}

/* Builds and stores the CFG for `func` (call after the body is set). */
static bool env_add_cfg(ms_env_t *env, cg_ir_function_t *func) {
    if (env->cfg_count >= MS_ENV_CFG_CAPACITY) {
        return false;
    }
    cg_cfg_t *cfg = cg_cfg_build(func);
    if (cfg == NULL) {
        return false;
    }
    env->cfgs[env->cfg_count++] = cfg;
    return true;
}

/* The solve API takes a const view of the CFG array. */
static const cg_cfg_t *const *env_cfg_view(const ms_env_t *env) {
    return (const cg_cfg_t *const *)env->cfgs;
}

static void env_free(ms_env_t *env) {
    for (size_t idx = 0; idx < env->cfg_count; idx++) {
        cg_cfg_free(env->cfgs[idx]);
        env->cfgs[idx] = NULL;
    }
    env->cfg_count = 0;
    cg_ir_module_free(env->module);
    env->module = NULL;
}

static cg_ir_function_t *add_function(ms_env_t *env, const char *name, bool has_body) {
    cg_ir_function_t *func = cg_ir_function_new(env->module, name, env->fn_type, span_on_line(1));
    if (func == NULL) {
        return NULL;
    }
    if (has_body) {
        cg_ir_stmt_t *body = cg_ir_stmt_block(env->module, NULL, 0, span_on_line(2));
        if (body == NULL || !cg_ir_function_set_body(func, body)) {
            return NULL;
        }
    }
    return func;
}

static cg_ir_variable_t *add_local(ms_env_t *env, cg_ir_function_t *func, const char *name,
                                   const cg_ir_type_t *type, unsigned int line) {
    cg_ir_variable_t *var = cg_ir_variable_new(env->module, name, type, span_on_line(line));
    if (var == NULL || !cg_ir_function_add_local(func, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_variable_t *add_param(ms_env_t *env, cg_ir_function_t *func, const char *name,
                                   const cg_ir_type_t *type, unsigned int line) {
    cg_ir_variable_t *var = cg_ir_variable_new(env->module, name, type, span_on_line(line));
    if (var == NULL || !cg_ir_function_add_param(func, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_expr_t *var_ref(ms_env_t *env, const cg_ir_variable_t *var, unsigned int line) {
    return cg_ir_expr_var_ref(env->module, var, span_on_line(line));
}

static cg_ir_expr_t *int_const(ms_env_t *env, int64_t value, unsigned int line) {
    return cg_ir_expr_const_int(env->module, value, env->int_type, span_on_line(line));
}

static cg_ir_expr_t *call_fn(ms_env_t *env, const char *name, cg_ir_expr_t *const *args,
                             size_t arg_count, unsigned int line) {
    cg_ir_expr_t *callee = cg_ir_expr_func_ref(env->module, name, NULL, span_on_line(line));
    if (callee == NULL) {
        return NULL;
    }
    return cg_ir_expr_call(env->module, callee, args, arg_count, span_on_line(line));
}

/* A one-argument allocation call (the size argument is a placeholder);
 * NULL when the IR builders fail. */
static cg_ir_expr_t *alloc_call(ms_env_t *env, const char *name, unsigned int line) {
    cg_ir_expr_t *size = int_const(env, 10, line);
    if (size == NULL) {
        return NULL;
    }
    cg_ir_expr_t *args[1] = {size};
    return call_fn(env, name, args, 1, line);
}

/* `realloc(arg, 20)` as an expression. */
static cg_ir_expr_t *realloc_call(ms_env_t *env, cg_ir_expr_t *arg, unsigned int line) {
    cg_ir_expr_t *size = int_const(env, 20, line);
    if (arg == NULL || size == NULL) {
        return NULL;
    }
    cg_ir_expr_t *args[2] = {arg, size};
    return call_fn(env, "realloc", args, 2, line);
}

/* `free(arg)` as an expression statement. */
static cg_ir_stmt_t *free_stmt(ms_env_t *env, cg_ir_expr_t *arg, unsigned int line) {
    if (arg == NULL) {
        return NULL;
    }
    cg_ir_expr_t *args[1] = {arg};
    cg_ir_expr_t *call = call_fn(env, "free", args, 1, line);
    if (call == NULL) {
        return NULL;
    }
    return cg_ir_stmt_expr(env->module, call, span_on_line(line));
}

/* `p = malloc(10);` as a statement. */
static cg_ir_stmt_t *alloc_assign(ms_env_t *env, cg_ir_variable_t *var_p, const char *alloc_name,
                                  unsigned int line) {
    cg_ir_expr_t *alloc = alloc_call(env, alloc_name, line);
    if (alloc == NULL) {
        return NULL;
    }
    return cg_ir_stmt_assign(env->module, var_ref(env, var_p, line), alloc, span_on_line(line));
}

/* `*p = 1;` as a statement (a dereference use of `p`). */
static cg_ir_stmt_t *deref_assign(ms_env_t *env, cg_ir_variable_t *var_p, unsigned int line) {
    cg_ir_expr_t *deref =
        cg_ir_expr_deref(env->module, var_ref(env, var_p, line), span_on_line(line));
    if (deref == NULL) {
        return NULL;
    }
    return cg_ir_stmt_assign(env->module, deref, int_const(env, 1, line), span_on_line(line));
}

/* `free(&var);` as a statement. */
static cg_ir_stmt_t *free_addr_stmt(ms_env_t *env, cg_ir_variable_t *var, unsigned int line) {
    cg_ir_expr_t *addr =
        cg_ir_expr_addr_of(env->module, var_ref(env, var, line), span_on_line(line));
    return addr != NULL ? free_stmt(env, addr, line) : NULL;
}

/* `free("s");` as a statement. */
static cg_ir_stmt_t *free_string_stmt(ms_env_t *env, unsigned int line) {
    cg_ir_expr_t *literal =
        cg_ir_expr_const_string(env->module, "s", env->ptr_type, span_on_line(line));
    return literal != NULL ? free_stmt(env, literal, line) : NULL;
}

/* `free(NULL);` as a statement. */
static cg_ir_stmt_t *free_null_stmt(ms_env_t *env, unsigned int line) {
    cg_ir_expr_t *null = cg_ir_expr_const_null(env->module, env->ptr_type, span_on_line(line));
    return null != NULL ? free_stmt(env, null, line) : NULL;
}

/* `p = realloc(p, 20);` as a statement. */
static cg_ir_stmt_t *realloc_assign(ms_env_t *env, cg_ir_variable_t *var_p, unsigned int line) {
    cg_ir_expr_t *call = realloc_call(env, var_ref(env, var_p, line), line);
    if (call == NULL) {
        return NULL;
    }
    return cg_ir_stmt_assign(env->module, var_ref(env, var_p, line), call, span_on_line(line));
}

static cg_ir_stmt_t *block_of(ms_env_t *env, cg_ir_stmt_t *const *stmts, size_t count,
                              unsigned int line) {
    return cg_ir_stmt_block(env->module, stmts, count, span_on_line(line));
}

static cg_ir_stmt_t *if_stmt(ms_env_t *env, cg_ir_expr_t *cond, cg_ir_stmt_t *then_branch,
                             unsigned int line) {
    return cg_ir_stmt_if(env->module, cond, then_branch, NULL, span_on_line(line));
}

static void chain_free(ms_chain_t *chain) {
    cg_own_solution_free(chain->ownership);
    cg_resource_solution_free(chain->resources);
    cg_pt_flow_solution_free(chain->points_to);
    memset(chain, 0, sizeof(*chain));
}

static bool chain_solve(ms_env_t *env, ms_chain_t *chain) {
    memset(chain, 0, sizeof(*chain));
    chain->points_to = cg_pt_solve_flow(env->module, env_cfg_view(env), env->cfg_count, NULL);
    if (chain->points_to == NULL) {
        return false;
    }
    chain->resources = cg_resource_solve(chain->points_to, NULL);
    if (chain->resources == NULL) {
        chain_free(chain);
        return false;
    }
    chain->ownership = cg_own_solve(chain->resources);
    if (chain->ownership == NULL) {
        chain_free(chain);
        return false;
    }
    return true;
}

/* --- Tests --- */

/* Invalid input reports failure; the classification tables answer the
 * valid kinds and refuse out-of-range ones; an empty module scans to a
 * valid report with zero findings. */
static int test_invalid_input(cg_test_runner_t *runner) {
    CG_TEST_ASSERT(runner, cg_memory_safety_scan(NULL) == NULL);
    cg_diag_report_free(NULL);
    CG_TEST_ASSERT(runner,
                   cg_diag_id(CG_DIAG_USE_AFTER_FREE) != NULL &&
                       strcmp(cg_diag_id(CG_DIAG_USE_AFTER_FREE), "CGRD-USE-AFTER-FREE") == 0);
    /* An out-of-range kind value answers NULL: the test exists to exercise
     * the API contract for values outside the enumeration's range, so the
     * out-of-range cast is intentional. */
    int invalid_kind = 99;
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
    CG_TEST_ASSERT(runner, cg_diag_id((cg_diag_finding_kind_t)invalid_kind) == NULL);

    ms_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    CG_TEST_ASSERT(runner, func != NULL && env_add_cfg(&env, func));

    ms_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_diag_report_t *report = cg_memory_safety_scan(chain.ownership);
    CG_TEST_ASSERT(runner, report != NULL && report->finding_count == 0);
    CG_TEST_ASSERT(runner, cg_diag_explain(report, 0) == NULL);
    CG_TEST_ASSERT(runner, cg_diag_explain(NULL, 0) == NULL);
    cg_diag_report_free(report);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `p = malloc; free(p); *p = 1;` in one straight-line block: the release
 * precedes the use in the statement order, so the finding is Proven under
 * model and names the release as supporting evidence. */
static int test_uaf_same_block_proven(cg_test_runner_t *runner) {
    ms_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL);
    cg_ir_stmt_t *stmt_alloc = alloc_assign(&env, var_p, "malloc", 3);
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_p, 4), 4);
    cg_ir_stmt_t *stmt_use = deref_assign(&env, var_p, 5);
    cg_ir_stmt_t *body[3] = {stmt_alloc, stmt_free, stmt_use};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_free != NULL && stmt_use != NULL &&
                               cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    ms_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_diag_report_t *report = cg_memory_safety_scan(chain.ownership);
    CG_TEST_ASSERT(runner, report != NULL && report->finding_count == 1);
    if (report == NULL || report->finding_count != 1) {
        cg_diag_report_free(report);
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    const cg_diag_finding_t *finding = &report->findings[0];
    CG_TEST_ASSERT(runner, finding->kind == CG_DIAG_USE_AFTER_FREE);
    CG_TEST_ASSERT(runner, finding->confidence == CG_DIAG_PROVEN);
    CG_TEST_ASSERT(runner, finding->category == CG_DIAG_CATEGORY_NATIVE);
    CG_TEST_ASSERT(runner, finding->severity == CG_DIAG_SEVERITY_ERROR);
    CG_TEST_ASSERT(runner, finding->resource == 0);
    CG_TEST_ASSERT(runner, finding->location.begin.line == 5);
    CG_TEST_ASSERT(runner, finding->has_related && finding->related.begin.line == 4);
    CG_TEST_ASSERT(runner, finding->expression != NULL && strcmp(finding->expression, "p") == 0);
    cg_diag_report_free(report);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* The same shape with a conditional release: the free lives in the then
 * block and the use in the join block, so reachability bounds the finding
 * at Potential. */
static int test_uaf_cross_block_potential(cg_test_runner_t *runner) {
    ms_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_c = add_local(&env, func, "c", env.int_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL && var_c != NULL);
    cg_ir_stmt_t *stmt_alloc = alloc_assign(&env, var_p, "malloc", 3);
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_p, 4), 4);
    cg_ir_stmt_t *then_body[1] = {stmt_free};
    cg_ir_stmt_t *stmt_if = stmt_free != NULL ? if_stmt(&env, var_ref(&env, var_c, 4),
                                                        block_of(&env, then_body, 1, 4), 4)
                                              : NULL;
    cg_ir_stmt_t *stmt_use = deref_assign(&env, var_p, 5);
    cg_ir_stmt_t *body[3] = {stmt_alloc, stmt_if, stmt_use};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_if != NULL && stmt_use != NULL &&
                               cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    ms_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_diag_report_t *report = cg_memory_safety_scan(chain.ownership);
    CG_TEST_ASSERT(runner, report != NULL && report->finding_count == 1);
    if (report == NULL || report->finding_count != 1) {
        cg_diag_report_free(report);
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    const cg_diag_finding_t *finding = &report->findings[0];
    CG_TEST_ASSERT(runner, finding->kind == CG_DIAG_USE_AFTER_FREE);
    CG_TEST_ASSERT(runner, finding->confidence == CG_DIAG_POTENTIAL);
    CG_TEST_ASSERT(runner, finding->category == CG_DIAG_CATEGORY_POTENTIAL_DEFECT);
    CG_TEST_ASSERT(runner, finding->location.begin.line == 5);
    CG_TEST_ASSERT(runner, finding->has_related && finding->related.begin.line == 4);
    cg_diag_report_free(report);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* Two frees of one resource in one block: the statement order proves the
 * second release acts on an allocation the first one released. */
static int test_double_free_same_block_proven(cg_test_runner_t *runner) {
    ms_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL);
    cg_ir_stmt_t *stmt_alloc = alloc_assign(&env, var_p, "malloc", 3);
    cg_ir_stmt_t *stmt_free_a = free_stmt(&env, var_ref(&env, var_p, 4), 4);
    cg_ir_stmt_t *stmt_free_b = free_stmt(&env, var_ref(&env, var_p, 5), 5);
    cg_ir_stmt_t *body[3] = {stmt_alloc, stmt_free_a, stmt_free_b};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_free_a != NULL && stmt_free_b != NULL &&
                               cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    ms_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_diag_report_t *report = cg_memory_safety_scan(chain.ownership);
    CG_TEST_ASSERT(runner, report != NULL && report->finding_count == 1);
    if (report == NULL || report->finding_count != 1) {
        cg_diag_report_free(report);
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    const cg_diag_finding_t *finding = &report->findings[0];
    CG_TEST_ASSERT(runner, finding->kind == CG_DIAG_DOUBLE_FREE);
    CG_TEST_ASSERT(runner, finding->confidence == CG_DIAG_PROVEN);
    CG_TEST_ASSERT(runner, finding->location.begin.line == 5);
    CG_TEST_ASSERT(runner, finding->has_related && finding->related.begin.line == 4);
    cg_diag_report_free(report);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* A conditional second release: reachability of the second release's block
 * from the first bounds the finding at Potential. */
static int test_double_free_cross_block_potential(cg_test_runner_t *runner) {
    ms_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_c = add_local(&env, func, "c", env.int_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL && var_c != NULL);
    cg_ir_stmt_t *stmt_alloc = alloc_assign(&env, var_p, "malloc", 3);
    cg_ir_stmt_t *stmt_free_a = free_stmt(&env, var_ref(&env, var_p, 4), 4);
    cg_ir_stmt_t *stmt_free_b = free_stmt(&env, var_ref(&env, var_p, 5), 5);
    cg_ir_stmt_t *then_body[1] = {stmt_free_b};
    cg_ir_stmt_t *stmt_if = stmt_free_b != NULL ? if_stmt(&env, var_ref(&env, var_c, 5),
                                                          block_of(&env, then_body, 1, 5), 5)
                                                : NULL;
    /* The second free lives inside the conditional: body = [alloc,
     * free_a, if(free_b)]. */
    cg_ir_stmt_t *body[3] = {stmt_alloc, stmt_free_a, stmt_if};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_free_a != NULL && stmt_free_b != NULL &&
                               stmt_if != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    ms_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_diag_report_t *report = cg_memory_safety_scan(chain.ownership);
    CG_TEST_ASSERT(runner, report != NULL && report->finding_count == 1);
    if (report == NULL || report->finding_count != 1) {
        cg_diag_report_free(report);
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    const cg_diag_finding_t *finding = &report->findings[0];
    CG_TEST_ASSERT(runner, finding->kind == CG_DIAG_DOUBLE_FREE);
    CG_TEST_ASSERT(runner, finding->confidence == CG_DIAG_POTENTIAL);
    CG_TEST_ASSERT(runner, finding->location.begin.line == 5);
    cg_diag_report_free(report);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `free(&x);` — the release resolves against the stack object of an
 * addressed variable: an invalid release of non-heap storage. */
static int test_invalid_free_stack(cg_test_runner_t *runner) {
    ms_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_x = add_local(&env, func, "x", env.int_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_x != NULL);
    cg_ir_stmt_t *stmt_free = free_addr_stmt(&env, var_x, 3);
    cg_ir_stmt_t *body[1] = {stmt_free};
    CG_TEST_ASSERT(runner,
                   stmt_free != NULL && cg_ir_function_set_body(func, block_of(&env, body, 1, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    ms_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_diag_report_t *report = cg_memory_safety_scan(chain.ownership);
    CG_TEST_ASSERT(runner, report != NULL && report->finding_count == 1);
    if (report == NULL || report->finding_count != 1) {
        cg_diag_report_free(report);
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    const cg_diag_finding_t *finding = &report->findings[0];
    CG_TEST_ASSERT(runner, finding->kind == CG_DIAG_INVALID_FREE);
    CG_TEST_ASSERT(runner, finding->confidence == CG_DIAG_HIGH);
    CG_TEST_ASSERT(runner, finding->category == CG_DIAG_CATEGORY_NATIVE);
    CG_TEST_ASSERT(runner, finding->resource == CG_DIAG_NO_RESOURCE);
    CG_TEST_ASSERT(runner, finding->location.begin.line == 3);
    cg_diag_report_free(report);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `free("s");` — the release resolves against a string-literal global:
 * likewise non-heap storage. */
static int test_invalid_free_literal(cg_test_runner_t *runner) {
    ms_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_stmt_t *stmt_free = free_string_stmt(&env, 3);
    cg_ir_stmt_t *body[1] = {stmt_free};
    CG_TEST_ASSERT(runner,
                   stmt_free != NULL && cg_ir_function_set_body(func, block_of(&env, body, 1, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    ms_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_diag_report_t *report = cg_memory_safety_scan(chain.ownership);
    CG_TEST_ASSERT(runner, report != NULL && report->finding_count == 1);
    if (report == NULL || report->finding_count != 1) {
        cg_diag_report_free(report);
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, report->findings[0].kind == CG_DIAG_INVALID_FREE);
    CG_TEST_ASSERT(runner, report->findings[0].confidence == CG_DIAG_HIGH);
    CG_TEST_ASSERT(runner, report->findings[0].resource == CG_DIAG_NO_RESOURCE);
    cg_diag_report_free(report);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `q = p; p = realloc(p, 20); free(q);` — the release acts on the old
 * allocation whose lifetime the replacement already moved: an invalid
 * release proven by the statement order. */
static int test_release_after_realloc_proven(cg_test_runner_t *runner) {
    ms_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL && var_q != NULL);
    cg_ir_expr_t *value = var_ref(&env, var_p, 3);
    cg_ir_expr_t *target = var_ref(&env, var_q, 3);
    cg_ir_stmt_t *stmt_q_eq_p = value != NULL && target != NULL
                                    ? cg_ir_stmt_assign(env.module, target, value, span_on_line(3))
                                    : NULL;
    cg_ir_stmt_t *stmt_alloc = alloc_assign(&env, var_p, "malloc", 2);
    cg_ir_stmt_t *stmt_realloc = realloc_assign(&env, var_p, 4);
    cg_ir_stmt_t *stmt_free_q = free_stmt(&env, var_ref(&env, var_q, 5), 5);
    cg_ir_stmt_t *stmt_free_p = free_stmt(&env, var_ref(&env, var_p, 6), 6);
    cg_ir_stmt_t *body[5] = {stmt_alloc, stmt_q_eq_p, stmt_realloc, stmt_free_q, stmt_free_p};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_q_eq_p != NULL && stmt_realloc != NULL &&
                               stmt_free_q != NULL && stmt_free_p != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 5, 2)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    ms_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_diag_report_t *report = cg_memory_safety_scan(chain.ownership);
    CG_TEST_ASSERT(runner, report != NULL && report->finding_count == 1);
    if (report == NULL || report->finding_count != 1) {
        cg_diag_report_free(report);
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    const cg_diag_finding_t *finding = &report->findings[0];
    CG_TEST_ASSERT(runner, finding->kind == CG_DIAG_INVALID_FREE);
    CG_TEST_ASSERT(runner, finding->confidence == CG_DIAG_PROVEN);
    CG_TEST_ASSERT(runner, finding->location.begin.line == 5);
    CG_TEST_ASSERT(runner, finding->has_related && finding->related.begin.line == 4);
    cg_diag_report_free(report);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `q = p; p = realloc(p, 20); *q = 1;` — the use reads through a pointer
 * that still references the old allocation: a stale pointer proven by the
 * statement order (the replacement precedes the use; the use's set does
 * not contain the replacement result). */
static int test_stale_use_after_realloc_proven(cg_test_runner_t *runner) {
    ms_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL && var_q != NULL);
    cg_ir_stmt_t *stmt_alloc = alloc_assign(&env, var_p, "malloc", 2);
    cg_ir_expr_t *value = var_ref(&env, var_p, 3);
    cg_ir_expr_t *target = var_ref(&env, var_q, 3);
    cg_ir_stmt_t *stmt_q_eq_p = value != NULL && target != NULL
                                    ? cg_ir_stmt_assign(env.module, target, value, span_on_line(3))
                                    : NULL;
    cg_ir_stmt_t *stmt_realloc = realloc_assign(&env, var_p, 4);
    cg_ir_stmt_t *stmt_use = deref_assign(&env, var_q, 5);
    cg_ir_stmt_t *stmt_free_p = free_stmt(&env, var_ref(&env, var_p, 6), 6);
    cg_ir_stmt_t *body[5] = {stmt_alloc, stmt_q_eq_p, stmt_realloc, stmt_use, stmt_free_p};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_q_eq_p != NULL && stmt_realloc != NULL &&
                               stmt_use != NULL && stmt_free_p != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 5, 2)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    ms_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_diag_report_t *report = cg_memory_safety_scan(chain.ownership);
    CG_TEST_ASSERT(runner, report != NULL && report->finding_count == 1);
    if (report == NULL || report->finding_count != 1) {
        cg_diag_report_free(report);
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    const cg_diag_finding_t *finding = &report->findings[0];
    CG_TEST_ASSERT(runner, finding->kind == CG_DIAG_USE_AFTER_INVALIDATION);
    CG_TEST_ASSERT(runner, finding->confidence == CG_DIAG_PROVEN);
    CG_TEST_ASSERT(runner, finding->location.begin.line == 5);
    CG_TEST_ASSERT(runner, finding->has_related && finding->related.begin.line == 4);
    CG_TEST_ASSERT(runner, finding->expression != NULL && strcmp(finding->expression, "q") == 0);
    cg_diag_report_free(report);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* A use of the replacement result is not stale, and a program that frees
 * every allocation it makes produces no findings. */
static int test_clean_realloc_no_findings(cg_test_runner_t *runner) {
    ms_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL);
    cg_ir_stmt_t *stmt_alloc = alloc_assign(&env, var_p, "malloc", 2);
    cg_ir_stmt_t *stmt_realloc = realloc_assign(&env, var_p, 3);
    cg_ir_stmt_t *stmt_use = deref_assign(&env, var_p, 4);
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_p, 5), 5);
    cg_ir_stmt_t *body[4] = {stmt_alloc, stmt_realloc, stmt_use, stmt_free};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_realloc != NULL && stmt_use != NULL &&
                               stmt_free != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 4, 2)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    ms_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_diag_report_t *report = cg_memory_safety_scan(chain.ownership);
    CG_TEST_ASSERT(runner, report != NULL && report->finding_count == 0);
    cg_diag_report_free(report);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `p = malloc; *p = 1;` — the resource may still be allocated at the
 * function's exit: a likely leak, bounded at Potential by may-allocation
 * and carrying the allocation site as its location. */
static int test_leak_at_exit(cg_test_runner_t *runner) {
    ms_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL);
    cg_ir_stmt_t *stmt_alloc = alloc_assign(&env, var_p, "malloc", 3);
    cg_ir_stmt_t *stmt_use = deref_assign(&env, var_p, 4);
    cg_ir_stmt_t *body[2] = {stmt_alloc, stmt_use};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_use != NULL &&
                               cg_ir_function_set_body(func, block_of(&env, body, 2, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    ms_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_diag_report_t *report = cg_memory_safety_scan(chain.ownership);
    CG_TEST_ASSERT(runner, report != NULL && report->finding_count == 1);
    if (report == NULL || report->finding_count != 1) {
        cg_diag_report_free(report);
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    const cg_diag_finding_t *finding = &report->findings[0];
    CG_TEST_ASSERT(runner, finding->kind == CG_DIAG_MEMORY_LEAK);
    CG_TEST_ASSERT(runner, finding->confidence == CG_DIAG_POTENTIAL);
    CG_TEST_ASSERT(runner, finding->severity == CG_DIAG_SEVERITY_WARNING);
    CG_TEST_ASSERT(runner, finding->category == CG_DIAG_CATEGORY_POTENTIAL_DEFECT);
    CG_TEST_ASSERT(runner, finding->location.begin.line == 3);
    cg_diag_report_free(report);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* A correct program: proper release, a conditional release covering both
 * branches, a forwarding wrapper freeing its parameter, a free(NULL), and
 * a use through a pointer reassigned after the original release. None of
 * these produces a finding. */
static int test_clean_program_no_findings(cg_test_runner_t *runner) {
    ms_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));

    /* Proper malloc/use/free. */
    cg_ir_function_t *func_basic = add_function(&env, "basic", true);
    cg_ir_variable_t *ptr_basic = add_local(&env, func_basic, "p", env.ptr_type, 2);
    cg_ir_stmt_t *basic_alloc = alloc_assign(&env, ptr_basic, "malloc", 3);
    cg_ir_stmt_t *basic_use = deref_assign(&env, ptr_basic, 4);
    cg_ir_stmt_t *basic_free = free_stmt(&env, var_ref(&env, ptr_basic, 5), 5);
    cg_ir_stmt_t *basic_body[3] = {basic_alloc, basic_use, basic_free};
    CG_TEST_ASSERT(runner,
                   func_basic != NULL && ptr_basic != NULL && basic_alloc != NULL &&
                       basic_use != NULL && basic_free != NULL &&
                       cg_ir_function_set_body(func_basic, block_of(&env, basic_body, 3, 3)));

    /* A conditional release with both branches freeing. */
    cg_ir_function_t *func_cond = add_function(&env, "cond", true);
    cg_ir_variable_t *ptr_cond = add_local(&env, func_cond, "p", env.ptr_type, 2);
    cg_ir_variable_t *cond_var = add_local(&env, func_cond, "c", env.int_type, 2);
    cg_ir_stmt_t *cond_alloc = alloc_assign(&env, ptr_cond, "malloc", 3);
    cg_ir_stmt_t *cond_free_then = free_stmt(&env, var_ref(&env, ptr_cond, 4), 4);
    cg_ir_stmt_t *cond_free_else = free_stmt(&env, var_ref(&env, ptr_cond, 5), 5);
    cg_ir_stmt_t *cond_then[1] = {cond_free_then};
    cg_ir_stmt_t *cond_else[1] = {cond_free_else};
    cg_ir_stmt_t *cond_if =
        cond_free_then != NULL && cond_free_else != NULL
            ? cg_ir_stmt_if(env.module, var_ref(&env, cond_var, 4), block_of(&env, cond_then, 1, 4),
                            block_of(&env, cond_else, 1, 5), span_on_line(4))
            : NULL;
    cg_ir_stmt_t *cond_body[2] = {cond_alloc, cond_if};
    CG_TEST_ASSERT(runner, func_cond != NULL && ptr_cond != NULL && cond_var != NULL &&
                               cond_alloc != NULL && cond_free_then != NULL &&
                               cond_free_else != NULL && cond_if != NULL &&
                               cg_ir_function_set_body(func_cond, block_of(&env, cond_body, 2, 3)));

    /* A forwarding wrapper freeing its parameter (no modeled value). */
    cg_ir_function_t *func_wrap = add_function(&env, "wrap", true);
    cg_ir_variable_t *param_wrap = add_param(&env, func_wrap, "q", env.ptr_type, 2);
    cg_ir_stmt_t *wrap_free = free_stmt(&env, var_ref(&env, param_wrap, 3), 3);
    cg_ir_stmt_t *wrap_body[1] = {wrap_free};
    CG_TEST_ASSERT(runner, func_wrap != NULL && param_wrap != NULL && wrap_free != NULL &&
                               cg_ir_function_set_body(func_wrap, block_of(&env, wrap_body, 1, 3)));

    /* free(NULL) — a valid no-op contributing no effect. */
    cg_ir_function_t *func_null = add_function(&env, "null_free", true);
    cg_ir_stmt_t *null_free_stmt = free_null_stmt(&env, 3);
    cg_ir_stmt_t *null_body[1] = {null_free_stmt};
    CG_TEST_ASSERT(runner, func_null != NULL && null_free_stmt != NULL &&
                               cg_ir_function_set_body(func_null, block_of(&env, null_body, 1, 3)));

    /* A use through a pointer reassigned after the original release. The
     * exit-state set of the reassigned pointer holds the other resource,
     * which is released later in the block. */
    cg_ir_function_t *func_reassign = add_function(&env, "reassign", true);
    cg_ir_variable_t *ptr_a = add_local(&env, func_reassign, "p", env.ptr_type, 2);
    cg_ir_variable_t *ptr_b = add_local(&env, func_reassign, "q", env.ptr_type, 2);
    cg_ir_stmt_t *reassign_alloc_a = alloc_assign(&env, ptr_a, "malloc", 3);
    cg_ir_stmt_t *reassign_alloc_b = alloc_assign(&env, ptr_b, "malloc", 4);
    cg_ir_stmt_t *reassign_free_a = free_stmt(&env, var_ref(&env, ptr_a, 5), 5);
    cg_ir_expr_t *reassign_value = var_ref(&env, ptr_b, 6);
    cg_ir_expr_t *reassign_target = var_ref(&env, ptr_a, 6);
    cg_ir_stmt_t *reassign_stmt =
        reassign_value != NULL && reassign_target != NULL
            ? cg_ir_stmt_assign(env.module, reassign_target, reassign_value, span_on_line(6))
            : NULL;
    cg_ir_stmt_t *reassign_use = deref_assign(&env, ptr_a, 7);
    cg_ir_stmt_t *reassign_free_b = free_stmt(&env, var_ref(&env, ptr_b, 8), 8);
    cg_ir_stmt_t *reassign_body[6] = {
        reassign_alloc_a, reassign_alloc_b, reassign_free_a,
        reassign_stmt,    reassign_use,     reassign_free_b,
    };
    CG_TEST_ASSERT(runner,
                   func_reassign != NULL && ptr_a != NULL && ptr_b != NULL &&
                       reassign_alloc_a != NULL && reassign_alloc_b != NULL &&
                       reassign_free_a != NULL && reassign_stmt != NULL && reassign_use != NULL &&
                       reassign_free_b != NULL &&
                       cg_ir_function_set_body(func_reassign, block_of(&env, reassign_body, 6, 3)));

    CG_TEST_ASSERT(runner, env_add_cfg(&env, func_basic) && env_add_cfg(&env, func_cond) &&
                               env_add_cfg(&env, func_wrap) && env_add_cfg(&env, func_null) &&
                               env_add_cfg(&env, func_reassign));

    ms_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_diag_report_t *report = cg_memory_safety_scan(chain.ownership);
    CG_TEST_ASSERT(runner, report != NULL && report->finding_count == 0);
    cg_diag_report_free(report);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* The explanation renders the classification tags, the resource identity
 * with its fact-based ownership explanation, the source locations, and a
 * suggested correction. */
static int test_explain_renders(cg_test_runner_t *runner) {
    ms_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL);
    cg_ir_stmt_t *stmt_alloc = alloc_assign(&env, var_p, "malloc", 3);
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_p, 4), 4);
    cg_ir_stmt_t *stmt_use = deref_assign(&env, var_p, 5);
    cg_ir_stmt_t *body[3] = {stmt_alloc, stmt_free, stmt_use};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_free != NULL && stmt_use != NULL &&
                               cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    ms_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_diag_report_t *report = cg_memory_safety_scan(chain.ownership);
    CG_TEST_ASSERT(runner, report != NULL && report->finding_count == 1);
    if (report == NULL || report->finding_count != 1) {
        cg_diag_report_free(report);
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    char *explain = cg_diag_explain(report, 0);
    CG_TEST_ASSERT(runner, explain != NULL);
    if (explain == NULL) {
        cg_diag_report_free(report);
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "CGRD-USE-AFTER-FREE");
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "Severity: Error");
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "Confidence: Proven under model");
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "Category: Native memory-safety defect");
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "Resource: R0 (malloc at line 3)");
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "Release:");
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "Use:");
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "Suggested correction:");
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "released by free at line 4");
    free(explain);
    cg_diag_report_free(report);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* Two scans of one solution produce identical findings (deterministic
 * emission order). */
static int test_determinism(cg_test_runner_t *runner) {
    ms_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_c = add_local(&env, func, "c", env.int_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL && var_c != NULL);
    cg_ir_stmt_t *stmt_alloc = alloc_assign(&env, var_p, "malloc", 3);
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_p, 4), 4);
    cg_ir_stmt_t *then_body[1] = {stmt_free};
    cg_ir_stmt_t *stmt_if = stmt_free != NULL ? if_stmt(&env, var_ref(&env, var_c, 4),
                                                        block_of(&env, then_body, 1, 4), 4)
                                              : NULL;
    cg_ir_stmt_t *stmt_use = deref_assign(&env, var_p, 5);
    cg_ir_stmt_t *stmt_free2 = free_stmt(&env, var_ref(&env, var_p, 6), 6);
    cg_ir_stmt_t *body[4] = {stmt_alloc, stmt_if, stmt_use, stmt_free2};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_if != NULL && stmt_use != NULL &&
                               stmt_free2 != NULL &&
                               cg_ir_function_set_body(func, block_of(&env, body, 4, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    ms_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_diag_report_t *first = cg_memory_safety_scan(chain.ownership);
    cg_diag_report_t *second = cg_memory_safety_scan(chain.ownership);
    CG_TEST_ASSERT(runner, first != NULL && second != NULL);
    if (first == NULL || second == NULL) {
        cg_diag_report_free(first);
        cg_diag_report_free(second);
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    bool equal = first->finding_count == second->finding_count && first->finding_count > 0;
    for (size_t idx = 0; equal && idx < first->finding_count; idx++) {
        const cg_diag_finding_t *left = &first->findings[idx];
        const cg_diag_finding_t *right = &second->findings[idx];
        equal = left->kind == right->kind && left->confidence == right->confidence &&
                left->category == right->category && left->severity == right->severity &&
                left->resource == right->resource && left->function == right->function &&
                left->block == right->block &&
                left->location.begin.line == right->location.begin.line &&
                left->has_related == right->has_related &&
                (!left->has_related || left->related.begin.line == right->related.begin.line) &&
                ((left->expression == NULL) == (right->expression == NULL)) &&
                (left->expression == NULL || right->expression == NULL ||
                 strcmp(left->expression, right->expression) == 0);
    }
    CG_TEST_ASSERT(runner, equal);
    cg_diag_report_free(first);
    cg_diag_report_free(second);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};

    CG_TEST_RUN(&runner, test_invalid_input);
    CG_TEST_RUN(&runner, test_uaf_same_block_proven);
    CG_TEST_RUN(&runner, test_uaf_cross_block_potential);
    CG_TEST_RUN(&runner, test_double_free_same_block_proven);
    CG_TEST_RUN(&runner, test_double_free_cross_block_potential);
    CG_TEST_RUN(&runner, test_invalid_free_stack);
    CG_TEST_RUN(&runner, test_invalid_free_literal);
    CG_TEST_RUN(&runner, test_release_after_realloc_proven);
    CG_TEST_RUN(&runner, test_stale_use_after_realloc_proven);
    CG_TEST_RUN(&runner, test_clean_realloc_no_findings);
    CG_TEST_RUN(&runner, test_leak_at_exit);
    CG_TEST_RUN(&runner, test_clean_program_no_findings);
    CG_TEST_RUN(&runner, test_explain_renders);
    CG_TEST_RUN(&runner, test_determinism);

    (void)printf("unit_memory_safety: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}
// NOLINTEND(readability-function-cognitive-complexity)