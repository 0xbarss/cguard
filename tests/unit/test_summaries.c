#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/config.h"
#include "cguard/contracts.h"
#include "cguard/diagnostic.h"
#include "cguard/escape.h"
#include "cguard/ir.h"
#include "cguard/memory_safety.h"
#include "cguard/ownership.h"
#include "cguard/summaries.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Function-summary tests over hand-built IR modules with per-function CFGs.
 * The contract under test is documented in cguard/summaries.h: parameter
 * release/read behavior and return ownership are inferred from the body (a
 * release on a may-hold-incoming variable, an alias copy, an allocation
 * flowing to a return), consumption forwards through call chains in
 * callee-first order, and the memory-safety scan consumes the summaries to
 * unlink cross-function leaks and to report cross-function use-after-free.
 *
 * Test bodies are flat, assert-dense sequences by design; the cognitive
 * complexity they carry comes from CG_TEST_ASSERT/CG_TEST_RUN expansions,
 * so the check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

/* Tests build at most a handful of functions; a fixed CFG array keeps the
 * environment stack-owned. */
#define SUM_ENV_CFG_CAPACITY 8

typedef struct sum_env {
    cg_ir_module_t *module;
    const cg_ir_type_t *int_type;
    const cg_ir_type_t *ptr_type;
    const cg_ir_type_t *fn_type;
    /* One CFG per module function, indexed like the functions. */
    cg_cfg_t *cfgs[SUM_ENV_CFG_CAPACITY];
    size_t cfg_count;
    /* The solved chain (built by env_solve). */
    cg_pt_flow_solution_t *points_to;
    cg_resource_solution_t *resources;
    cg_own_solution_t *ownership;
    cg_sum_solution_t *summaries;
    /* Borrowed user contract registry env_solve threads through the chain
     * (NULL = built-in models alone); owned by the test, not by the env. */
    const cg_contract_registry_t *contracts;
} sum_env_t;

static cg_ir_span_t span_on_line(unsigned int line) {
    cg_ir_span_t span;
    memset(&span, 0, sizeof(span));
    span.begin.line = line;
    span.end.line = line;
    span.end.column = 1;
    return span;
}

static bool env_init(sum_env_t *env) {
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
static bool env_add_cfg(sum_env_t *env, cg_ir_function_t *func) {
    if (env->cfg_count >= SUM_ENV_CFG_CAPACITY) {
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
static const cg_cfg_t *const *env_cfg_view(const sum_env_t *env) {
    return (const cg_cfg_t *const *)env->cfgs;
}

static void env_free(sum_env_t *env) {
    cg_sum_solution_free(env->summaries);
    env->summaries = NULL;
    cg_own_solution_free(env->ownership);
    env->ownership = NULL;
    cg_resource_solution_free(env->resources);
    env->resources = NULL;
    cg_pt_flow_solution_free(env->points_to);
    env->points_to = NULL;
    for (size_t idx = 0; idx < env->cfg_count; idx++) {
        cg_cfg_free(env->cfgs[idx]);
        env->cfgs[idx] = NULL;
    }
    env->cfg_count = 0;
    cg_ir_module_free(env->module);
    env->module = NULL;
}

/* Builds the analysis chain over the current functions: flow points-to,
 * resources, ownership, summaries. */
static bool env_solve(sum_env_t *env) {
    env->points_to =
        cg_pt_solve_flow(env->module, env_cfg_view(env), env->cfg_count, env->contracts);
    if (env->points_to == NULL) {
        return false;
    }
    env->resources = cg_resource_solve(env->points_to, env->contracts);
    if (env->resources == NULL) {
        return false;
    }
    env->ownership = cg_own_solve(env->resources);
    if (env->ownership == NULL) {
        return false;
    }
    env->summaries = cg_sum_solve(env->module, env_cfg_view(env), env->cfg_count, env->resources,
                                  env->contracts);
    return env->summaries != NULL;
}

static cg_ir_function_t *add_function(sum_env_t *env, const char *name, bool has_body) {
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

static cg_ir_variable_t *add_local(sum_env_t *env, cg_ir_function_t *func, const char *name,
                                   const cg_ir_type_t *type, unsigned int line) {
    cg_ir_variable_t *var = cg_ir_variable_new(env->module, name, type, span_on_line(line));
    if (var == NULL || !cg_ir_function_add_local(func, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_variable_t *add_param(sum_env_t *env, cg_ir_function_t *func, const char *name,
                                   const cg_ir_type_t *type, unsigned int line) {
    cg_ir_variable_t *var = cg_ir_variable_new(env->module, name, type, span_on_line(line));
    if (var == NULL || !cg_ir_function_add_param(func, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_expr_t *var_ref(sum_env_t *env, const cg_ir_variable_t *var, unsigned int line) {
    return cg_ir_expr_var_ref(env->module, var, span_on_line(line));
}

static cg_ir_expr_t *int_const(sum_env_t *env, int64_t value, unsigned int line) {
    return cg_ir_expr_const_int(env->module, value, env->int_type, span_on_line(line));
}

static cg_ir_expr_t *call_fn(sum_env_t *env, const char *name, cg_ir_expr_t *const *args,
                             size_t arg_count, unsigned int line) {
    cg_ir_expr_t *callee = cg_ir_expr_func_ref(env->module, name, NULL, span_on_line(line));
    if (callee == NULL) {
        return NULL;
    }
    return cg_ir_expr_call(env->module, callee, args, arg_count, span_on_line(line));
}

/* A one-argument allocation call (the size argument is a placeholder);
 * NULL when the IR builders fail. */
static cg_ir_expr_t *alloc_call(sum_env_t *env, unsigned int line) {
    cg_ir_expr_t *size = int_const(env, 10, line);
    if (size == NULL) {
        return NULL;
    }
    cg_ir_expr_t *args[1] = {size};
    return call_fn(env, "malloc", args, 1, line);
}

/* `free(arg)` as an expression statement. */
static cg_ir_stmt_t *free_stmt(sum_env_t *env, cg_ir_expr_t *arg, unsigned int line) {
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

/* `name(arg)` as an expression statement. */
static cg_ir_stmt_t *call_stmt(sum_env_t *env, const char *name, cg_ir_expr_t *arg,
                               unsigned int line) {
    if (arg == NULL) {
        return NULL;
    }
    cg_ir_expr_t *args[1] = {arg};
    cg_ir_expr_t *call = call_fn(env, name, args, 1, line);
    if (call == NULL) {
        return NULL;
    }
    return cg_ir_stmt_expr(env->module, call, span_on_line(line));
}

/* `p = malloc(10);` as a statement. */
static cg_ir_stmt_t *alloc_assign(sum_env_t *env, cg_ir_variable_t *var_p, unsigned int line) {
    cg_ir_expr_t *alloc = alloc_call(env, line);
    if (alloc == NULL) {
        return NULL;
    }
    return cg_ir_stmt_assign(env->module, var_ref(env, var_p, line), alloc, span_on_line(line));
}

/* `*p = 1;` as a statement (a dereference use of `p`). */
static cg_ir_stmt_t *deref_assign(sum_env_t *env, cg_ir_variable_t *var_p, unsigned int line) {
    cg_ir_expr_t *deref =
        cg_ir_expr_deref(env->module, var_ref(env, var_p, line), span_on_line(line));
    if (deref == NULL) {
        return NULL;
    }
    return cg_ir_stmt_assign(env->module, deref, int_const(env, 1, line), span_on_line(line));
}

/* `return value;` as a statement. */
static cg_ir_stmt_t *return_stmt(sum_env_t *env, cg_ir_expr_t *value, unsigned int line) {
    return cg_ir_stmt_return(env->module, value, span_on_line(line));
}

static cg_ir_stmt_t *block_of(sum_env_t *env, cg_ir_stmt_t *const *stmts, size_t count,
                              unsigned int line) {
    return cg_ir_stmt_block(env->module, stmts, count, span_on_line(line));
}

/* `if (cond) then_branch;` (no else). */
static cg_ir_stmt_t *if_stmt(sum_env_t *env, cg_ir_expr_t *cond, cg_ir_stmt_t *then_branch,
                             unsigned int line) {
    return cg_ir_stmt_if(env->module, cond, then_branch, NULL, span_on_line(line));
}

/* `while (cond) body;` */
static cg_ir_stmt_t *while_stmt(sum_env_t *env, cg_ir_expr_t *cond, cg_ir_stmt_t *body,
                                unsigned int line) {
    return cg_ir_stmt_while(env->module, cond, body, span_on_line(line));
}

/* Sets the function body from a statement list and stores its CFG. */
static bool finish_function(sum_env_t *env, cg_ir_function_t *func, cg_ir_stmt_t *const *stmts,
                            size_t count, unsigned int line) {
    cg_ir_stmt_t *body = block_of(env, stmts, count, line);
    if (body == NULL || !cg_ir_function_set_body(func, body) || !env_add_cfg(env, func)) {
        return false;
    }
    return true;
}

/* --- Invalid input --- */

static int test_invalid_input(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* A minimal solved chain to test the structural rejections against. */
    cg_ir_function_t *first = add_function(&env, "first", true);
    cg_ir_function_t *second = add_function(&env, "second", true);
    CG_TEST_ASSERT(runner, first != NULL && second != NULL && env_add_cfg(&env, first) &&
                               env_add_cfg(&env, second));
    if (!env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(
        runner, cg_sum_solve(NULL, env_cfg_view(&env), env.cfg_count, env.resources, NULL) == NULL);
    CG_TEST_ASSERT(runner,
                   cg_sum_solve(env.module, NULL, env.cfg_count, env.resources, NULL) == NULL);
    CG_TEST_ASSERT(runner,
                   cg_sum_solve(env.module, env_cfg_view(&env), env.cfg_count, NULL, NULL) == NULL);
    /* A cfg_count mismatching the module function count is rejected. */
    CG_TEST_ASSERT(runner,
                   cg_sum_solve(env.module, env_cfg_view(&env), 1, env.resources, NULL) == NULL);
    /* Swapped CFG order: each CFG belongs to the other index's function. */
    const cg_cfg_t *const swapped[2] = {env.cfgs[1], env.cfgs[0]};
    CG_TEST_ASSERT(runner, cg_sum_solve(env.module, swapped, 2, env.resources, NULL) == NULL);
    env_free(&env);
    /* An empty module with a valid resource solution yields an empty
     * solution. */
    sum_env_t empty;
    if (!env_init(&empty)) {
        return 1;
    }
    empty.points_to = cg_pt_solve_flow(empty.module, NULL, 0, NULL);
    CG_TEST_ASSERT(runner, empty.points_to != NULL);
    if (empty.points_to == NULL) {
        env_free(&empty);
        return 1;
    }
    empty.resources = cg_resource_solve(empty.points_to, NULL);
    CG_TEST_ASSERT(runner, empty.resources != NULL);
    if (empty.resources == NULL) {
        env_free(&empty);
        return 1;
    }
    cg_sum_solution_t *none = cg_sum_solve(empty.module, NULL, 0, empty.resources, NULL);
    CG_TEST_ASSERT(runner, none != NULL && none->converged && none->summary_count == 0);
    cg_sum_solution_free(none);
    env_free(&empty);
    return 0;
}

/* --- Parameter release (direct) --- */

static int test_direct_release(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void destroy(void *p) { free(p); } */
    cg_ir_function_t *destroy = add_function(&env, "destroy", true);
    cg_ir_variable_t *param_p = add_param(&env, destroy, "p", env.ptr_type, 3);
    cg_ir_stmt_t *free_p = free_stmt(&env, var_ref(&env, param_p, 4), 4);
    CG_TEST_ASSERT(runner, destroy != NULL && param_p != NULL && free_p != NULL);
    cg_ir_stmt_t *body_stmts[1] = {free_p};
    if (!finish_function(&env, destroy, body_stmts, 1, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_param_releases(env.summaries, 0, 0));
    CG_TEST_ASSERT(runner, !cg_sum_param_reads(env.summaries, 0, 0));
    CG_TEST_ASSERT(runner, cg_sum_param_evidence_count(env.summaries, 0, 0) == 1);
    const cg_sum_evidence_t *evidence = cg_sum_param_evidence_at(env.summaries, 0, 0, 0);
    CG_TEST_ASSERT(runner, evidence != NULL && evidence->kind == CG_SUM_EVIDENCE_RELEASED &&
                               evidence->site.begin.line == 4);
    /* Out-of-range positions and parameters answer NULL/false. */
    CG_TEST_ASSERT(runner, cg_sum_param_evidence_at(env.summaries, 0, 0, 1) == NULL);
    CG_TEST_ASSERT(runner, !cg_sum_param_releases(env.summaries, 0, 1));
    CG_TEST_ASSERT(runner, cg_sum_at(env.summaries, 7) == NULL);
    env_free(&env);
    return 0;
}

/* --- Parameter release through an alias copy --- */

static int test_alias_release(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void d2(void *p) { void *q = p; free(q); } */
    cg_ir_function_t *func = add_function(&env, "d2", true);
    cg_ir_variable_t *param_p = add_param(&env, func, "p", env.ptr_type, 3);
    cg_ir_variable_t *local_q = add_local(&env, func, "q", env.ptr_type, 4);
    CG_TEST_ASSERT(runner, func != NULL && param_p != NULL && local_q != NULL);
    cg_ir_expr_t *copy = var_ref(&env, param_p, 4);
    cg_ir_stmt_t *copy_stmt =
        cg_ir_stmt_assign(env.module, var_ref(&env, local_q, 4), copy, span_on_line(4));
    cg_ir_stmt_t *free_q = free_stmt(&env, var_ref(&env, local_q, 5), 5);
    CG_TEST_ASSERT(runner, copy_stmt != NULL && free_q != NULL);
    cg_ir_stmt_t *body_stmts[2] = {copy_stmt, free_q};
    if (!finish_function(&env, func, body_stmts, 2, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_param_releases(env.summaries, 0, 0));
    env_free(&env);
    return 0;
}

/* --- A reassignment kills the incoming value --- */

static int test_reassign_kills_incoming(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void k(void *p) { p = malloc(10); free(p); } */
    cg_ir_function_t *func = add_function(&env, "k", true);
    cg_ir_variable_t *param_p = add_param(&env, func, "p", env.ptr_type, 3);
    CG_TEST_ASSERT(runner, func != NULL && param_p != NULL);
    cg_ir_stmt_t *alloc = alloc_assign(&env, param_p, 4);
    cg_ir_stmt_t *free_p = free_stmt(&env, var_ref(&env, param_p, 5), 5);
    CG_TEST_ASSERT(runner, alloc != NULL && free_p != NULL);
    cg_ir_stmt_t *body_stmts[2] = {alloc, free_p};
    if (!finish_function(&env, func, body_stmts, 2, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    /* The free acts on the function's own allocation, not the incoming one. */
    CG_TEST_ASSERT(runner, !cg_sum_param_releases(env.summaries, 0, 0));
    env_free(&env);
    return 0;
}

/* --- Conditional and loop releases (may semantics) --- */

static int test_conditional_release(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void c(void *p, int flag) { if (flag) free(p); } */
    cg_ir_function_t *func = add_function(&env, "c", true);
    cg_ir_variable_t *param_p = add_param(&env, func, "p", env.ptr_type, 3);
    cg_ir_variable_t *param_flag = add_param(&env, func, "flag", env.int_type, 3);
    cg_ir_stmt_t *free_p = free_stmt(&env, var_ref(&env, param_p, 4), 4);
    CG_TEST_ASSERT(runner, func != NULL && param_p != NULL && param_flag != NULL && free_p != NULL);
    cg_ir_expr_t *cond = var_ref(&env, param_flag, 4);
    cg_ir_stmt_t *branch = if_stmt(&env, cond, free_p, 4);
    CG_TEST_ASSERT(runner, branch != NULL);
    cg_ir_stmt_t *body_stmts[1] = {branch};
    if (!finish_function(&env, func, body_stmts, 1, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_param_releases(env.summaries, 0, 0));
    env_free(&env);
    return 0;
}

static int test_loop_release(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void l(void *p, int n) { while (n) free(p); } */
    cg_ir_function_t *func = add_function(&env, "l", true);
    cg_ir_variable_t *param_p = add_param(&env, func, "p", env.ptr_type, 3);
    cg_ir_variable_t *param_n = add_param(&env, func, "n", env.int_type, 3);
    cg_ir_stmt_t *free_p = free_stmt(&env, var_ref(&env, param_p, 4), 4);
    CG_TEST_ASSERT(runner, func != NULL && param_p != NULL && param_n != NULL && free_p != NULL);
    cg_ir_expr_t *cond = var_ref(&env, param_n, 4);
    cg_ir_stmt_t *loop_body[1] = {free_p};
    cg_ir_stmt_t *body = block_of(&env, loop_body, 1, 4);
    cg_ir_stmt_t *loop = while_stmt(&env, cond, body, 4);
    CG_TEST_ASSERT(runner, body != NULL && loop != NULL);
    cg_ir_stmt_t *body_stmts[1] = {loop};
    if (!finish_function(&env, func, body_stmts, 1, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_param_releases(env.summaries, 0, 0));
    env_free(&env);
    return 0;
}

/* --- Read behavior (a borrowed parameter) --- */

static int test_read_borrow(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void r(void *p) { *p = 1; } */
    cg_ir_function_t *func = add_function(&env, "r", true);
    cg_ir_variable_t *param_p = add_param(&env, func, "p", env.ptr_type, 3);
    cg_ir_stmt_t *use = deref_assign(&env, param_p, 4);
    CG_TEST_ASSERT(runner, func != NULL && param_p != NULL && use != NULL);
    cg_ir_stmt_t *body_stmts[1] = {use};
    if (!finish_function(&env, func, body_stmts, 1, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_param_reads(env.summaries, 0, 0));
    CG_TEST_ASSERT(runner, !cg_sum_param_releases(env.summaries, 0, 0));
    const cg_sum_evidence_t *evidence = cg_sum_param_evidence_at(env.summaries, 0, 0, 0);
    CG_TEST_ASSERT(runner, evidence != NULL && evidence->kind == CG_SUM_EVIDENCE_READ &&
                               evidence->site.begin.line == 4);
    env_free(&env);
    return 0;
}

/* --- Multiple parameters keep their identities --- */

static int test_multi_param(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void d(void *a, void *b) { free(a); } */
    cg_ir_function_t *func = add_function(&env, "d", true);
    cg_ir_variable_t *param_a = add_param(&env, func, "a", env.ptr_type, 3);
    cg_ir_variable_t *param_b = add_param(&env, func, "b", env.ptr_type, 3);
    cg_ir_stmt_t *free_a = free_stmt(&env, var_ref(&env, param_a, 4), 4);
    CG_TEST_ASSERT(runner, func != NULL && param_a != NULL && param_b != NULL && free_a != NULL);
    cg_ir_stmt_t *body_stmts[1] = {free_a};
    if (!finish_function(&env, func, body_stmts, 1, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_param_releases(env.summaries, 0, 0));
    CG_TEST_ASSERT(runner, !cg_sum_param_releases(env.summaries, 0, 1));
    env_free(&env);
    return 0;
}

/* --- Owned returns --- */

static int test_owned_return(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void *create(void) { return malloc(10); } */
    cg_ir_function_t *func = add_function(&env, "create", true);
    cg_ir_expr_t *alloc = alloc_call(&env, 4);
    cg_ir_stmt_t *ret = return_stmt(&env, alloc, 4);
    CG_TEST_ASSERT(runner, func != NULL && alloc != NULL && ret != NULL);
    cg_ir_stmt_t *body_stmts[1] = {ret};
    if (!finish_function(&env, func, body_stmts, 1, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_returns_owned(env.summaries, 0));
    CG_TEST_ASSERT(runner, cg_sum_return_count(env.summaries, 0) == 1);
    const cg_sum_return_t *entry = cg_sum_return_at(env.summaries, 0, 0);
    /* A direct `return malloc(...)` carries no resource identity (the
     * points-to engine models value-position allocations only): the return
     * is owned, and no named resource escapes. */
    CG_TEST_ASSERT(runner, entry != NULL && !entry->via_callee &&
                               entry->resource == CG_SUM_NO_RESOURCE &&
                               entry->callee == CG_SUM_NO_FUNCTION && entry->site.begin.line == 4);
    CG_TEST_ASSERT(runner, !cg_sum_escapes(env.summaries, 0, 0));
    env_free(&env);
    return 0;
}

/* --- Owned return through a local copy (declaration form) --- */

static int test_owned_return_copy(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void *c2(void) { void *p = malloc(10); return p; } */
    cg_ir_function_t *func = add_function(&env, "c2", true);
    cg_ir_variable_t *local_p = add_local(&env, func, "p", env.ptr_type, 4);
    CG_TEST_ASSERT(runner, func != NULL && local_p != NULL);
    cg_ir_expr_t *alloc = alloc_call(&env, 4);
    CG_TEST_ASSERT(runner, alloc != NULL);
    cg_ir_expr_t *init = alloc;
    CG_TEST_ASSERT(runner, cg_ir_variable_set_initializer(local_p, init));
    cg_ir_stmt_t *decl = cg_ir_stmt_decl(env.module, local_p, span_on_line(4));
    cg_ir_stmt_t *ret = return_stmt(&env, var_ref(&env, local_p, 5), 5);
    CG_TEST_ASSERT(runner, decl != NULL && ret != NULL);
    cg_ir_stmt_t *body_stmts[2] = {decl, ret};
    if (!finish_function(&env, func, body_stmts, 2, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_returns_owned(env.summaries, 0));
    CG_TEST_ASSERT(runner, cg_sum_escapes(env.summaries, 0, 0));
    env_free(&env);
    return 0;
}

/* --- A borrowed return is not owned --- */

static int test_borrowed_return_not_owned(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void *id(void *p) { return p; } */
    cg_ir_function_t *func = add_function(&env, "id", true);
    cg_ir_variable_t *param_p = add_param(&env, func, "p", env.ptr_type, 3);
    cg_ir_stmt_t *ret = return_stmt(&env, var_ref(&env, param_p, 4), 4);
    CG_TEST_ASSERT(runner, func != NULL && param_p != NULL && ret != NULL);
    cg_ir_stmt_t *body_stmts[1] = {ret};
    if (!finish_function(&env, func, body_stmts, 1, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, !cg_sum_returns_owned(env.summaries, 0));
    CG_TEST_ASSERT(runner, cg_sum_return_count(env.summaries, 0) == 0);
    env_free(&env);
    return 0;
}

/* --- Consumption forwarding through a call ---
 *
 * The forwarder is declared before the consumer, so module order is
 * caller-first: only the callee-first processing order makes the forwarding
 * fact visible. */

static int test_forwarded_consumption(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void f(void *p) { destroy(p); } */
    cg_ir_function_t *forwarder = add_function(&env, "f", true);
    cg_ir_variable_t *forwarder_p = add_param(&env, forwarder, "p", env.ptr_type, 6);
    cg_ir_stmt_t *forward_call = call_stmt(&env, "destroy", var_ref(&env, forwarder_p, 7), 7);
    cg_ir_stmt_t *forwarder_body[1] = {forward_call};
    CG_TEST_ASSERT(runner, forwarder != NULL && forwarder_p != NULL && forward_call != NULL);
    if (!finish_function(&env, forwarder, forwarder_body, 1, 6)) {
        env_free(&env);
        return 1;
    }
    /* void destroy(void *p) { free(p); } */
    cg_ir_function_t *destroy = add_function(&env, "destroy", true);
    cg_ir_variable_t *destroy_p = add_param(&env, destroy, "p", env.ptr_type, 3);
    cg_ir_stmt_t *free_p = free_stmt(&env, var_ref(&env, destroy_p, 4), 4);
    cg_ir_stmt_t *destroy_body[1] = {free_p};
    CG_TEST_ASSERT(runner, destroy != NULL && destroy_p != NULL && free_p != NULL);
    if (!finish_function(&env, destroy, destroy_body, 1, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    /* The forwarder's parameter is released through the call (the consumer
     * is processed first despite the declaration order). */
    CG_TEST_ASSERT(runner, cg_sum_param_releases(env.summaries, 0, 0));
    const cg_sum_evidence_t *evidence = cg_sum_param_evidence_at(env.summaries, 0, 0, 0);
    CG_TEST_ASSERT(runner, evidence != NULL && evidence->kind == CG_SUM_EVIDENCE_FORWARDED &&
                               evidence->callee == 1 && evidence->site.begin.line == 7);
    env_free(&env);
    return 0;
}

/* --- Transitive owned return through a call --- */

static int test_chain_return(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* The caller is declared before the factory, so module order is
     * caller-first: only the callee-first processing order makes the
     * propagated return visible. */
    /* void *dup(void) { return create(); } */
    cg_ir_function_t *dup = add_function(&env, "dup", true);
    cg_ir_expr_t *create_call = call_fn(&env, "create", NULL, 0, 7);
    cg_ir_stmt_t *dup_ret = return_stmt(&env, create_call, 7);
    cg_ir_stmt_t *dup_body[1] = {dup_ret};
    CG_TEST_ASSERT(runner, dup != NULL && create_call != NULL && dup_ret != NULL);
    if (!finish_function(&env, dup, dup_body, 1, 6)) {
        env_free(&env);
        return 1;
    }
    /* void *create(void) { return malloc(10); } */
    cg_ir_function_t *create = add_function(&env, "create", true);
    cg_ir_expr_t *alloc = alloc_call(&env, 4);
    cg_ir_stmt_t *create_ret = return_stmt(&env, alloc, 4);
    cg_ir_stmt_t *create_body[1] = {create_ret};
    CG_TEST_ASSERT(runner, create != NULL && alloc != NULL && create_ret != NULL);
    if (!finish_function(&env, create, create_body, 1, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_returns_owned(env.summaries, 0));
    CG_TEST_ASSERT(runner, cg_sum_returns_owned(env.summaries, 1));
    const cg_sum_return_t *entry = cg_sum_return_at(env.summaries, 0, 0);
    CG_TEST_ASSERT(runner, entry != NULL && entry->via_callee && entry->callee == 1 &&
                               entry->resource == CG_SUM_NO_RESOURCE &&
                               entry->site.begin.line == 7);
    env_free(&env);
    return 0;
}

/* --- A call to a name the module does not define consumes nothing and
 * records its uncertainty --- */

static int test_external_call_no_consume(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void e(void *p) { not_in_module(p); } */
    cg_ir_function_t *func = add_function(&env, "e", true);
    cg_ir_variable_t *param_p = add_param(&env, func, "p", env.ptr_type, 3);
    cg_ir_stmt_t *external = call_stmt(&env, "not_in_module", var_ref(&env, param_p, 4), 4);
    CG_TEST_ASSERT(runner, func != NULL && param_p != NULL && external != NULL);
    cg_ir_stmt_t *body_stmts[1] = {external};
    if (!finish_function(&env, func, body_stmts, 1, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, !cg_sum_param_releases(env.summaries, 0, 0));
    /* The parameter argument is not an own resource: no escape. */
    CG_TEST_ASSERT(runner, cg_sum_escape_count(env.summaries, 0) == 0);
    /* The call site records explicit uncertainty: an external direct call. */
    CG_TEST_ASSERT(runner, cg_sum_unresolved_call_count(env.summaries, 0) == 1);
    const cg_sum_unresolved_call_t *unresolved = cg_sum_unresolved_call_at(env.summaries, 0, 0);
    CG_TEST_ASSERT(runner, unresolved != NULL && unresolved->callee_name != NULL &&
                               strcmp(unresolved->callee_name, "not_in_module") == 0 &&
                               !unresolved->indirect);
    env_free(&env);
    return 0;
}

/* --- Call-site consumption linkage --- */

static int test_call_release_linkage(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* The caller is declared before the consumer, so module order is
     * caller-first: only the callee-first processing order makes the
     * linkage visible. */
    /* void owner(void) { void *p = malloc(10); destroy(p); } */
    cg_ir_function_t *owner = add_function(&env, "owner", true);
    cg_ir_variable_t *owner_p = add_local(&env, owner, "p", env.ptr_type, 7);
    cg_ir_stmt_t *alloc = alloc_assign(&env, owner_p, 7);
    cg_ir_stmt_t *destroy_call = call_stmt(&env, "destroy", var_ref(&env, owner_p, 8), 8);
    cg_ir_stmt_t *owner_body[2] = {alloc, destroy_call};
    CG_TEST_ASSERT(runner,
                   owner != NULL && owner_p != NULL && alloc != NULL && destroy_call != NULL);
    if (!finish_function(&env, owner, owner_body, 2, 6)) {
        env_free(&env);
        return 1;
    }
    /* void destroy(void *p) { free(p); } */
    cg_ir_function_t *destroy = add_function(&env, "destroy", true);
    cg_ir_variable_t *destroy_p = add_param(&env, destroy, "p", env.ptr_type, 3);
    cg_ir_stmt_t *free_p = free_stmt(&env, var_ref(&env, destroy_p, 4), 4);
    cg_ir_stmt_t *destroy_body[1] = {free_p};
    CG_TEST_ASSERT(runner, destroy != NULL && destroy_p != NULL && free_p != NULL);
    if (!finish_function(&env, destroy, destroy_body, 1, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_release_count(env.summaries, 0) == 1);
    const cg_sum_release_t *release = cg_sum_release_at(env.summaries, 0, 0);
    CG_TEST_ASSERT(runner, release != NULL && release->callee == 1 && release->argument == 0 &&
                               release->resource == 0 && release->site.begin.line == 8);
    const cg_cfg_t *cfg = env.cfgs[0];
    CG_TEST_ASSERT(runner, release->block < cfg->block_count &&
                               release->stmt < cfg->blocks[release->block].stmt_count);
    env_free(&env);
    return 0;
}

/* True when the parameter's evidence contains an entry of `kind` at `line`
 * (and with `callee`, unless CG_SUM_NO_FUNCTION means "don't care"). The
 * evidence order across blocks follows the solver's worklist, so the checks
 * stay position-agnostic. */
static bool has_param_evidence(const cg_sum_solution_t *summaries, size_t function, size_t param,
                               cg_sum_evidence_kind_t kind, size_t callee, unsigned int line) {
    size_t count = cg_sum_param_evidence_count(summaries, function, param);
    for (size_t pos = 0; pos < count; pos++) {
        const cg_sum_evidence_t *evidence =
            cg_sum_param_evidence_at(summaries, function, param, pos);
        if (evidence == NULL || evidence->kind != kind || evidence->site.begin.line != line) {
            continue;
        }
        if (callee != CG_SUM_NO_FUNCTION && evidence->callee != callee) {
            continue;
        }
        return true;
    }
    return false;
}

/* --- Library models: the built-in contracts make the common standard
 * library calls first-class instead of unmodeled boundaries --- */

/* void *make_name(void) { void *p = strdup("x"); return p; } — the strdup
 * result carries a resource (the contract's owned return), so the return is
 * owned through it. */
static int test_strdup_owned_return(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    cg_ir_function_t *func = add_function(&env, "make_name", true);
    cg_ir_variable_t *local_p = add_local(&env, func, "p", env.ptr_type, 3);
    cg_ir_expr_t *strdup_args[1] = {int_const(&env, 0, 4)};
    cg_ir_expr_t *strdup_call = call_fn(&env, "strdup", strdup_args, 1, 4);
    cg_ir_stmt_t *strdup_assign =
        strdup_call != NULL
            ? cg_ir_stmt_assign(env.module, var_ref(&env, local_p, 4), strdup_call, span_on_line(4))
            : NULL;
    cg_ir_stmt_t *return_p = return_stmt(&env, var_ref(&env, local_p, 5), 5);
    CG_TEST_ASSERT(runner, func != NULL && local_p != NULL && strdup_call != NULL &&
                               strdup_assign != NULL && return_p != NULL);
    cg_ir_stmt_t *body_stmts[2] = {strdup_assign, return_p};
    if (!finish_function(&env, func, body_stmts, 2, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_returns_owned(env.summaries, 0));
    CG_TEST_ASSERT(runner, cg_sum_return_count(env.summaries, 0) >= 1);
    env_free(&env);
    return 0;
}

/* void copy(void) { void *p = malloc(4); memcpy(p, p, 4); } — the borrowed
 * parameters keep the call from recording uncertainty and from escaping the
 * function's own resource. */
static int test_memcpy_borrow_no_escape(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    cg_ir_function_t *func = add_function(&env, "copy", true);
    cg_ir_variable_t *local_p = add_local(&env, func, "p", env.ptr_type, 3);
    cg_ir_stmt_t *alloc = alloc_assign(&env, local_p, 4);
    cg_ir_expr_t *args[3] = {
        var_ref(&env, local_p, 5),
        var_ref(&env, local_p, 5),
        int_const(&env, 4, 5),
    };
    cg_ir_expr_t *memcpy_call = call_fn(&env, "memcpy", args, 3, 5);
    cg_ir_stmt_t *memcpy_stmt =
        memcpy_call != NULL ? cg_ir_stmt_expr(env.module, memcpy_call, span_on_line(5)) : NULL;
    CG_TEST_ASSERT(runner, func != NULL && local_p != NULL && alloc != NULL &&
                               memcpy_call != NULL && memcpy_stmt != NULL);
    cg_ir_stmt_t *body_stmts[2] = {alloc, memcpy_stmt};
    if (!finish_function(&env, func, body_stmts, 2, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_escape_count(env.summaries, 0) == 0);
    CG_TEST_ASSERT(runner, cg_sum_unresolved_call_count(env.summaries, 0) == 0);
    env_free(&env);
    return 0;
}

/* void close_it(void *f) { fclose(f); } — the consumed parameter makes the
 * call a release primitive: the parameter is released through it. */
static int test_fclose_releases_param(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    cg_ir_function_t *func = add_function(&env, "close_it", true);
    cg_ir_variable_t *param_f = add_param(&env, func, "f", env.ptr_type, 3);
    cg_ir_stmt_t *fclose_stmt = call_stmt(&env, "fclose", var_ref(&env, param_f, 4), 4);
    CG_TEST_ASSERT(runner, func != NULL && param_f != NULL && fclose_stmt != NULL);
    cg_ir_stmt_t *body_stmts[1] = {fclose_stmt};
    if (!finish_function(&env, func, body_stmts, 1, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_param_releases(env.summaries, 0, 0));
    CG_TEST_ASSERT(runner, has_param_evidence(env.summaries, 0, 0, CG_SUM_EVIDENCE_RELEASED,
                                              CG_SUM_NO_FUNCTION, 4));
    env_free(&env);
    return 0;
}

/* Builds a registry from a configuration document; the document is freed
 * before the registry is returned (the registry owns its copies). */
static cg_contract_registry_t *registry_from_text(const char *text) {
    cg_config_t *config = cg_config_parse_string(text, NULL, NULL);
    if (config == NULL) {
        return NULL;
    }
    cg_contract_registry_t *registry = cg_contract_registry_from_config(config);
    cg_config_free(config);
    return registry;
}

/* void *make_thing(void) { void *p = my_alloc(); return p; } — a user
 * contract with an owned return makes the my_alloc result carry a resource,
 * so the return is owned through it (the user contract applies exactly like
 * the built-in models). */
static int test_user_allocator_owned_return(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    cg_contract_registry_t *registry =
        registry_from_text("[functions.my_alloc]\nreturn = \"owned\"\n");
    if (registry == NULL) {
        env_free(&env);
        return 1;
    }
    env.contracts = registry;
    cg_ir_function_t *func = add_function(&env, "make_thing", true);
    cg_ir_variable_t *local_p = add_local(&env, func, "p", env.ptr_type, 3);
    cg_ir_expr_t *alloc_args[1] = {int_const(&env, 4, 4)};
    cg_ir_expr_t *alloc_call = call_fn(&env, "my_alloc", alloc_args, 1, 4);
    cg_ir_stmt_t *alloc_assign =
        alloc_call != NULL
            ? cg_ir_stmt_assign(env.module, var_ref(&env, local_p, 4), alloc_call, span_on_line(4))
            : NULL;
    cg_ir_stmt_t *return_p = return_stmt(&env, var_ref(&env, local_p, 5), 5);
    CG_TEST_ASSERT(runner, func != NULL && local_p != NULL && alloc_call != NULL &&
                               alloc_assign != NULL && return_p != NULL);
    cg_ir_stmt_t *body_stmts[2] = {alloc_assign, return_p};
    if (!finish_function(&env, func, body_stmts, 2, 3) || !env_solve(&env)) {
        cg_contract_registry_free(registry);
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_returns_owned(env.summaries, 0));
    CG_TEST_ASSERT(runner, cg_sum_return_count(env.summaries, 0) >= 1);
    cg_contract_registry_free(registry);
    env_free(&env);
    return 0;
}

/* void drop_it(void *p) { my_free(p); } — a user contract with a consumed
 * parameter makes the my_free call a release primitive: the parameter is
 * released through it. */
static int test_user_release_consumes_param(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    cg_contract_registry_t *registry = registry_from_text(
        "[functions.my_free]\nparameters = [\n{ index = 0, behavior = \"consume\" }\n]\n");
    if (registry == NULL) {
        env_free(&env);
        return 1;
    }
    env.contracts = registry;
    cg_ir_function_t *func = add_function(&env, "drop_it", true);
    cg_ir_variable_t *param_p = add_param(&env, func, "p", env.ptr_type, 3);
    cg_ir_stmt_t *free_stmt_node = call_stmt(&env, "my_free", var_ref(&env, param_p, 4), 4);
    CG_TEST_ASSERT(runner, func != NULL && param_p != NULL && free_stmt_node != NULL);
    cg_ir_stmt_t *body_stmts[1] = {free_stmt_node};
    if (!finish_function(&env, func, body_stmts, 1, 3) || !env_solve(&env)) {
        cg_contract_registry_free(registry);
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_param_releases(env.summaries, 0, 0));
    CG_TEST_ASSERT(runner, cg_sum_unresolved_call_count(env.summaries, 0) == 0);
    cg_contract_registry_free(registry);
    env_free(&env);
    return 0;
}

/* void copy_thing(void) { void *p = malloc(4); my_copy(p, p, 4); } — a user
 * contract with borrowed parameters keeps the my_copy call from recording
 * uncertainty and from escaping the function's own resource. */
static int test_user_borrow_no_escape(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    cg_contract_registry_t *registry = registry_from_text(
        "[functions.my_copy]\nparameters = [\n{ index = 0, behavior = \"borrow\" },\n"
        "{ index = 1, behavior = \"borrow\" }\n]\n");
    if (registry == NULL) {
        env_free(&env);
        return 1;
    }
    env.contracts = registry;
    cg_ir_function_t *func = add_function(&env, "copy_thing", true);
    cg_ir_variable_t *local_p = add_local(&env, func, "p", env.ptr_type, 3);
    cg_ir_stmt_t *alloc = alloc_assign(&env, local_p, 4);
    cg_ir_expr_t *args[3] = {
        var_ref(&env, local_p, 5),
        var_ref(&env, local_p, 5),
        int_const(&env, 4, 5),
    };
    cg_ir_expr_t *copy_call = call_fn(&env, "my_copy", args, 3, 5);
    cg_ir_stmt_t *copy_stmt =
        copy_call != NULL ? cg_ir_stmt_expr(env.module, copy_call, span_on_line(5)) : NULL;
    CG_TEST_ASSERT(runner, func != NULL && local_p != NULL && alloc != NULL && copy_call != NULL &&
                               copy_stmt != NULL);
    cg_ir_stmt_t *body_stmts[2] = {alloc, copy_stmt};
    if (!finish_function(&env, func, body_stmts, 2, 3) || !env_solve(&env)) {
        cg_contract_registry_free(registry);
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_escape_count(env.summaries, 0) == 0);
    CG_TEST_ASSERT(runner, cg_sum_unresolved_call_count(env.summaries, 0) == 0);
    cg_contract_registry_free(registry);
    env_free(&env);
    return 0;
}

/* --- A recursive function reaches the summary fixed point: the recursive
 * call site forwards once the body-local free is known --- */

static int test_recursive_summary_iteration(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void rec(void *p, int c) { if (c) free(p); rec(p, c); } */
    cg_ir_function_t *func = add_function(&env, "rec", true);
    cg_ir_variable_t *param_p = add_param(&env, func, "p", env.ptr_type, 3);
    cg_ir_variable_t *param_c = add_param(&env, func, "c", env.int_type, 3);
    cg_ir_stmt_t *free_p = free_stmt(&env, var_ref(&env, param_p, 4), 4);
    cg_ir_expr_t *cond = var_ref(&env, param_c, 4);
    cg_ir_stmt_t *branch = if_stmt(&env, cond, free_p, 4);
    CG_TEST_ASSERT(runner, func != NULL && param_p != NULL && param_c != NULL && free_p != NULL &&
                               branch != NULL);
    /* The recursive call passes two arguments; build it directly. */
    cg_ir_expr_t *args[2] = {var_ref(&env, param_p, 5), var_ref(&env, param_c, 5)};
    cg_ir_expr_t *rec_call = call_fn(&env, "rec", args, 2, 5);
    cg_ir_stmt_t *rec_stmt =
        rec_call != NULL ? cg_ir_stmt_expr(env.module, rec_call, span_on_line(5)) : NULL;
    CG_TEST_ASSERT(runner, rec_stmt != NULL);
    cg_ir_stmt_t *body_stmts[2] = {branch, rec_stmt};
    if (!finish_function(&env, func, body_stmts, 2, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    /* The body-local free releases the parameter even in a call cycle. */
    CG_TEST_ASSERT(runner, cg_sum_param_releases(env.summaries, 0, 0));
    /* The iteration added the forwarding fact through the self call: the
     * first analysis saw an empty self-summary, the re-analysis (the stored
     * summary now releases parameter 0) records it. */
    CG_TEST_ASSERT(runner, cg_sum_param_evidence_count(env.summaries, 0, 0) == 2);
    CG_TEST_ASSERT(runner, has_param_evidence(env.summaries, 0, 0, CG_SUM_EVIDENCE_RELEASED,
                                              CG_SUM_NO_FUNCTION, 4));
    CG_TEST_ASSERT(runner,
                   has_param_evidence(env.summaries, 0, 0, CG_SUM_EVIDENCE_FORWARDED, 0, 5));
    env_free(&env);
    return 0;
}

/* --- Out-parameter escape: an allocation stored through an out-parameter
 * leaves the function (the parameter is written, the resource escapes) --- */

static int test_out_param_escape(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void create(void **out) { *out = malloc(10); } */
    cg_ir_function_t *func = add_function(&env, "create", true);
    cg_ir_variable_t *param_out = add_param(&env, func, "out", env.ptr_type, 3);
    cg_ir_expr_t *deref =
        cg_ir_expr_deref(env.module, var_ref(&env, param_out, 4), span_on_line(4));
    cg_ir_expr_t *alloc = alloc_call(&env, 4);
    cg_ir_stmt_t *store = deref != NULL && alloc != NULL
                              ? cg_ir_stmt_assign(env.module, deref, alloc, span_on_line(4))
                              : NULL;
    CG_TEST_ASSERT(runner, func != NULL && param_out != NULL && deref != NULL && alloc != NULL &&
                               store != NULL);
    cg_ir_stmt_t *body_stmts[1] = {store};
    if (!finish_function(&env, func, body_stmts, 1, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    /* The parameter is written through (and read: the store dereferences it),
     * not released. */
    CG_TEST_ASSERT(runner, cg_sum_param_writes(env.summaries, 0, 0));
    CG_TEST_ASSERT(runner, cg_sum_param_reads(env.summaries, 0, 0));
    CG_TEST_ASSERT(runner, !cg_sum_param_releases(env.summaries, 0, 0));
    CG_TEST_ASSERT(runner, has_param_evidence(env.summaries, 0, 0, CG_SUM_EVIDENCE_WRITTEN,
                                              CG_SUM_NO_FUNCTION, 4));
    /* The stored allocation escapes through out-parameter 0. */
    CG_TEST_ASSERT(runner, cg_sum_escape_count(env.summaries, 0) == 1);
    const cg_escape_record_t *escape = cg_sum_escape_at(env.summaries, 0, 0);
    CG_TEST_ASSERT(runner, escape != NULL && escape->mechanism == CG_ESCAPE_MECHANISM_OUT_PARAM &&
                               escape->resource == 0 && escape->target == 0 &&
                               escape->site.begin.line == 4);
    /* The escape unlinks the factory's own exit leak. */
    cg_diag_report_t *plain = cg_memory_safety_scan(env.ownership);
    CG_TEST_ASSERT(runner, plain != NULL && plain->finding_count == 1 &&
                               plain->findings[0].kind == CG_DIAG_MEMORY_LEAK);
    cg_diag_report_free(plain);
    cg_diag_report_t *linked = cg_memory_safety_scan_with_summaries(env.ownership, env.summaries);
    CG_TEST_ASSERT(runner, linked != NULL && linked->finding_count == 0);
    cg_diag_report_free(linked);
    env_free(&env);
    return 0;
}

/* --- Out-parameter relay: storing one parameter's value through another
 * writes but escapes nothing --- */

static int test_out_param_relay(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void relay(void **out, void *value) { *out = value; } */
    cg_ir_function_t *func = add_function(&env, "relay", true);
    cg_ir_variable_t *param_out = add_param(&env, func, "out", env.ptr_type, 3);
    cg_ir_variable_t *param_value = add_param(&env, func, "value", env.ptr_type, 3);
    cg_ir_expr_t *deref =
        cg_ir_expr_deref(env.module, var_ref(&env, param_out, 4), span_on_line(4));
    cg_ir_stmt_t *store =
        deref != NULL
            ? cg_ir_stmt_assign(env.module, deref, var_ref(&env, param_value, 4), span_on_line(4))
            : NULL;
    CG_TEST_ASSERT(runner, func != NULL && param_out != NULL && param_value != NULL &&
                               deref != NULL && store != NULL);
    cg_ir_stmt_t *body_stmts[1] = {store};
    if (!finish_function(&env, func, body_stmts, 1, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_param_writes(env.summaries, 0, 0));
    CG_TEST_ASSERT(runner, !cg_sum_param_writes(env.summaries, 0, 1));
    CG_TEST_ASSERT(runner, !cg_sum_param_releases(env.summaries, 0, 0));
    CG_TEST_ASSERT(runner, !cg_sum_param_releases(env.summaries, 0, 1));
    /* The stored value is the caller's own: nothing escapes. */
    CG_TEST_ASSERT(runner, cg_sum_escape_count(env.summaries, 0) == 0);
    env_free(&env);
    return 0;
}

/* --- Global storage: a store into a global escapes the function's own
 * resource, and the escape unlinks the exit leak --- */

static int test_global_escape(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void store_global(void) { g = malloc(10); } — g is a module global. */
    cg_ir_variable_t *global_g = cg_ir_variable_new(env.module, "g", env.ptr_type, span_on_line(1));
    CG_TEST_ASSERT(runner, global_g != NULL && cg_ir_module_add_global(env.module, global_g));
    cg_ir_function_t *func = add_function(&env, "store_global", true);
    cg_ir_expr_t *alloc = alloc_call(&env, 4);
    cg_ir_stmt_t *store = alloc != NULL ? cg_ir_stmt_assign(env.module, var_ref(&env, global_g, 4),
                                                            alloc, span_on_line(4))
                                        : NULL;
    CG_TEST_ASSERT(runner, func != NULL && alloc != NULL && store != NULL);
    cg_ir_stmt_t *body_stmts[1] = {store};
    if (!finish_function(&env, func, body_stmts, 1, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    /* The allocation escapes through the global (module index 0). */
    CG_TEST_ASSERT(runner, cg_sum_escape_count(env.summaries, 0) == 1);
    const cg_escape_record_t *escape = cg_sum_escape_at(env.summaries, 0, 0);
    CG_TEST_ASSERT(runner, escape != NULL && escape->mechanism == CG_ESCAPE_MECHANISM_GLOBAL &&
                               escape->resource == 0 && escape->target == 0 &&
                               escape->site.begin.line == 4);
    /* The escape unlinks the function's own exit leak. */
    cg_diag_report_t *plain = cg_memory_safety_scan(env.ownership);
    CG_TEST_ASSERT(runner, plain != NULL && plain->finding_count == 1 &&
                               plain->findings[0].kind == CG_DIAG_MEMORY_LEAK);
    cg_diag_report_free(plain);
    cg_diag_report_t *linked = cg_memory_safety_scan_with_summaries(env.ownership, env.summaries);
    CG_TEST_ASSERT(runner, linked != NULL && linked->finding_count == 0);
    cg_diag_report_free(linked);
    env_free(&env);
    return 0;
}

/* --- Field storage: a store into the field slot of the function's own
 * object escapes when the base escapes; a base that stays inside the
 * function keeps the stored value's leak finding --- */

/* `own->data = value` as an assignment statement (field slot 0). */
static cg_ir_stmt_t *field_store(sum_env_t *env, cg_ir_variable_t *owner, cg_ir_expr_t *value,
                                 unsigned int line) {
    cg_ir_expr_t *deref =
        cg_ir_expr_deref(env->module, var_ref(env, owner, line), span_on_line(line));
    cg_ir_expr_t *target =
        deref != NULL ? cg_ir_expr_field(env->module, deref, 0, span_on_line(line)) : NULL;
    return target != NULL && value != NULL
               ? cg_ir_stmt_assign(env->module, target, value, span_on_line(line))
               : NULL;
}

static int test_field_escape_base_escapes(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void fill_box(void) { void *own = malloc(10); own->data = malloc(20);
     * return own; } — the base escapes through the return. */
    cg_ir_function_t *func = add_function(&env, "fill_box", true);
    cg_ir_variable_t *local_own = add_local(&env, func, "own", env.ptr_type, 3);
    cg_ir_expr_t *alloc_one = alloc_call(&env, 4);
    cg_ir_expr_t *alloc_two = alloc_call(&env, 5);
    cg_ir_stmt_t *alloc_stmt =
        alloc_one != NULL && local_own != NULL
            ? cg_ir_stmt_assign(env.module, var_ref(&env, local_own, 4), alloc_one, span_on_line(4))
            : NULL;
    cg_ir_stmt_t *store_stmt = field_store(&env, local_own, alloc_two, 5);
    cg_ir_stmt_t *ret_stmt =
        local_own != NULL ? return_stmt(&env, var_ref(&env, local_own, 6), 6) : NULL;
    CG_TEST_ASSERT(runner, func != NULL && alloc_one != NULL && alloc_two != NULL &&
                               alloc_stmt != NULL && store_stmt != NULL && ret_stmt != NULL);
    cg_ir_stmt_t *body_stmts[3] = {alloc_stmt, store_stmt, ret_stmt};
    if (!finish_function(&env, func, body_stmts, 3, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    /* Two escapes in recording order: the field store (resource 1, field 0,
     * kept because its base escapes) and the return (resource 0). */
    CG_TEST_ASSERT(runner, cg_sum_escape_count(env.summaries, 0) == 2);
    const cg_escape_record_t *field_escape = cg_sum_escape_at(env.summaries, 0, 0);
    const cg_escape_record_t *return_escape = cg_sum_escape_at(env.summaries, 0, 1);
    CG_TEST_ASSERT(runner, field_escape != NULL &&
                               field_escape->mechanism == CG_ESCAPE_MECHANISM_FIELD &&
                               field_escape->resource == 1 && field_escape->target == 0 &&
                               field_escape->site.begin.line == 5);
    CG_TEST_ASSERT(runner, return_escape != NULL &&
                               return_escape->mechanism == CG_ESCAPE_MECHANISM_RETURN &&
                               return_escape->resource == 0);
    /* Both resources escape: no leak findings with the summaries linked. */
    cg_diag_report_t *plain = cg_memory_safety_scan(env.ownership);
    CG_TEST_ASSERT(runner, plain != NULL && plain->finding_count == 2);
    cg_diag_report_free(plain);
    cg_diag_report_t *linked = cg_memory_safety_scan_with_summaries(env.ownership, env.summaries);
    CG_TEST_ASSERT(runner, linked != NULL && linked->finding_count == 0);
    cg_diag_report_free(linked);
    env_free(&env);
    return 0;
}

static int test_field_escape_base_stays(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void drop_box(void) { void *own = malloc(10); own->data = malloc(20);
     * free(own); } — the base is released inside the function: the field
     * dies with it, and the stored value keeps its leak finding. */
    cg_ir_function_t *func = add_function(&env, "drop_box", true);
    cg_ir_variable_t *local_own = add_local(&env, func, "own", env.ptr_type, 3);
    cg_ir_expr_t *alloc_one = alloc_call(&env, 4);
    cg_ir_expr_t *alloc_two = alloc_call(&env, 5);
    cg_ir_stmt_t *alloc_stmt =
        alloc_one != NULL && local_own != NULL
            ? cg_ir_stmt_assign(env.module, var_ref(&env, local_own, 4), alloc_one, span_on_line(4))
            : NULL;
    cg_ir_stmt_t *store_stmt = field_store(&env, local_own, alloc_two, 5);
    cg_ir_stmt_t *free_own =
        local_own != NULL ? free_stmt(&env, var_ref(&env, local_own, 6), 6) : NULL;
    CG_TEST_ASSERT(runner, func != NULL && alloc_one != NULL && alloc_two != NULL &&
                               alloc_stmt != NULL && store_stmt != NULL && free_own != NULL);
    cg_ir_stmt_t *body_stmts[3] = {alloc_stmt, store_stmt, free_own};
    if (!finish_function(&env, func, body_stmts, 3, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    /* The field-escape candidate is dropped: the base does not escape. */
    CG_TEST_ASSERT(runner, cg_sum_escape_count(env.summaries, 0) == 0);
    /* The base is released; the field-stored resource keeps its leak
     * finding — with and without the summaries linked. */
    cg_diag_report_t *plain = cg_memory_safety_scan(env.ownership);
    CG_TEST_ASSERT(runner, plain != NULL && plain->finding_count == 1 &&
                               plain->findings[0].kind == CG_DIAG_MEMORY_LEAK);
    cg_diag_report_free(plain);
    cg_diag_report_t *linked = cg_memory_safety_scan_with_summaries(env.ownership, env.summaries);
    CG_TEST_ASSERT(runner, linked != NULL && linked->finding_count == 1 &&
                               linked->findings[0].kind == CG_DIAG_MEMORY_LEAK);
    cg_diag_report_free(linked);
    env_free(&env);
    return 0;
}

/* --- Callback registration: an external call carrying a function pointer
 * escapes every argument, past a borrowed-contract declaration --- */

static int test_callback_escape(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void register_cb(void (*cb)(void), void *data); — declaration, no
     * contract. void on_evt(void) {} — the callback. void use_cb(void) {
     * void *d = malloc(8); register_cb(on_evt, d); } */
    cg_ir_function_t *register_cb = add_function(&env, "register_cb", false);
    cg_ir_function_t *on_evt = add_function(&env, "on_evt", true);
    cg_ir_function_t *use_cb = add_function(&env, "use_cb", true);
    cg_ir_variable_t *local_d = add_local(&env, use_cb, "d", env.ptr_type, 4);
    cg_ir_expr_t *alloc = alloc_call(&env, 5);
    cg_ir_stmt_t *alloc_stmt =
        alloc != NULL && local_d != NULL
            ? cg_ir_stmt_assign(env.module, var_ref(&env, local_d, 5), alloc, span_on_line(5))
            : NULL;
    cg_ir_expr_t *callback_ref = cg_ir_expr_func_ref(env.module, "on_evt", NULL, span_on_line(6));
    cg_ir_expr_t *args[2] = {callback_ref, local_d != NULL ? var_ref(&env, local_d, 6) : NULL};
    cg_ir_expr_t *register_call =
        callback_ref != NULL && args[1] != NULL ? call_fn(&env, "register_cb", args, 2, 6) : NULL;
    cg_ir_stmt_t *reg_call_stmt =
        register_call != NULL ? cg_ir_stmt_expr(env.module, register_call, span_on_line(6)) : NULL;
    CG_TEST_ASSERT(runner, register_cb != NULL && on_evt != NULL && use_cb != NULL &&
                               local_d != NULL && alloc_stmt != NULL && reg_call_stmt != NULL);
    cg_ir_stmt_t *body_stmts[2] = {alloc_stmt, reg_call_stmt};
    /* CFGs in function order: the declaration, the callback, the user. */
    CG_TEST_ASSERT(runner, env_add_cfg(&env, register_cb) && env_add_cfg(&env, on_evt) &&
                               finish_function(&env, use_cb, body_stmts, 2, 4));
    if (!env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    /* The declaration stays an unresolved call site (explicit uncertainty). */
    CG_TEST_ASSERT(runner, cg_sum_unresolved_call_count(env.summaries, 2) == 1);
    const cg_sum_unresolved_call_t *unresolved = cg_sum_unresolved_call_at(env.summaries, 2, 0);
    CG_TEST_ASSERT(runner, unresolved != NULL && unresolved->callee_name != NULL &&
                               strcmp(unresolved->callee_name, "register_cb") == 0 &&
                               !unresolved->indirect);
    /* The data argument escapes under the callback mechanism. */
    CG_TEST_ASSERT(runner, cg_sum_escape_count(env.summaries, 2) == 1);
    const cg_escape_record_t *escape = cg_sum_escape_at(env.summaries, 2, 0);
    CG_TEST_ASSERT(runner, escape != NULL && escape->mechanism == CG_ESCAPE_MECHANISM_CALLBACK &&
                               escape->resource == 0 && escape->callee_name != NULL &&
                               strcmp(escape->callee_name, "register_cb") == 0);
    /* The escape unlinks the exit leak. */
    cg_diag_report_t *linked = cg_memory_safety_scan_with_summaries(env.ownership, env.summaries);
    CG_TEST_ASSERT(runner, linked != NULL && linked->finding_count == 0);
    cg_diag_report_free(linked);
    env_free(&env);
    return 0;
}

static int test_callback_borrow_override(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* A contracted callee with a borrowed data parameter still escapes the
     * argument when the call is a callback registration. */
    cg_contract_registry_t *registry = registry_from_text(
        "[functions.register2]\nparameters = [\n{ index = 1, behavior = \"borrow\" }\n]\n");
    if (registry == NULL) {
        env_free(&env);
        return 1;
    }
    env.contracts = registry;
    cg_ir_function_t *register2 = add_function(&env, "register2", false);
    cg_ir_function_t *on_evt = add_function(&env, "on_evt", true);
    cg_ir_function_t *use2 = add_function(&env, "use2", true);
    cg_ir_variable_t *local_d = add_local(&env, use2, "d", env.ptr_type, 4);
    cg_ir_expr_t *alloc = alloc_call(&env, 5);
    cg_ir_stmt_t *alloc_stmt =
        alloc != NULL && local_d != NULL
            ? cg_ir_stmt_assign(env.module, var_ref(&env, local_d, 5), alloc, span_on_line(5))
            : NULL;
    cg_ir_expr_t *callback_ref = cg_ir_expr_func_ref(env.module, "on_evt", NULL, span_on_line(6));
    cg_ir_expr_t *args[2] = {callback_ref, local_d != NULL ? var_ref(&env, local_d, 6) : NULL};
    cg_ir_expr_t *register_call =
        callback_ref != NULL && args[1] != NULL ? call_fn(&env, "register2", args, 2, 6) : NULL;
    cg_ir_stmt_t *reg_call_stmt =
        register_call != NULL ? cg_ir_stmt_expr(env.module, register_call, span_on_line(6)) : NULL;
    CG_TEST_ASSERT(runner, register2 != NULL && on_evt != NULL && use2 != NULL && local_d != NULL &&
                               alloc_stmt != NULL && reg_call_stmt != NULL);
    cg_ir_stmt_t *body_stmts[2] = {alloc_stmt, reg_call_stmt};
    /* CFGs in function order: the declaration, the callback, the user. */
    CG_TEST_ASSERT(runner, env_add_cfg(&env, register2) && env_add_cfg(&env, on_evt) &&
                               finish_function(&env, use2, body_stmts, 2, 4));
    if (!env_solve(&env)) {
        cg_contract_registry_free(registry);
        env_free(&env);
        return 1;
    }
    /* The contract resolves the call (no uncertainty), but the callback
     * registration escapes the borrowed argument anyway. */
    CG_TEST_ASSERT(runner, cg_sum_unresolved_call_count(env.summaries, 2) == 0);
    CG_TEST_ASSERT(runner, cg_sum_escape_count(env.summaries, 2) == 1);
    const cg_escape_record_t *escape = cg_sum_escape_at(env.summaries, 2, 0);
    CG_TEST_ASSERT(runner, escape != NULL && escape->mechanism == CG_ESCAPE_MECHANISM_CALLBACK &&
                               escape->resource == 0);
    cg_contract_registry_free(registry);
    env_free(&env);
    return 0;
}

/* --- Thread spawn: the context argument of a thread-spawn call escapes
 * under the thread mechanism, with resource-level precision --- */

static int test_thread_escape(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* int pthread_create(void **t, void *attr, void *(*start)(void *),
     * void *context); — declaration, no contract. void worker(void *c) {} —
     * the thread function. void use_thread(void) { void *c = malloc(8);
     * pthread_create(&h, 0, worker, c); } */
    cg_ir_function_t *pthread_decl = add_function(&env, "pthread_create", false);
    cg_ir_function_t *worker = add_function(&env, "worker", true);
    cg_ir_function_t *use_thread = add_function(&env, "use_thread", true);
    cg_ir_variable_t *local_h = add_local(&env, use_thread, "h", env.ptr_type, 3);
    cg_ir_variable_t *local_c = add_local(&env, use_thread, "c", env.ptr_type, 4);
    cg_ir_expr_t *alloc = alloc_call(&env, 5);
    cg_ir_stmt_t *alloc_stmt =
        alloc != NULL && local_c != NULL
            ? cg_ir_stmt_assign(env.module, var_ref(&env, local_c, 5), alloc, span_on_line(5))
            : NULL;
    cg_ir_expr_t *null_const = cg_ir_expr_const_null(env.module, env.ptr_type, span_on_line(6));
    cg_ir_expr_t *worker_ref = cg_ir_expr_func_ref(env.module, "worker", NULL, span_on_line(6));
    cg_ir_expr_t *args[4] = {
        local_h != NULL ? var_ref(&env, local_h, 6) : NULL,
        null_const,
        worker_ref,
        local_c != NULL ? var_ref(&env, local_c, 6) : NULL,
    };
    cg_ir_expr_t *spawn =
        args[0] != NULL && args[3] != NULL && null_const != NULL && worker_ref != NULL
            ? call_fn(&env, "pthread_create", args, 4, 6)
            : NULL;
    cg_ir_stmt_t *spawn_stmt =
        spawn != NULL ? cg_ir_stmt_expr(env.module, spawn, span_on_line(6)) : NULL;
    CG_TEST_ASSERT(runner, pthread_decl != NULL && worker != NULL && use_thread != NULL &&
                               local_h != NULL && local_c != NULL && alloc_stmt != NULL &&
                               spawn_stmt != NULL);
    cg_ir_stmt_t *body_stmts[2] = {alloc_stmt, spawn_stmt};
    /* CFGs in function order: the declaration, the thread function, the
     * user. */
    CG_TEST_ASSERT(runner, env_add_cfg(&env, pthread_decl) && env_add_cfg(&env, worker) &&
                               finish_function(&env, use_thread, body_stmts, 2, 4));
    if (!env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    /* The declaration stays an unresolved call site (explicit uncertainty). */
    CG_TEST_ASSERT(runner, cg_sum_unresolved_call_count(env.summaries, 2) == 1);
    const cg_sum_unresolved_call_t *unresolved = cg_sum_unresolved_call_at(env.summaries, 2, 0);
    CG_TEST_ASSERT(runner, unresolved != NULL && unresolved->callee_name != NULL &&
                               strcmp(unresolved->callee_name, "pthread_create") == 0 &&
                               !unresolved->indirect);
    /* The context argument escapes under the thread mechanism — exactly the
     * resource it carries; the other arguments carry none. */
    CG_TEST_ASSERT(runner, cg_sum_escape_count(env.summaries, 2) == 1);
    const cg_escape_record_t *escape = cg_sum_escape_at(env.summaries, 2, 0);
    CG_TEST_ASSERT(runner, escape != NULL && escape->mechanism == CG_ESCAPE_MECHANISM_THREAD &&
                               escape->resource == 0 && escape->callee_name != NULL &&
                               strcmp(escape->callee_name, "pthread_create") == 0);
    /* The escape unlinks the exit leak. */
    cg_diag_report_t *linked = cg_memory_safety_scan_with_summaries(env.ownership, env.summaries);
    CG_TEST_ASSERT(runner, linked != NULL && linked->finding_count == 0);
    cg_diag_report_free(linked);
    env_free(&env);
    return 0;
}

static int test_thread_spawn_fallback(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* The context argument carries no tracked resource: the thread path
     * records nothing and the generic path runs unchanged — the callback
     * registration escapes every argument instead. */
    cg_ir_function_t *pthread_decl = add_function(&env, "pthread_create", false);
    cg_ir_function_t *worker = add_function(&env, "worker", true);
    cg_ir_function_t *use_thread = add_function(&env, "use_thread", true);
    cg_ir_variable_t *local_c = add_local(&env, use_thread, "c", env.ptr_type, 3);
    cg_ir_variable_t *local_h = add_local(&env, use_thread, "h", env.ptr_type, 4);
    cg_ir_expr_t *alloc = alloc_call(&env, 5);
    cg_ir_stmt_t *alloc_stmt =
        alloc != NULL && local_c != NULL
            ? cg_ir_stmt_assign(env.module, var_ref(&env, local_c, 5), alloc, span_on_line(5))
            : NULL;
    cg_ir_expr_t *null_const = cg_ir_expr_const_null(env.module, env.ptr_type, span_on_line(6));
    cg_ir_expr_t *worker_ref = cg_ir_expr_func_ref(env.module, "worker", NULL, span_on_line(6));
    /* pthread_create(c, 0, worker, h) — the context argument (h) carries no
     * resource; the allocated value rides argument 0 instead. */
    cg_ir_expr_t *args[4] = {
        local_c != NULL ? var_ref(&env, local_c, 6) : NULL,
        null_const,
        worker_ref,
        local_h != NULL ? var_ref(&env, local_h, 6) : NULL,
    };
    cg_ir_expr_t *spawn =
        args[0] != NULL && args[3] != NULL && null_const != NULL && worker_ref != NULL
            ? call_fn(&env, "pthread_create", args, 4, 6)
            : NULL;
    cg_ir_stmt_t *spawn_stmt =
        spawn != NULL ? cg_ir_stmt_expr(env.module, spawn, span_on_line(6)) : NULL;
    CG_TEST_ASSERT(runner, pthread_decl != NULL && worker != NULL && use_thread != NULL &&
                               local_c != NULL && local_h != NULL && alloc_stmt != NULL &&
                               spawn_stmt != NULL);
    cg_ir_stmt_t *body_stmts[2] = {alloc_stmt, spawn_stmt};
    CG_TEST_ASSERT(runner, env_add_cfg(&env, pthread_decl) && env_add_cfg(&env, worker) &&
                               finish_function(&env, use_thread, body_stmts, 2, 4));
    if (!env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    /* The generic path runs: the callback registration escapes the argument
     * that carries the resource (not the thread mechanism). */
    CG_TEST_ASSERT(runner, cg_sum_unresolved_call_count(env.summaries, 2) == 1);
    CG_TEST_ASSERT(runner, cg_sum_escape_count(env.summaries, 2) == 1);
    const cg_escape_record_t *escape = cg_sum_escape_at(env.summaries, 2, 0);
    CG_TEST_ASSERT(runner, escape != NULL && escape->mechanism == CG_ESCAPE_MECHANISM_CALLBACK &&
                               escape->resource == 0 && escape->callee_name != NULL &&
                               strcmp(escape->callee_name, "pthread_create") == 0);
    env_free(&env);
    return 0;
}

/* --- Declaration uncertainty: a call to a body-less declaration without a
 * contract model records the unresolved call site and escapes its
 * arguments --- */

static int test_declaration_uncertainty(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void ext_sink(void *p); — declaration, no contract. void user(void) {
     * void *d = malloc(8); ext_sink(d); } */
    cg_ir_function_t *ext_sink = add_function(&env, "ext_sink", false);
    cg_ir_function_t *user = add_function(&env, "user", true);
    cg_ir_variable_t *local_d = add_local(&env, user, "d", env.ptr_type, 4);
    cg_ir_expr_t *alloc = alloc_call(&env, 5);
    cg_ir_stmt_t *alloc_stmt =
        alloc != NULL && local_d != NULL
            ? cg_ir_stmt_assign(env.module, var_ref(&env, local_d, 5), alloc, span_on_line(5))
            : NULL;
    cg_ir_expr_t *d_ref = local_d != NULL ? var_ref(&env, local_d, 6) : NULL;
    cg_ir_stmt_t *sink_call_stmt = d_ref != NULL ? call_stmt(&env, "ext_sink", d_ref, 6) : NULL;
    CG_TEST_ASSERT(runner, ext_sink != NULL && user != NULL && local_d != NULL &&
                               alloc_stmt != NULL && d_ref != NULL && sink_call_stmt != NULL);
    cg_ir_stmt_t *body_stmts[2] = {alloc_stmt, sink_call_stmt};
    /* CFGs in function order: the declaration, the user. */
    CG_TEST_ASSERT(runner,
                   env_add_cfg(&env, ext_sink) && finish_function(&env, user, body_stmts, 2, 4));
    if (!env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    /* The unmodeled callee records its uncertainty, naming the declaration. */
    CG_TEST_ASSERT(runner, cg_sum_unresolved_call_count(env.summaries, 1) == 1);
    const cg_sum_unresolved_call_t *unresolved = cg_sum_unresolved_call_at(env.summaries, 1, 0);
    CG_TEST_ASSERT(runner, unresolved != NULL && unresolved->callee_name != NULL &&
                               strcmp(unresolved->callee_name, "ext_sink") == 0 &&
                               !unresolved->indirect);
    /* The argument escapes to the unmodeled callee (no callback here). */
    CG_TEST_ASSERT(runner, cg_sum_escape_count(env.summaries, 1) == 1);
    const cg_escape_record_t *escape = cg_sum_escape_at(env.summaries, 1, 0);
    CG_TEST_ASSERT(runner, escape != NULL &&
                               escape->mechanism == CG_ESCAPE_MECHANISM_EXTERNAL_CALL &&
                               escape->resource == 0 && escape->callee_name != NULL &&
                               strcmp(escape->callee_name, "ext_sink") == 0);
    /* The escape unlinks the exit leak. */
    cg_diag_report_t *linked = cg_memory_safety_scan_with_summaries(env.ownership, env.summaries);
    CG_TEST_ASSERT(runner, linked != NULL && linked->finding_count == 0);
    cg_diag_report_free(linked);
    env_free(&env);
    return 0;
}

/* --- Resolved indirect call: a function pointer bound within the body
 * resolves to its target and forwards through it --- */

static int test_indirect_resolved(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void destroy(void *p) { free(p); } */
    cg_ir_function_t *destroy = add_function(&env, "destroy", true);
    cg_ir_variable_t *destroy_p = add_param(&env, destroy, "p", env.ptr_type, 3);
    cg_ir_stmt_t *free_p = free_stmt(&env, var_ref(&env, destroy_p, 4), 4);
    cg_ir_stmt_t *destroy_body[1] = {free_p};
    CG_TEST_ASSERT(runner, destroy != NULL && destroy_p != NULL && free_p != NULL);
    if (!finish_function(&env, destroy, destroy_body, 1, 3)) {
        env_free(&env);
        return 1;
    }
    /* void driver(void *p) { void (*fp)(void *) = destroy; fp(p); } */
    cg_ir_function_t *driver = add_function(&env, "driver", true);
    cg_ir_variable_t *driver_p = add_param(&env, driver, "p", env.ptr_type, 6);
    cg_ir_variable_t *fp_var = cg_ir_variable_new(env.module, "fp", env.ptr_type, span_on_line(7));
    cg_ir_expr_t *fp_init = cg_ir_expr_func_ref(env.module, "destroy", NULL, span_on_line(7));
    bool fp_ok = fp_var != NULL && fp_init != NULL &&
                 cg_ir_variable_set_initializer(fp_var, fp_init) &&
                 cg_ir_function_add_local(driver, fp_var);
    cg_ir_stmt_t *fp_decl = fp_ok ? cg_ir_stmt_decl(env.module, fp_var, span_on_line(7)) : NULL;
    cg_ir_expr_t *fp_args[1] = {var_ref(&env, driver_p, 8)};
    cg_ir_expr_t *fp_call =
        fp_ok ? cg_ir_expr_call(env.module, var_ref(&env, fp_var, 8), fp_args, 1, span_on_line(8))
              : NULL;
    cg_ir_stmt_t *fp_call_stmt =
        fp_call != NULL ? cg_ir_stmt_expr(env.module, fp_call, span_on_line(8)) : NULL;
    CG_TEST_ASSERT(runner,
                   driver != NULL && driver_p != NULL && fp_decl != NULL && fp_call_stmt != NULL);
    cg_ir_stmt_t *driver_body[2] = {fp_decl, fp_call_stmt};
    if (!finish_function(&env, driver, driver_body, 2, 6) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    /* The parameter releases through the resolved target. */
    CG_TEST_ASSERT(runner, cg_sum_param_releases(env.summaries, 1, 0));
    CG_TEST_ASSERT(runner,
                   has_param_evidence(env.summaries, 1, 0, CG_SUM_EVIDENCE_FORWARDED, 0, 8));
    /* A fully module-resolved may-set carries no uncertainty. */
    CG_TEST_ASSERT(runner, cg_sum_unresolved_call_count(env.summaries, 1) == 0);
    env_free(&env);
    return 0;
}

/* --- Unresolved indirect call: an unbound function pointer records explicit
 * uncertainty and escapes the function's own resources --- */

static int test_indirect_unresolved(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void run(void) { void *p = malloc(10); void (*fp)(void *); fp(p); } */
    cg_ir_function_t *func = add_function(&env, "run", true);
    cg_ir_variable_t *local_p = add_local(&env, func, "p", env.ptr_type, 4);
    cg_ir_stmt_t *alloc = alloc_assign(&env, local_p, 4);
    cg_ir_variable_t *fp_var = cg_ir_variable_new(env.module, "fp", env.ptr_type, span_on_line(5));
    bool fp_ok = fp_var != NULL && cg_ir_function_add_local(func, fp_var);
    cg_ir_stmt_t *fp_decl = fp_ok ? cg_ir_stmt_decl(env.module, fp_var, span_on_line(5)) : NULL;
    cg_ir_expr_t *fp_args[1] = {var_ref(&env, local_p, 6)};
    cg_ir_expr_t *fp_call =
        fp_ok ? cg_ir_expr_call(env.module, var_ref(&env, fp_var, 6), fp_args, 1, span_on_line(6))
              : NULL;
    cg_ir_stmt_t *fp_call_stmt =
        fp_call != NULL ? cg_ir_stmt_expr(env.module, fp_call, span_on_line(6)) : NULL;
    CG_TEST_ASSERT(runner, func != NULL && local_p != NULL && alloc != NULL && fp_decl != NULL &&
                               fp_call_stmt != NULL);
    cg_ir_stmt_t *body_stmts[3] = {alloc, fp_decl, fp_call_stmt};
    if (!finish_function(&env, func, body_stmts, 3, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    /* The call site records explicit uncertainty: indirect, no target. */
    CG_TEST_ASSERT(runner, cg_sum_unresolved_call_count(env.summaries, 0) == 1);
    const cg_sum_unresolved_call_t *unresolved = cg_sum_unresolved_call_at(env.summaries, 0, 0);
    CG_TEST_ASSERT(runner, unresolved != NULL && unresolved->callee_name == NULL &&
                               unresolved->indirect && unresolved->site.begin.line == 6);
    /* The function's own resource escapes to the unknown callee. */
    CG_TEST_ASSERT(runner, cg_sum_escape_count(env.summaries, 0) == 1);
    const cg_escape_record_t *escape = cg_sum_escape_at(env.summaries, 0, 0);
    CG_TEST_ASSERT(runner, escape != NULL &&
                               escape->mechanism == CG_ESCAPE_MECHANISM_EXTERNAL_CALL &&
                               escape->resource == 0 && escape->target == CG_ESCAPE_NO_TARGET &&
                               escape->callee_name == NULL);
    /* The escape unlinks the function's own exit leak. */
    cg_diag_report_t *plain = cg_memory_safety_scan(env.ownership);
    CG_TEST_ASSERT(runner, plain != NULL && plain->finding_count == 1 &&
                               plain->findings[0].kind == CG_DIAG_MEMORY_LEAK);
    cg_diag_report_free(plain);
    cg_diag_report_t *linked = cg_memory_safety_scan_with_summaries(env.ownership, env.summaries);
    CG_TEST_ASSERT(runner, linked != NULL && linked->finding_count == 0);
    cg_diag_report_free(linked);
    env_free(&env);
    return 0;
}

/* --- External call escape: a resource passed to an unknown callee escapes
 * (the callee may retain it) --- */

static int test_external_escape(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void owner(void) { void *p = malloc(10); sink(p); } */
    cg_ir_function_t *func = add_function(&env, "owner", true);
    cg_ir_variable_t *local_p = add_local(&env, func, "p", env.ptr_type, 4);
    cg_ir_stmt_t *alloc = alloc_assign(&env, local_p, 4);
    cg_ir_stmt_t *sink = call_stmt(&env, "sink", var_ref(&env, local_p, 5), 5);
    CG_TEST_ASSERT(runner, func != NULL && local_p != NULL && alloc != NULL && sink != NULL);
    cg_ir_stmt_t *body_stmts[2] = {alloc, sink};
    if (!finish_function(&env, func, body_stmts, 2, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, cg_sum_unresolved_call_count(env.summaries, 0) == 1);
    const cg_sum_unresolved_call_t *unresolved = cg_sum_unresolved_call_at(env.summaries, 0, 0);
    CG_TEST_ASSERT(runner, unresolved != NULL && unresolved->callee_name != NULL &&
                               strcmp(unresolved->callee_name, "sink") == 0 &&
                               !unresolved->indirect);
    CG_TEST_ASSERT(runner, cg_sum_escape_count(env.summaries, 0) == 1);
    const cg_escape_record_t *escape = cg_sum_escape_at(env.summaries, 0, 0);
    CG_TEST_ASSERT(runner, escape != NULL &&
                               escape->mechanism == CG_ESCAPE_MECHANISM_EXTERNAL_CALL &&
                               escape->resource == 0 && escape->callee_name != NULL &&
                               strcmp(escape->callee_name, "sink") == 0);
    /* The escape unlinks the function's own exit leak. */
    cg_diag_report_t *plain = cg_memory_safety_scan(env.ownership);
    CG_TEST_ASSERT(runner, plain != NULL && plain->finding_count == 1 &&
                               plain->findings[0].kind == CG_DIAG_MEMORY_LEAK);
    cg_diag_report_free(plain);
    cg_diag_report_t *linked = cg_memory_safety_scan_with_summaries(env.ownership, env.summaries);
    CG_TEST_ASSERT(runner, linked != NULL && linked->finding_count == 0);
    cg_diag_report_free(linked);
    env_free(&env);
    return 0;
}

/* --- Determinism --- */

/* True when two summaries agree on every fact. */
static bool summaries_equal(const cg_sum_solution_t *left, const cg_sum_solution_t *right) {
    if (left->summary_count != right->summary_count) {
        return false;
    }
    for (size_t idx = 0; idx < left->summary_count; idx++) {
        const cg_sum_function_summary_t *summary_left = &left->summaries[idx];
        const cg_sum_function_summary_t *summary_right = &right->summaries[idx];
        if (summary_left->function != summary_right->function ||
            summary_left->param_count != summary_right->param_count ||
            summary_left->returns_owned != summary_right->returns_owned ||
            summary_left->return_count != summary_right->return_count ||
            summary_left->release_count != summary_right->release_count ||
            summary_left->escapes.count != summary_right->escapes.count ||
            summary_left->unresolved_call_count != summary_right->unresolved_call_count) {
            return false;
        }
        for (size_t param = 0; param < summary_left->param_count; param++) {
            if (summary_left->param_reads[param] != summary_right->param_reads[param] ||
                summary_left->param_releases[param] != summary_right->param_releases[param] ||
                summary_left->param_writes[param] != summary_right->param_writes[param]) {
                return false;
            }
            if (cg_sum_param_evidence_count(left, idx, param) !=
                cg_sum_param_evidence_count(right, idx, param)) {
                return false;
            }
            for (size_t pos = 0; pos < cg_sum_param_evidence_count(left, idx, param); pos++) {
                const cg_sum_evidence_t *evidence_left =
                    cg_sum_param_evidence_at(left, idx, param, pos);
                const cg_sum_evidence_t *evidence_right =
                    cg_sum_param_evidence_at(right, idx, param, pos);
                if (evidence_left == NULL || evidence_right == NULL ||
                    evidence_left->kind != evidence_right->kind ||
                    evidence_left->callee != evidence_right->callee ||
                    evidence_left->site.begin.line != evidence_right->site.begin.line) {
                    return false;
                }
            }
        }
        for (size_t pos = 0; pos < summary_left->return_count; pos++) {
            const cg_sum_return_t *return_left = cg_sum_return_at(left, idx, pos);
            const cg_sum_return_t *return_right = cg_sum_return_at(right, idx, pos);
            if (return_left == NULL || return_right == NULL ||
                return_left->via_callee != return_right->via_callee ||
                return_left->resource != return_right->resource ||
                return_left->callee != return_right->callee ||
                return_left->site.begin.line != return_right->site.begin.line) {
                return false;
            }
        }
        for (size_t pos = 0; pos < summary_left->release_count; pos++) {
            const cg_sum_release_t *release_left = cg_sum_release_at(left, idx, pos);
            const cg_sum_release_t *release_right = cg_sum_release_at(right, idx, pos);
            if (release_left == NULL || release_right == NULL ||
                release_left->callee != release_right->callee ||
                release_left->argument != release_right->argument ||
                release_left->resource != release_right->resource ||
                release_left->block != release_right->block ||
                release_left->stmt != release_right->stmt ||
                release_left->site.begin.line != release_right->site.begin.line) {
                return false;
            }
        }
        for (size_t pos = 0; pos < summary_left->escapes.count; pos++) {
            const cg_escape_record_t *escape_left = cg_sum_escape_at(left, idx, pos);
            const cg_escape_record_t *escape_right = cg_sum_escape_at(right, idx, pos);
            if (escape_left == NULL || escape_right == NULL ||
                escape_left->mechanism != escape_right->mechanism ||
                escape_left->resource != escape_right->resource ||
                escape_left->target != escape_right->target ||
                escape_left->site.begin.line != escape_right->site.begin.line) {
                return false;
            }
        }
        for (size_t pos = 0; pos < summary_left->unresolved_call_count; pos++) {
            const cg_sum_unresolved_call_t *unresolved_left =
                cg_sum_unresolved_call_at(left, idx, pos);
            const cg_sum_unresolved_call_t *unresolved_right =
                cg_sum_unresolved_call_at(right, idx, pos);
            if (unresolved_left == NULL || unresolved_right == NULL ||
                unresolved_left->indirect != unresolved_right->indirect ||
                unresolved_left->site.begin.line != unresolved_right->site.begin.line) {
                return false;
            }
        }
    }
    return true;
}

/* --- Mutual recursion: the component summaries reach the least fixed point
 * (both parameters release through the cycle) and repeat deterministically
 * --- */

static int test_mutual_recursion(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void step_a(void *p, int go) { if (go) step_b(p, 0); else free(p); } */
    cg_ir_function_t *step_a = add_function(&env, "step_a", true);
    cg_ir_variable_t *a_p = add_param(&env, step_a, "p", env.ptr_type, 3);
    cg_ir_variable_t *a_go = add_param(&env, step_a, "go", env.int_type, 3);
    cg_ir_expr_t *a_args[2] = {var_ref(&env, a_p, 4), int_const(&env, 0, 4)};
    cg_ir_expr_t *a_call_expr = call_fn(&env, "step_b", a_args, 2, 4);
    cg_ir_stmt_t *a_then =
        a_call_expr != NULL ? cg_ir_stmt_expr(env.module, a_call_expr, span_on_line(4)) : NULL;
    cg_ir_stmt_t *a_else = free_stmt(&env, var_ref(&env, a_p, 5), 5);
    cg_ir_stmt_t *a_branch =
        a_then != NULL && a_else != NULL
            ? cg_ir_stmt_if(env.module, var_ref(&env, a_go, 4), a_then, a_else, span_on_line(4))
            : NULL;
    /* void step_b(void *p, int go) { if (go) step_a(p, 0); } */
    cg_ir_function_t *step_b = add_function(&env, "step_b", true);
    cg_ir_variable_t *b_p = add_param(&env, step_b, "p", env.ptr_type, 7);
    cg_ir_variable_t *b_go = add_param(&env, step_b, "go", env.int_type, 7);
    cg_ir_expr_t *b_args[2] = {var_ref(&env, b_p, 8), int_const(&env, 0, 8)};
    cg_ir_expr_t *b_call_expr = call_fn(&env, "step_a", b_args, 2, 8);
    cg_ir_stmt_t *b_then =
        b_call_expr != NULL ? cg_ir_stmt_expr(env.module, b_call_expr, span_on_line(8)) : NULL;
    cg_ir_stmt_t *b_branch = b_then != NULL ? cg_ir_stmt_if(env.module, var_ref(&env, b_go, 8),
                                                            b_then, NULL, span_on_line(8))
                                            : NULL;
    CG_TEST_ASSERT(runner, step_a != NULL && a_p != NULL && a_go != NULL && a_then != NULL &&
                               a_else != NULL && a_branch != NULL && step_b != NULL &&
                               b_p != NULL && b_go != NULL && b_then != NULL && b_branch != NULL);
    cg_ir_stmt_t *a_body[1] = {a_branch};
    cg_ir_stmt_t *b_body[1] = {b_branch};
    if (!finish_function(&env, step_a, a_body, 1, 3) ||
        !finish_function(&env, step_b, b_body, 1, 7) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    /* Both members release the parameter through the cycle. */
    CG_TEST_ASSERT(runner, cg_sum_param_releases(env.summaries, 0, 0));
    CG_TEST_ASSERT(runner, cg_sum_param_releases(env.summaries, 1, 0));
    /* step_a: the body-local free plus the forwarding through step_b. */
    CG_TEST_ASSERT(runner, cg_sum_param_evidence_count(env.summaries, 0, 0) == 2);
    CG_TEST_ASSERT(runner, has_param_evidence(env.summaries, 0, 0, CG_SUM_EVIDENCE_RELEASED,
                                              CG_SUM_NO_FUNCTION, 5));
    CG_TEST_ASSERT(runner,
                   has_param_evidence(env.summaries, 0, 0, CG_SUM_EVIDENCE_FORWARDED, 1, 4));
    /* step_b: only the forwarding through step_a. */
    CG_TEST_ASSERT(runner, cg_sum_param_evidence_count(env.summaries, 1, 0) == 1);
    CG_TEST_ASSERT(runner,
                   has_param_evidence(env.summaries, 1, 0, CG_SUM_EVIDENCE_FORWARDED, 0, 8));
    /* The iteration is deterministic across solves. */
    cg_sum_solution_t *second =
        cg_sum_solve(env.module, env_cfg_view(&env), env.cfg_count, env.resources, NULL);
    CG_TEST_ASSERT(runner, second != NULL);
    if (second == NULL) {
        env_free(&env);
        return 1;
    }
    bool equal = summaries_equal(env.summaries, second);
    cg_sum_solution_free(second);
    CG_TEST_ASSERT(runner, equal);
    env_free(&env);
    return 0;
}

static int test_determinism(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* destroy(void *p){free(p);} + owner(void){p=malloc(10); destroy(p);} */
    cg_ir_function_t *destroy = add_function(&env, "destroy", true);
    cg_ir_variable_t *destroy_p = add_param(&env, destroy, "p", env.ptr_type, 3);
    cg_ir_stmt_t *free_p = free_stmt(&env, var_ref(&env, destroy_p, 4), 4);
    cg_ir_stmt_t *destroy_body[1] = {free_p};
    CG_TEST_ASSERT(runner, destroy != NULL && destroy_p != NULL && free_p != NULL);
    if (!finish_function(&env, destroy, destroy_body, 1, 3)) {
        env_free(&env);
        return 1;
    }
    cg_ir_function_t *owner = add_function(&env, "owner", true);
    cg_ir_variable_t *owner_p = add_local(&env, owner, "p", env.ptr_type, 7);
    cg_ir_stmt_t *alloc = alloc_assign(&env, owner_p, 7);
    cg_ir_stmt_t *destroy_call = call_stmt(&env, "destroy", var_ref(&env, owner_p, 8), 8);
    cg_ir_stmt_t *owner_body[2] = {alloc, destroy_call};
    CG_TEST_ASSERT(runner,
                   owner != NULL && owner_p != NULL && alloc != NULL && destroy_call != NULL);
    if (!finish_function(&env, owner, owner_body, 2, 6) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    cg_sum_solution_t *second =
        cg_sum_solve(env.module, env_cfg_view(&env), env.cfg_count, env.resources, NULL);
    CG_TEST_ASSERT(runner, second != NULL);
    if (second == NULL) {
        env_free(&env);
        return 1;
    }
    bool equal = summaries_equal(env.summaries, second);
    cg_sum_solution_free(second);
    CG_TEST_ASSERT(runner, equal);
    env_free(&env);
    return 0;
}

/* --- Scan integration: the summaries unlink the caller-side leak --- */

static int test_scan_suppression(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void destroy(void *p) { free(p); } */
    cg_ir_function_t *destroy = add_function(&env, "destroy", true);
    cg_ir_variable_t *destroy_p = add_param(&env, destroy, "p", env.ptr_type, 3);
    cg_ir_stmt_t *free_p = free_stmt(&env, var_ref(&env, destroy_p, 4), 4);
    cg_ir_stmt_t *destroy_body[1] = {free_p};
    CG_TEST_ASSERT(runner, destroy != NULL && destroy_p != NULL && free_p != NULL);
    if (!finish_function(&env, destroy, destroy_body, 1, 3)) {
        env_free(&env);
        return 1;
    }
    /* void owner(void) { void *p = malloc(10); destroy(p); } */
    cg_ir_function_t *owner = add_function(&env, "owner", true);
    cg_ir_variable_t *owner_p = add_local(&env, owner, "p", env.ptr_type, 7);
    cg_ir_stmt_t *alloc = alloc_assign(&env, owner_p, 7);
    cg_ir_stmt_t *destroy_call = call_stmt(&env, "destroy", var_ref(&env, owner_p, 8), 8);
    cg_ir_stmt_t *owner_body[2] = {alloc, destroy_call};
    CG_TEST_ASSERT(runner,
                   owner != NULL && owner_p != NULL && alloc != NULL && destroy_call != NULL);
    if (!finish_function(&env, owner, owner_body, 2, 6) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    /* Without summaries the resource reads as leaked at the caller's exit. */
    cg_diag_report_t *plain = cg_memory_safety_scan(env.ownership);
    CG_TEST_ASSERT(runner, plain != NULL && plain->finding_count == 1 &&
                               plain->findings[0].kind == CG_DIAG_MEMORY_LEAK);
    cg_diag_report_free(plain);
    /* With summaries the call-site consumption unlinks the leak. */
    cg_diag_report_t *linked = cg_memory_safety_scan_with_summaries(env.ownership, env.summaries);
    CG_TEST_ASSERT(runner, linked != NULL && linked->finding_count == 0);
    cg_diag_report_free(linked);
    env_free(&env);
    return 0;
}

/* --- Scan integration: the escape via the return unlinks the factory's
 * own leak (a value-position allocation returned to the caller) --- */

static int test_scan_escape_suppression(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void *create(void) { void *p = malloc(10); return p; } */
    cg_ir_function_t *create = add_function(&env, "create", true);
    cg_ir_variable_t *local_p = add_local(&env, create, "p", env.ptr_type, 4);
    cg_ir_stmt_t *alloc = alloc_assign(&env, local_p, 4);
    cg_ir_stmt_t *ret = return_stmt(&env, var_ref(&env, local_p, 5), 5);
    CG_TEST_ASSERT(runner, create != NULL && local_p != NULL && alloc != NULL && ret != NULL);
    cg_ir_stmt_t *body_stmts[2] = {alloc, ret};
    if (!finish_function(&env, create, body_stmts, 2, 3) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    /* Without summaries the returned allocation reads as leaked at the
     * factory's exit. */
    cg_diag_report_t *plain = cg_memory_safety_scan(env.ownership);
    CG_TEST_ASSERT(runner, plain != NULL && plain->finding_count == 1 &&
                               plain->findings[0].kind == CG_DIAG_MEMORY_LEAK);
    cg_diag_report_free(plain);
    /* With summaries the escape via the return unlinks the leak. */
    cg_diag_report_t *linked = cg_memory_safety_scan_with_summaries(env.ownership, env.summaries);
    CG_TEST_ASSERT(runner, linked != NULL && linked->finding_count == 0);
    cg_diag_report_free(linked);
    env_free(&env);
    return 0;
}

/* --- Scan integration: cross-function use-after-free --- */

static int test_scan_interproc_uaf(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* void destroy(void *p) { free(p); } */
    cg_ir_function_t *destroy = add_function(&env, "destroy", true);
    cg_ir_variable_t *destroy_p = add_param(&env, destroy, "p", env.ptr_type, 3);
    cg_ir_stmt_t *free_p = free_stmt(&env, var_ref(&env, destroy_p, 4), 4);
    cg_ir_stmt_t *destroy_body[1] = {free_p};
    CG_TEST_ASSERT(runner, destroy != NULL && destroy_p != NULL && free_p != NULL);
    if (!finish_function(&env, destroy, destroy_body, 1, 3)) {
        env_free(&env);
        return 1;
    }
    /* void uaf(void) { void *p = malloc(10); destroy(p); *p = 1; } */
    cg_ir_function_t *user = add_function(&env, "uaf", true);
    cg_ir_variable_t *user_p = add_local(&env, user, "p", env.ptr_type, 7);
    cg_ir_stmt_t *alloc = alloc_assign(&env, user_p, 7);
    cg_ir_stmt_t *destroy_call = call_stmt(&env, "destroy", var_ref(&env, user_p, 8), 8);
    cg_ir_stmt_t *use = deref_assign(&env, user_p, 9);
    CG_TEST_ASSERT(runner, user != NULL && user_p != NULL && alloc != NULL &&
                               destroy_call != NULL && use != NULL);
    cg_ir_stmt_t *user_body[3] = {alloc, destroy_call, use};
    if (!finish_function(&env, user, user_body, 3, 6) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    /* Without summaries the cross-function release is invisible: the
     * allocation reads as leaked at the function's exit. */
    cg_diag_report_t *plain = cg_memory_safety_scan(env.ownership);
    CG_TEST_ASSERT(runner, plain != NULL && plain->finding_count == 1 &&
                               plain->findings[0].kind == CG_DIAG_MEMORY_LEAK);
    cg_diag_report_free(plain);
    /* With summaries: the use follows the consuming call in one block —
     * Proven under model — and the leak is unlinked by the consumption. */
    cg_diag_report_t *linked = cg_memory_safety_scan_with_summaries(env.ownership, env.summaries);
    CG_TEST_ASSERT(runner, linked != NULL && linked->finding_count == 1 &&
                               linked->findings[0].kind == CG_DIAG_USE_AFTER_FREE &&
                               linked->findings[0].confidence == CG_DIAG_PROVEN);
    cg_diag_report_free(linked);
    env_free(&env);
    return 0;
}

/* --- Explanations --- */

static int test_explain(cg_test_runner_t *runner) {
    sum_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* destroy(void *p){free(p);} + owner(void){p=malloc(10); destroy(p);} +
     * create(void){return malloc(10);} */
    cg_ir_function_t *destroy = add_function(&env, "destroy", true);
    cg_ir_variable_t *destroy_p = add_param(&env, destroy, "p", env.ptr_type, 3);
    cg_ir_stmt_t *free_p = free_stmt(&env, var_ref(&env, destroy_p, 4), 4);
    cg_ir_stmt_t *destroy_body[1] = {free_p};
    CG_TEST_ASSERT(runner, destroy != NULL && destroy_p != NULL && free_p != NULL);
    if (!finish_function(&env, destroy, destroy_body, 1, 3)) {
        env_free(&env);
        return 1;
    }
    cg_ir_function_t *owner = add_function(&env, "owner", true);
    cg_ir_variable_t *owner_p = add_local(&env, owner, "p", env.ptr_type, 7);
    cg_ir_stmt_t *alloc = alloc_assign(&env, owner_p, 7);
    cg_ir_stmt_t *destroy_call = call_stmt(&env, "destroy", var_ref(&env, owner_p, 8), 8);
    cg_ir_stmt_t *owner_body[2] = {alloc, destroy_call};
    CG_TEST_ASSERT(runner,
                   owner != NULL && owner_p != NULL && alloc != NULL && destroy_call != NULL);
    if (!finish_function(&env, owner, owner_body, 2, 6)) {
        env_free(&env);
        return 1;
    }
    cg_ir_function_t *create = add_function(&env, "create", true);
    cg_ir_expr_t *create_alloc = alloc_call(&env, 11);
    cg_ir_stmt_t *create_ret = return_stmt(&env, create_alloc, 11);
    cg_ir_stmt_t *create_body[1] = {create_ret};
    CG_TEST_ASSERT(runner, create != NULL && create_alloc != NULL && create_ret != NULL);
    if (!finish_function(&env, create, create_body, 1, 10)) {
        env_free(&env);
        return 1;
    }
    /* void ext_user(void) { void *p = malloc(4); record(p); } — an external
     * call escapes the resource and records the uncertainty. */
    cg_ir_function_t *ext_user = add_function(&env, "ext_user", true);
    cg_ir_variable_t *ext_p = add_local(&env, ext_user, "p", env.ptr_type, 13);
    cg_ir_stmt_t *ext_alloc = alloc_assign(&env, ext_p, 13);
    cg_ir_stmt_t *ext_call = call_stmt(&env, "record", var_ref(&env, ext_p, 14), 14);
    CG_TEST_ASSERT(runner,
                   ext_user != NULL && ext_p != NULL && ext_alloc != NULL && ext_call != NULL);
    cg_ir_stmt_t *ext_body[2] = {ext_alloc, ext_call};
    if (!finish_function(&env, ext_user, ext_body, 2, 12) || !env_solve(&env)) {
        env_free(&env);
        return 1;
    }
    char *destroy_text = cg_sum_explain(env.summaries, 0);
    CG_TEST_ASSERT(runner, destroy_text != NULL);
    if (destroy_text == NULL) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT_STR_CONTAINS(runner, destroy_text, "Function destroy:");
    CG_TEST_ASSERT_STR_CONTAINS(runner, destroy_text, "parameter 0: released by free at");
    free(destroy_text);
    char *owner_text = cg_sum_explain(env.summaries, 1);
    CG_TEST_ASSERT(runner, owner_text != NULL);
    if (owner_text == NULL) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT_STR_CONTAINS(runner, owner_text,
                                "may release resource 0 through destroy parameter 0");
    free(owner_text);
    char *create_text = cg_sum_explain(env.summaries, 2);
    CG_TEST_ASSERT(runner, create_text != NULL);
    if (create_text == NULL) {
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT_STR_CONTAINS(runner, create_text, "returns a newly allocated resource");
    free(create_text);
    char *ext_text = cg_sum_explain(env.summaries, 3);
    CG_TEST_ASSERT(runner, ext_text != NULL);
    if (ext_text == NULL) {
        env_free(&env);
        return 1;
    }
    /* ext_user's allocation is resource 1: the return-position allocation in
     * `create` produces no resource. */
    CG_TEST_ASSERT_STR_CONTAINS(runner, ext_text, "resource 1 escapes to record at");
    CG_TEST_ASSERT_STR_CONTAINS(runner, ext_text, "unresolved call at");
    CG_TEST_ASSERT_STR_CONTAINS(runner, ext_text, "(external function 'record')");
    free(ext_text);
    CG_TEST_ASSERT(runner, cg_sum_explain(env.summaries, 9) == NULL);
    env_free(&env);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};

    CG_TEST_RUN(&runner, test_invalid_input);
    CG_TEST_RUN(&runner, test_direct_release);
    CG_TEST_RUN(&runner, test_alias_release);
    CG_TEST_RUN(&runner, test_reassign_kills_incoming);
    CG_TEST_RUN(&runner, test_conditional_release);
    CG_TEST_RUN(&runner, test_loop_release);
    CG_TEST_RUN(&runner, test_read_borrow);
    CG_TEST_RUN(&runner, test_multi_param);
    CG_TEST_RUN(&runner, test_owned_return);
    CG_TEST_RUN(&runner, test_owned_return_copy);
    CG_TEST_RUN(&runner, test_borrowed_return_not_owned);
    CG_TEST_RUN(&runner, test_forwarded_consumption);
    CG_TEST_RUN(&runner, test_chain_return);
    CG_TEST_RUN(&runner, test_external_call_no_consume);
    CG_TEST_RUN(&runner, test_call_release_linkage);
    CG_TEST_RUN(&runner, test_recursive_summary_iteration);
    CG_TEST_RUN(&runner, test_out_param_escape);
    CG_TEST_RUN(&runner, test_out_param_relay);
    CG_TEST_RUN(&runner, test_global_escape);
    CG_TEST_RUN(&runner, test_field_escape_base_escapes);
    CG_TEST_RUN(&runner, test_field_escape_base_stays);
    CG_TEST_RUN(&runner, test_callback_escape);
    CG_TEST_RUN(&runner, test_callback_borrow_override);
    CG_TEST_RUN(&runner, test_thread_escape);
    CG_TEST_RUN(&runner, test_thread_spawn_fallback);
    CG_TEST_RUN(&runner, test_declaration_uncertainty);
    CG_TEST_RUN(&runner, test_indirect_resolved);
    CG_TEST_RUN(&runner, test_indirect_unresolved);
    CG_TEST_RUN(&runner, test_external_escape);
    CG_TEST_RUN(&runner, test_strdup_owned_return);
    CG_TEST_RUN(&runner, test_memcpy_borrow_no_escape);
    CG_TEST_RUN(&runner, test_fclose_releases_param);
    CG_TEST_RUN(&runner, test_user_allocator_owned_return);
    CG_TEST_RUN(&runner, test_user_release_consumes_param);
    CG_TEST_RUN(&runner, test_user_borrow_no_escape);
    CG_TEST_RUN(&runner, test_mutual_recursion);
    CG_TEST_RUN(&runner, test_determinism);
    CG_TEST_RUN(&runner, test_scan_suppression);
    CG_TEST_RUN(&runner, test_scan_escape_suppression);
    CG_TEST_RUN(&runner, test_scan_interproc_uaf);
    CG_TEST_RUN(&runner, test_explain);

    (void)printf("unit_summaries: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}
// NOLINTEND(readability-function-cognitive-complexity)