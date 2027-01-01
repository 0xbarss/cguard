#include "cguard/analysis.h"
#include "cguard/borrow.h"
#include "cguard/cfg.h"
#include "cguard/diagnostic.h"
#include "cguard/ir.h"
#include "cguard/lifetime.h"
#include "cguard/ownership.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Borrow analysis tests over hand-built IR modules with per-function CFGs.
 * The contract under test is documented in cguard/borrow.h: dereference-shaped
 * accesses of resources record immutable/mutable borrow events, overlapping
 * accesses of one resource through different variables with at least one
 * write pair into overlap facts (statement order proves the same-block tier,
 * block reachability makes the cross-block tier a may-overlap), and the
 * policy gates the reporting (inference silent, checked definite-only, strict
 * both) with every finding an ownership-policy violation.
 *
 * Test bodies are flat, assert-dense sequences by design; the cognitive
 * complexity they carry comes from CG_TEST_ASSERT/CG_TEST_RUN expansions,
 * so the check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

/* Tests build at most a handful of functions; a fixed CFG array keeps the
 * environment stack-owned. */
#define BORROW_ENV_CFG_CAPACITY 8

typedef struct borrow_env {
    cg_ir_module_t *module;
    const cg_ir_type_t *int_type;
    const cg_ir_type_t *ptr_type;
    const cg_ir_type_t *fn_type;
    /* One CFG per module function, indexed like the functions. */
    cg_cfg_t *cfgs[BORROW_ENV_CFG_CAPACITY];
    size_t cfg_count;
} borrow_env_t;

/* The linked solutions a test scans through. */
typedef struct borrow_chain {
    cg_pt_flow_solution_t *points_to;
    cg_resource_solution_t *resources;
    cg_own_solution_t *ownership;
    cg_borrow_solution_t *borrows;
} borrow_chain_t;

static cg_ir_span_t span_on_line(unsigned int line) {
    cg_ir_span_t span;
    memset(&span, 0, sizeof(span));
    span.begin.line = line;
    span.end.line = line;
    span.end.column = 1;
    return span;
}

static bool env_init(borrow_env_t *env) {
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
static bool env_add_cfg(borrow_env_t *env, cg_ir_function_t *func) {
    if (env->cfg_count >= BORROW_ENV_CFG_CAPACITY) {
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
static const cg_cfg_t *const *env_cfg_view(const borrow_env_t *env) {
    return (const cg_cfg_t *const *)env->cfgs;
}

static void env_free(borrow_env_t *env) {
    for (size_t idx = 0; idx < env->cfg_count; idx++) {
        cg_cfg_free(env->cfgs[idx]);
        env->cfgs[idx] = NULL;
    }
    env->cfg_count = 0;
    cg_ir_module_free(env->module);
    env->module = NULL;
}

static cg_ir_function_t *add_function(borrow_env_t *env, const char *name) {
    cg_ir_function_t *func = cg_ir_function_new(env->module, name, env->fn_type, span_on_line(1));
    if (func == NULL) {
        return NULL;
    }
    cg_ir_stmt_t *body = cg_ir_stmt_block(env->module, NULL, 0, span_on_line(2));
    if (body == NULL || !cg_ir_function_set_body(func, body)) {
        return NULL;
    }
    return func;
}

static cg_ir_variable_t *add_local(borrow_env_t *env, cg_ir_function_t *func, const char *name,
                                   const cg_ir_type_t *type, unsigned int line) {
    cg_ir_variable_t *var = cg_ir_variable_new(env->module, name, type, span_on_line(line));
    if (var == NULL || !cg_ir_function_add_local(func, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_variable_t *add_param(borrow_env_t *env, cg_ir_function_t *func, const char *name,
                                   const cg_ir_type_t *type, unsigned int line) {
    cg_ir_variable_t *var = cg_ir_variable_new(env->module, name, type, span_on_line(line));
    if (var == NULL || !cg_ir_function_add_param(func, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_expr_t *var_ref(borrow_env_t *env, const cg_ir_variable_t *var, unsigned int line) {
    return cg_ir_expr_var_ref(env->module, var, span_on_line(line));
}

static cg_ir_expr_t *int_const(borrow_env_t *env, int64_t value, unsigned int line) {
    return cg_ir_expr_const_int(env->module, value, env->int_type, span_on_line(line));
}

static cg_ir_expr_t *call_fn(borrow_env_t *env, const char *name, cg_ir_expr_t *const *args,
                             size_t arg_count, unsigned int line) {
    cg_ir_expr_t *callee = cg_ir_expr_func_ref(env->module, name, NULL, span_on_line(line));
    if (callee == NULL) {
        return NULL;
    }
    return cg_ir_expr_call(env->module, callee, args, arg_count, span_on_line(line));
}

/* `malloc(10)` as an expression. */
static cg_ir_expr_t *malloc_call(borrow_env_t *env, unsigned int line) {
    cg_ir_expr_t *size = int_const(env, 10, line);
    if (size == NULL) {
        return NULL;
    }
    cg_ir_expr_t *args[1] = {size};
    return call_fn(env, "malloc", args, 1, line);
}

/* `p = malloc(10);` as a statement. */
static cg_ir_stmt_t *alloc_assign(borrow_env_t *env, cg_ir_variable_t *var_p, unsigned int line) {
    cg_ir_expr_t *alloc = malloc_call(env, line);
    if (alloc == NULL) {
        return NULL;
    }
    return cg_ir_stmt_assign(env->module, var_ref(env, var_p, line), alloc, span_on_line(line));
}

/* `alias = p;` as a statement. */
static cg_ir_stmt_t *copy_assign(borrow_env_t *env, cg_ir_variable_t *alias,
                                 cg_ir_variable_t *source, unsigned int line) {
    return cg_ir_stmt_assign(env->module, var_ref(env, alias, line), var_ref(env, source, line),
                             span_on_line(line));
}

/* `*p = 1;` as a statement (a mutable access through `p`). */
static cg_ir_stmt_t *deref_assign(borrow_env_t *env, cg_ir_variable_t *var_p, unsigned int line) {
    cg_ir_expr_t *deref =
        cg_ir_expr_deref(env->module, var_ref(env, var_p, line), span_on_line(line));
    if (deref == NULL) {
        return NULL;
    }
    return cg_ir_stmt_assign(env->module, deref, int_const(env, 1, line), span_on_line(line));
}

/* `x = *p;` as a statement (an immutable access through `p`). */
static cg_ir_stmt_t *read_deref_assign(borrow_env_t *env, cg_ir_variable_t *var_x,
                                       cg_ir_variable_t *var_p, unsigned int line) {
    cg_ir_expr_t *deref =
        cg_ir_expr_deref(env->module, var_ref(env, var_p, line), span_on_line(line));
    if (deref == NULL) {
        return NULL;
    }
    return cg_ir_stmt_assign(env->module, var_ref(env, var_x, line), deref, span_on_line(line));
}

/* `foo(arg);` as an expression statement. */
static cg_ir_stmt_t *call_arg_stmt(borrow_env_t *env, const char *name, cg_ir_expr_t *arg,
                                   unsigned int line) {
    cg_ir_expr_t *args[1] = {arg};
    cg_ir_expr_t *call = call_fn(env, name, args, 1, line);
    if (call == NULL) {
        return NULL;
    }
    return cg_ir_stmt_expr(env->module, call, span_on_line(line));
}

/* `*foo() = 1;` as a statement (a write through an unresolved base). */
static cg_ir_stmt_t *deref_call_assign(borrow_env_t *env, unsigned int line) {
    cg_ir_expr_t *call = call_fn(env, "foo", NULL, 0, line);
    if (call == NULL) {
        return NULL;
    }
    cg_ir_expr_t *deref = cg_ir_expr_deref(env->module, call, span_on_line(line));
    if (deref == NULL) {
        return NULL;
    }
    return cg_ir_stmt_assign(env->module, deref, int_const(env, 1, line), span_on_line(line));
}

/* `free(arg);` as an expression statement. */
static cg_ir_stmt_t *free_stmt(borrow_env_t *env, cg_ir_expr_t *arg, unsigned int line) {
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

static cg_ir_stmt_t *block_of(borrow_env_t *env, cg_ir_stmt_t *const *stmts, size_t count,
                              unsigned int line) {
    return cg_ir_stmt_block(env->module, stmts, count, span_on_line(line));
}

static void chain_free(borrow_chain_t *chain) {
    cg_borrow_solution_free(chain->borrows);
    chain->borrows = NULL;
    cg_own_solution_free(chain->ownership);
    chain->ownership = NULL;
    cg_resource_solution_free(chain->resources);
    chain->resources = NULL;
    cg_pt_flow_solution_free(chain->points_to);
    chain->points_to = NULL;
}

static bool chain_solve(borrow_env_t *env, borrow_chain_t *chain) {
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
    chain->borrows = cg_borrow_solve(chain->ownership);
    if (chain->borrows == NULL) {
        chain_free(chain);
        return false;
    }
    return true;
}

/* Invalid input: a NULL ownership solution, a NULL report scan, an
 * out-of-range policy, and out-of-range queries. */
static int test_invalid_input(cg_test_runner_t *runner) {
    CG_TEST_ASSERT(runner, cg_borrow_solve(NULL) == NULL);
    CG_TEST_ASSERT(runner, cg_borrow_scan(NULL, CG_BORROW_POLICY_STRICT) == NULL);
    /* An out-of-range policy value answers NULL: the test exists to exercise
     * the API contract for values outside the enumeration's range, so the
     * out-of-range cast is intentional. */
    cg_borrow_solution_t solution;
    memset(&solution, 0, sizeof(solution));
    int invalid = 99;
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
    CG_TEST_ASSERT(runner, cg_borrow_scan(&solution, (cg_borrow_policy_t)invalid) == NULL);
    CG_TEST_ASSERT_EQ_INT(runner, 0, cg_borrow_event_count(NULL));
    CG_TEST_ASSERT(runner, cg_borrow_event_at(NULL, 0) == NULL);
    CG_TEST_ASSERT_EQ_INT(runner, 0, cg_borrow_conflict_count(NULL));
    CG_TEST_ASSERT(runner, cg_borrow_conflict_at(NULL, 0) == NULL);
    return 0;
}

/* An ownership solution without resources yields a valid solution with zero
 * events and zero conflicts, and every policy reports nothing. */
static int test_no_resources(cg_test_runner_t *runner) {
    borrow_env_t env;
    borrow_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "no_alloc");
    CG_TEST_ASSERT(runner, func != NULL);
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    CG_TEST_ASSERT_EQ_INT(runner, 0, cg_borrow_event_count(chain.borrows));
    CG_TEST_ASSERT_EQ_INT(runner, 0, cg_borrow_conflict_count(chain.borrows));
    cg_diag_report_t *inference = cg_borrow_scan(chain.borrows, CG_BORROW_POLICY_INFERENCE);
    cg_diag_report_t *checked = cg_borrow_scan(chain.borrows, CG_BORROW_POLICY_CHECKED);
    cg_diag_report_t *strict = cg_borrow_scan(chain.borrows, CG_BORROW_POLICY_STRICT);
    CG_TEST_ASSERT(runner, inference != NULL && checked != NULL && strict != NULL);
    if (inference != NULL) {
        CG_TEST_ASSERT_EQ_INT(runner, 0, inference->finding_count);
        cg_diag_report_free(inference);
    }
    if (checked != NULL) {
        CG_TEST_ASSERT_EQ_INT(runner, 0, checked->finding_count);
        cg_diag_report_free(checked);
    }
    if (strict != NULL) {
        CG_TEST_ASSERT_EQ_INT(runner, 0, strict->finding_count);
        cg_diag_report_free(strict);
    }
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* Two writes of one resource through different variables in one block: a
 * mutable-mutable overlap proven by statement order, reported by checked and
 * strict, silent under inference. */
static int test_mutable_mutable_same_block(cg_test_runner_t *runner) {
    borrow_env_t env;
    borrow_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "two_writes");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *data = add_local(&env, func, "data", env.ptr_type, 3);
    cg_ir_variable_t *alias = add_local(&env, func, "alias", env.ptr_type, 4);
    CG_TEST_ASSERT(runner, data != NULL && alias != NULL);
    cg_ir_stmt_t *stmts[4];
    stmts[0] = alloc_assign(&env, data, 5);
    stmts[1] = copy_assign(&env, alias, data, 6);
    stmts[2] = deref_assign(&env, data, 7);
    stmts[3] = deref_assign(&env, alias, 8);
    CG_TEST_ASSERT(runner, stmts[0] && stmts[1] && stmts[2] && stmts[3]);
    cg_ir_function_set_body(func, block_of(&env, stmts, 4, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    /* Two mutable events (data at line 7, alias at line 8) and one proven
     * overlap pair. */
    CG_TEST_ASSERT_EQ_INT(runner, 2, cg_borrow_event_count(chain.borrows));
    const cg_borrow_event_t *first = cg_borrow_event_at(chain.borrows, 0);
    const cg_borrow_event_t *second = cg_borrow_event_at(chain.borrows, 1);
    CG_TEST_ASSERT(runner, first != NULL && second != NULL);
    if (first == NULL || second == NULL) {
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, first->kind == CG_BORROW_MUTABLE);
    CG_TEST_ASSERT(runner, second->kind == CG_BORROW_MUTABLE);
    CG_TEST_ASSERT(runner, first->variable == data && second->variable == alias);
    CG_TEST_ASSERT(runner, first->resource == second->resource);
    CG_TEST_ASSERT_EQ_INT(runner, 7, first->site.begin.line);
    CG_TEST_ASSERT_EQ_INT(runner, 8, second->site.begin.line);
    CG_TEST_ASSERT_EQ_INT(runner, 1, cg_borrow_conflict_count(chain.borrows));
    const cg_borrow_conflict_t *conflict = cg_borrow_conflict_at(chain.borrows, 0);
    CG_TEST_ASSERT(runner, conflict != NULL);
    if (conflict == NULL) {
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, conflict->overlap == CG_BORROW_OVERLAP_PROVEN);
    CG_TEST_ASSERT(runner, conflict->first == 0 && conflict->second == 1);

    /* Checked and strict report the definite conflict; inference reports
     * nothing. */
    cg_diag_report_t *strict = cg_borrow_scan(chain.borrows, CG_BORROW_POLICY_STRICT);
    CG_TEST_ASSERT(runner, strict != NULL && strict->finding_count == 1);
    if (strict != NULL && strict->finding_count == 1) {
        const cg_diag_finding_t *finding = &strict->findings[0];
        CG_TEST_ASSERT(runner, finding->kind == CG_DIAG_CONFLICTING_BORROW);
        CG_TEST_ASSERT(runner, finding->severity == CG_DIAG_SEVERITY_WARNING);
        CG_TEST_ASSERT(runner, finding->confidence == CG_DIAG_PROVEN);
        CG_TEST_ASSERT(runner, finding->category == CG_DIAG_CATEGORY_OWNERSHIP);
        CG_TEST_ASSERT(runner, finding->resource == conflict->resource);
        CG_TEST_ASSERT(runner, finding->has_related);
        CG_TEST_ASSERT_EQ_INT(runner, 7, finding->related.begin.line);
        CG_TEST_ASSERT_EQ_INT(runner, 8, finding->location.begin.line);
        CG_TEST_ASSERT(runner,
                       finding->expression != NULL && strcmp(finding->expression, "alias") == 0);
    }
    cg_diag_report_free(strict);
    cg_diag_report_t *checked = cg_borrow_scan(chain.borrows, CG_BORROW_POLICY_CHECKED);
    CG_TEST_ASSERT(runner, checked != NULL && checked->finding_count == 1);
    cg_diag_report_free(checked);
    cg_diag_report_t *inference = cg_borrow_scan(chain.borrows, CG_BORROW_POLICY_INFERENCE);
    CG_TEST_ASSERT(runner, inference != NULL && inference->finding_count == 0);
    cg_diag_report_free(inference);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* A read and a write of one resource through different variables: the
 * mutable-immutable overlap the exclusive-borrow policy rejects. */
static int test_mutable_immutable_same_block(cg_test_runner_t *runner) {
    borrow_env_t env;
    borrow_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "read_then_write");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *data = add_local(&env, func, "data", env.ptr_type, 3);
    cg_ir_variable_t *alias = add_local(&env, func, "alias", env.ptr_type, 4);
    cg_ir_variable_t *value_a = add_local(&env, func, "value_a", env.int_type, 5);
    CG_TEST_ASSERT(runner, data != NULL && alias != NULL && value_a != NULL);
    cg_ir_stmt_t *stmts[4];
    stmts[0] = alloc_assign(&env, data, 6);
    stmts[1] = copy_assign(&env, alias, data, 7);
    stmts[2] = read_deref_assign(&env, value_a, data, 8);
    stmts[3] = deref_assign(&env, alias, 9);
    CG_TEST_ASSERT(runner, stmts[0] && stmts[1] && stmts[2] && stmts[3]);
    cg_ir_function_set_body(func, block_of(&env, stmts, 4, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    CG_TEST_ASSERT_EQ_INT(runner, 2, cg_borrow_event_count(chain.borrows));
    const cg_borrow_event_t *first = cg_borrow_event_at(chain.borrows, 0);
    const cg_borrow_event_t *second = cg_borrow_event_at(chain.borrows, 1);
    CG_TEST_ASSERT(runner, first != NULL && second != NULL);
    if (first == NULL || second == NULL) {
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, first->kind == CG_BORROW_IMMUTABLE);
    CG_TEST_ASSERT(runner, second->kind == CG_BORROW_MUTABLE);
    CG_TEST_ASSERT_EQ_INT(runner, 1, cg_borrow_conflict_count(chain.borrows));
    const cg_borrow_conflict_t *conflict = cg_borrow_conflict_at(chain.borrows, 0);
    CG_TEST_ASSERT(runner, conflict != NULL && conflict->overlap == CG_BORROW_OVERLAP_PROVEN);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* Two reads of one resource through different variables: simultaneous
 * immutable borrows are permitted — no overlap pair. */
static int test_immutable_immutable_permitted(cg_test_runner_t *runner) {
    borrow_env_t env;
    borrow_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "two_reads");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *data = add_local(&env, func, "data", env.ptr_type, 3);
    cg_ir_variable_t *alias = add_local(&env, func, "alias", env.ptr_type, 4);
    cg_ir_variable_t *value_a = add_local(&env, func, "value_a", env.int_type, 5);
    cg_ir_variable_t *value_b = add_local(&env, func, "value_b", env.int_type, 6);
    CG_TEST_ASSERT(runner, data != NULL && alias != NULL && value_a != NULL && value_b != NULL);
    cg_ir_stmt_t *stmts[4];
    stmts[0] = alloc_assign(&env, data, 7);
    stmts[1] = copy_assign(&env, alias, data, 8);
    stmts[2] = read_deref_assign(&env, value_a, data, 9);
    stmts[3] = read_deref_assign(&env, value_b, alias, 10);
    CG_TEST_ASSERT(runner, stmts[0] && stmts[1] && stmts[2] && stmts[3]);
    cg_ir_function_set_body(func, block_of(&env, stmts, 4, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    CG_TEST_ASSERT_EQ_INT(runner, 2, cg_borrow_event_count(chain.borrows));
    const cg_borrow_event_t *first = cg_borrow_event_at(chain.borrows, 0);
    const cg_borrow_event_t *second = cg_borrow_event_at(chain.borrows, 1);
    CG_TEST_ASSERT(runner, first != NULL && second != NULL);
    if (first == NULL || second == NULL) {
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, first->kind == CG_BORROW_IMMUTABLE);
    CG_TEST_ASSERT(runner, second->kind == CG_BORROW_IMMUTABLE);
    CG_TEST_ASSERT_EQ_INT(runner, 0, cg_borrow_conflict_count(chain.borrows));

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* Sequential writes through one pointer: a reborrow of the same variable,
 * not an exclusive-borrow violation. */
static int test_same_variable_reborrow_permitted(cg_test_runner_t *runner) {
    borrow_env_t env;
    borrow_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "sequential_writes");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *data = add_local(&env, func, "data", env.ptr_type, 3);
    CG_TEST_ASSERT(runner, data != NULL);
    cg_ir_stmt_t *stmts[3];
    stmts[0] = alloc_assign(&env, data, 4);
    stmts[1] = deref_assign(&env, data, 5);
    stmts[2] = deref_assign(&env, data, 6);
    CG_TEST_ASSERT(runner, stmts[0] && stmts[1] && stmts[2]);
    cg_ir_function_set_body(func, block_of(&env, stmts, 3, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    CG_TEST_ASSERT_EQ_INT(runner, 2, cg_borrow_event_count(chain.borrows));
    CG_TEST_ASSERT_EQ_INT(runner, 0, cg_borrow_conflict_count(chain.borrows));

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* Writes to two distinct resources never conflict, even through different
 * variables in one block. */
static int test_disjoint_resources_no_conflict(cg_test_runner_t *runner) {
    borrow_env_t env;
    borrow_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "disjoint");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *data = add_local(&env, func, "data", env.ptr_type, 3);
    cg_ir_variable_t *other = add_local(&env, func, "other", env.ptr_type, 4);
    CG_TEST_ASSERT(runner, data != NULL && other != NULL);
    cg_ir_stmt_t *stmts[4];
    stmts[0] = alloc_assign(&env, data, 5);
    stmts[1] = alloc_assign(&env, other, 6);
    stmts[2] = deref_assign(&env, data, 7);
    stmts[3] = deref_assign(&env, other, 8);
    CG_TEST_ASSERT(runner, stmts[0] && stmts[1] && stmts[2] && stmts[3]);
    cg_ir_function_set_body(func, block_of(&env, stmts, 4, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    CG_TEST_ASSERT_EQ_INT(runner, 2, cg_borrow_event_count(chain.borrows));
    CG_TEST_ASSERT_EQ_INT(runner, 0, cg_borrow_conflict_count(chain.borrows));

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* A write in one conditional branch and a write after the merge: the blocks
 * are mutually reachable, so the pair is a may-overlap — reported by strict
 * only, at Potential confidence. */
static int test_cross_block_potential(cg_test_runner_t *runner) {
    borrow_env_t env;
    borrow_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "conditional_write");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *data = add_local(&env, func, "data", env.ptr_type, 3);
    cg_ir_variable_t *alias = add_local(&env, func, "alias", env.ptr_type, 4);
    cg_ir_variable_t *cond = add_param(&env, func, "cond", env.int_type, 5);
    CG_TEST_ASSERT(runner, data != NULL && alias != NULL && cond != NULL);
    cg_ir_stmt_t *branch_stmt = deref_assign(&env, data, 7);
    CG_TEST_ASSERT(runner, branch_stmt != NULL);
    cg_ir_stmt_t *branch = block_of(&env, &branch_stmt, 1, 6);
    CG_TEST_ASSERT(runner, branch != NULL);
    cg_ir_expr_t *cond_expr = var_ref(&env, cond, 8);
    CG_TEST_ASSERT(runner, cond_expr != NULL);
    cg_ir_stmt_t *if_stmt = cg_ir_stmt_if(env.module, cond_expr, branch, NULL, span_on_line(9));
    cg_ir_stmt_t *tail_stmt = deref_assign(&env, alias, 10);
    CG_TEST_ASSERT(runner, tail_stmt != NULL);
    cg_ir_stmt_t *stmts[4];
    stmts[0] = alloc_assign(&env, data, 4);
    stmts[1] = copy_assign(&env, alias, data, 5);
    stmts[2] = if_stmt;
    stmts[3] = tail_stmt;
    CG_TEST_ASSERT(runner, stmts[0] && stmts[1] && stmts[2] && stmts[3]);
    cg_ir_function_set_body(func, block_of(&env, stmts, 4, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    CG_TEST_ASSERT_EQ_INT(runner, 2, cg_borrow_event_count(chain.borrows));
    CG_TEST_ASSERT_EQ_INT(runner, 1, cg_borrow_conflict_count(chain.borrows));
    const cg_borrow_conflict_t *conflict = cg_borrow_conflict_at(chain.borrows, 0);
    CG_TEST_ASSERT(runner, conflict != NULL);
    if (conflict == NULL) {
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, conflict->overlap == CG_BORROW_OVERLAP_POTENTIAL);

    /* Strict reports the may-overlap at Potential confidence; checked and
     * inference stay silent. */
    cg_diag_report_t *strict = cg_borrow_scan(chain.borrows, CG_BORROW_POLICY_STRICT);
    CG_TEST_ASSERT(runner, strict != NULL && strict->finding_count == 1);
    if (strict != NULL && strict->finding_count == 1) {
        CG_TEST_ASSERT(runner, strict->findings[0].confidence == CG_DIAG_POTENTIAL);
        CG_TEST_ASSERT(runner, strict->findings[0].category == CG_DIAG_CATEGORY_OWNERSHIP);
    }
    cg_diag_report_free(strict);
    cg_diag_report_t *checked = cg_borrow_scan(chain.borrows, CG_BORROW_POLICY_CHECKED);
    CG_TEST_ASSERT(runner, checked != NULL && checked->finding_count == 0);
    cg_diag_report_free(checked);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* Accesses the layer does not model record no events: a pointer passed as a
 * call argument (borrowed-parameter modeling is out of scope), a write
 * through an unresolved base, and accesses to stack storage. */
static int test_unmodeled_accesses_record_nothing(cg_test_runner_t *runner) {
    borrow_env_t env;
    borrow_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "unmodeled");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *data = add_local(&env, func, "data", env.ptr_type, 3);
    cg_ir_variable_t *stack_var = add_local(&env, func, "stack_var", env.int_type, 4);
    cg_ir_variable_t *stack_ptr = add_local(&env, func, "stack_ptr", env.ptr_type, 5);
    CG_TEST_ASSERT(runner, data != NULL && stack_var != NULL && stack_ptr != NULL);
    cg_ir_expr_t *stack_addr =
        cg_ir_expr_addr_of(env.module, var_ref(&env, stack_var, 6), span_on_line(6));
    cg_ir_stmt_t *stack_init = stack_addr != NULL
                                   ? cg_ir_stmt_assign(env.module, var_ref(&env, stack_ptr, 6),
                                                       stack_addr, span_on_line(6))
                                   : NULL;
    cg_ir_stmt_t *stack_write = deref_assign(&env, stack_ptr, 7);
    cg_ir_stmt_t *pass_stmt = call_arg_stmt(&env, "foo", var_ref(&env, data, 8), 8);
    cg_ir_stmt_t *unresolved_write = deref_call_assign(&env, 9);
    cg_ir_stmt_t *free_p = free_stmt(&env, var_ref(&env, data, 10), 10);
    CG_TEST_ASSERT(runner, stack_init != NULL && stack_write != NULL && pass_stmt != NULL &&
                               unresolved_write != NULL && free_p != NULL);
    cg_ir_stmt_t *stmts[6];
    stmts[0] = alloc_assign(&env, data, 3);
    stmts[1] = stack_init;
    stmts[2] = stack_write;
    stmts[3] = pass_stmt;
    stmts[4] = unresolved_write;
    stmts[5] = free_p;
    cg_ir_function_set_body(func, block_of(&env, stmts, 6, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    /* No events: the stack write is not a resource access, the call
     * argument records nothing (borrowed-parameter modeling is out of
     * scope), and the write through the unresolved base has no variable to
     * attribute. */
    CG_TEST_ASSERT_EQ_INT(runner, 0, cg_borrow_event_count(chain.borrows));
    CG_TEST_ASSERT_EQ_INT(runner, 0, cg_borrow_conflict_count(chain.borrows));

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* A write through `p` plus the same accesses the unmodeled test covers:
 * exactly the one modeled access records an event. */
static int test_modeled_access_records_event(cg_test_runner_t *runner) {
    borrow_env_t env;
    borrow_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "modeled");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *data = add_local(&env, func, "data", env.ptr_type, 3);
    cg_ir_variable_t *alias = add_local(&env, func, "alias", env.ptr_type, 4);
    CG_TEST_ASSERT(runner, data != NULL && alias != NULL);
    cg_ir_stmt_t *pass_stmt = call_arg_stmt(&env, "foo", var_ref(&env, alias, 5), 5);
    cg_ir_stmt_t *write_alias = deref_assign(&env, alias, 6);
    CG_TEST_ASSERT(runner, pass_stmt != NULL && write_alias != NULL);
    cg_ir_stmt_t *stmts[4];
    stmts[0] = alloc_assign(&env, data, 3);
    stmts[1] = copy_assign(&env, alias, data, 4);
    stmts[2] = pass_stmt;
    stmts[3] = write_alias;
    CG_TEST_ASSERT(runner, stmts[0] && stmts[1] && stmts[2] && stmts[3]);
    /* The body mixes the modeled write with the unmodeled call argument:
     * exactly the write records an event (the pin below counts one). */
    cg_ir_function_set_body(func, block_of(&env, stmts, 4, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    CG_TEST_ASSERT_EQ_INT(runner, 1, cg_borrow_event_count(chain.borrows));
    const cg_borrow_event_t *event = cg_borrow_event_at(chain.borrows, 0);
    CG_TEST_ASSERT(runner, event != NULL && event->kind == CG_BORROW_MUTABLE);
    CG_TEST_ASSERT(runner, event != NULL && event->variable == alias);
    CG_TEST_ASSERT_EQ_INT(runner, 0, cg_borrow_conflict_count(chain.borrows));

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* The explanation of a borrow finding: the stable identifier, the policy
 * category tags, both access locations, the pointer name, and the resource's
 * ownership explanation. */
static int test_explain(cg_test_runner_t *runner) {
    CG_TEST_ASSERT_EQ_INT(runner, 1, cg_diag_id(CG_DIAG_CONFLICTING_BORROW) != NULL);
    CG_TEST_ASSERT_STR_CONTAINS(runner, cg_diag_id(CG_DIAG_CONFLICTING_BORROW),
                                "CGRD-CONFLICTING-BORROW");

    borrow_env_t env;
    borrow_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "explain_case");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *data = add_local(&env, func, "data", env.ptr_type, 3);
    cg_ir_variable_t *alias = add_local(&env, func, "alias", env.ptr_type, 4);
    CG_TEST_ASSERT(runner, data != NULL && alias != NULL);
    cg_ir_stmt_t *stmts[4];
    stmts[0] = alloc_assign(&env, data, 5);
    stmts[1] = copy_assign(&env, alias, data, 6);
    stmts[2] = deref_assign(&env, data, 7);
    stmts[3] = deref_assign(&env, alias, 8);
    CG_TEST_ASSERT(runner, stmts[0] && stmts[1] && stmts[2] && stmts[3]);
    cg_ir_function_set_body(func, block_of(&env, stmts, 4, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    cg_diag_report_t *report = cg_borrow_scan(chain.borrows, CG_BORROW_POLICY_STRICT);
    CG_TEST_ASSERT(runner, report != NULL && report->finding_count == 1);
    if (report == NULL || report->finding_count != 1) {
        cg_diag_report_free(report);
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    char *explain = cg_diag_explain(report, 0);
    CG_TEST_ASSERT(runner, explain != NULL);
    if (explain != NULL) {
        CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "CGRD-CONFLICTING-BORROW");
        CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "Ownership policy violation");
        CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "Warning");
        CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "Proven under model");
        CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "alias");
        CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "First borrow");
        CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "Overlapping access");
        CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "Suggested correction");
        free(explain);
    }
    cg_diag_report_free(report);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* Two solves over the same solution produce identical events and conflicts
 * (the enumeration order is deterministic). */
static int test_determinism(cg_test_runner_t *runner) {
    borrow_env_t env;
    borrow_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "determinism");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *data = add_local(&env, func, "data", env.ptr_type, 3);
    cg_ir_variable_t *alias = add_local(&env, func, "alias", env.ptr_type, 4);
    CG_TEST_ASSERT(runner, data != NULL && alias != NULL);
    cg_ir_stmt_t *stmts[4];
    stmts[0] = alloc_assign(&env, data, 5);
    stmts[1] = copy_assign(&env, alias, data, 6);
    stmts[2] = deref_assign(&env, data, 7);
    stmts[3] = deref_assign(&env, alias, 8);
    CG_TEST_ASSERT(runner, stmts[0] && stmts[1] && stmts[2] && stmts[3]);
    cg_ir_function_set_body(func, block_of(&env, stmts, 4, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    cg_borrow_solution_t *second = cg_borrow_solve(chain.ownership);
    CG_TEST_ASSERT(runner, second != NULL);
    if (second == NULL) {
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    bool same = cg_borrow_event_count(second) == cg_borrow_event_count(chain.borrows) &&
                cg_borrow_conflict_count(second) == cg_borrow_conflict_count(chain.borrows);
    for (size_t idx = 0; same && idx < cg_borrow_event_count(chain.borrows); idx++) {
        const cg_borrow_event_t *left = cg_borrow_event_at(chain.borrows, idx);
        const cg_borrow_event_t *right = cg_borrow_event_at(second, idx);
        same = left != NULL && right != NULL && left->kind == right->kind &&
               left->function == right->function && left->block == right->block &&
               left->stmt_index == right->stmt_index && left->resource == right->resource &&
               left->variable == right->variable;
    }
    for (size_t idx = 0; same && idx < cg_borrow_conflict_count(chain.borrows); idx++) {
        const cg_borrow_conflict_t *left = cg_borrow_conflict_at(chain.borrows, idx);
        const cg_borrow_conflict_t *right = cg_borrow_conflict_at(second, idx);
        same = left != NULL && right != NULL && left->overlap == right->overlap &&
               left->resource == right->resource && left->first == right->first &&
               left->second == right->second;
    }
    CG_TEST_ASSERT_EQ_INT(runner, 1, same ? 1 : 0);
    cg_borrow_solution_free(second);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* Non-lexical termination within one block: the view read ends before the
 * data write because `view` is never used again (the non-lexical lifetime
 * pattern) — the lexical model still records the pair, the liveness-backed
 * solve does not. */
static int test_nll_same_block_terminates(cg_test_runner_t *runner) {
    borrow_env_t env;
    borrow_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "nll_same_block");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *data = add_local(&env, func, "data", env.ptr_type, 3);
    cg_ir_variable_t *view = add_local(&env, func, "view", env.ptr_type, 4);
    cg_ir_variable_t *value = add_local(&env, func, "value", env.int_type, 5);
    CG_TEST_ASSERT(runner, data != NULL && view != NULL && value != NULL);
    /* data = malloc(10); view = data; value = *view; *data = 1;
     * free(data); */
    cg_ir_stmt_t *stmts[5];
    stmts[0] = alloc_assign(&env, data, 6);
    stmts[1] = copy_assign(&env, view, data, 7);
    stmts[2] = read_deref_assign(&env, value, view, 8);
    stmts[3] = deref_assign(&env, data, 9);
    stmts[4] = free_stmt(&env, var_ref(&env, data, 10), 10);
    CG_TEST_ASSERT(runner, stmts[0] && stmts[1] && stmts[2] && stmts[3] && stmts[4]);
    cg_ir_function_set_body(func, block_of(&env, stmts, 5, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    /* The lexical model records the view-read/data-write pair. */
    CG_TEST_ASSERT_EQ_INT(runner, 2, cg_borrow_event_count(chain.borrows));
    CG_TEST_ASSERT_EQ_INT(runner, 1, cg_borrow_conflict_count(chain.borrows));

    /* The liveness-backed solve terminates the view borrow at its last use
     * (statement 2): the later write does not overlap it. */
    cg_lifetime_solution_t *lifetimes = cg_lifetime_solve(chain.ownership);
    cg_borrow_solution_t *nll =
        lifetimes != NULL ? cg_borrow_solve_with_lifetimes(chain.ownership, lifetimes) : NULL;
    CG_TEST_ASSERT(runner, nll != NULL);
    if (nll != NULL) {
        CG_TEST_ASSERT_EQ_INT(runner, 2, cg_borrow_event_count(nll));
        CG_TEST_ASSERT_EQ_INT(runner, 0, cg_borrow_conflict_count(nll));
        cg_borrow_solution_free(nll);
    }
    cg_lifetime_solution_free(lifetimes);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* The non-lexical model keeps a pair when the earlier borrow's variable is
 * used again after the later access: `view` re-read after the write extends
 * its region over the write. The lexical model records one more pair (the
 * write and the second view read), the liveness-backed solve drops it. */
static int test_nll_same_block_retains(cg_test_runner_t *runner) {
    borrow_env_t env;
    borrow_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "nll_retains");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *data = add_local(&env, func, "data", env.ptr_type, 3);
    cg_ir_variable_t *view = add_local(&env, func, "view", env.ptr_type, 4);
    cg_ir_variable_t *value_a = add_local(&env, func, "value_a", env.int_type, 5);
    cg_ir_variable_t *value_b = add_local(&env, func, "value_b", env.int_type, 6);
    CG_TEST_ASSERT(runner, data != NULL && view != NULL && value_a != NULL && value_b != NULL);
    /* data = malloc(10); view = data; value_a = *view; *data = 1;
     * value_b = *view; */
    cg_ir_stmt_t *stmts[5];
    stmts[0] = alloc_assign(&env, data, 7);
    stmts[1] = copy_assign(&env, view, data, 8);
    stmts[2] = read_deref_assign(&env, value_a, view, 9);
    stmts[3] = deref_assign(&env, data, 10);
    stmts[4] = read_deref_assign(&env, value_b, view, 11);
    CG_TEST_ASSERT(runner, stmts[0] && stmts[1] && stmts[2] && stmts[3] && stmts[4]);
    cg_ir_function_set_body(func, block_of(&env, stmts, 5, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    /* Three events (two view reads, one data write); the lexical model
     * records both overlapping pairs. */
    CG_TEST_ASSERT_EQ_INT(runner, 3, cg_borrow_event_count(chain.borrows));
    CG_TEST_ASSERT_EQ_INT(runner, 2, cg_borrow_conflict_count(chain.borrows));

    /* The liveness-backed solve keeps the first pair (the view borrow is
     * still live at the write — `view` is used again after it) and drops
     * the write/second-read pair (the data borrow ended at the write). */
    cg_lifetime_solution_t *lifetimes = cg_lifetime_solve(chain.ownership);
    cg_borrow_solution_t *nll =
        lifetimes != NULL ? cg_borrow_solve_with_lifetimes(chain.ownership, lifetimes) : NULL;
    CG_TEST_ASSERT(runner, nll != NULL);
    if (nll != NULL) {
        CG_TEST_ASSERT_EQ_INT(runner, 3, cg_borrow_event_count(nll));
        CG_TEST_ASSERT_EQ_INT(runner, 1, cg_borrow_conflict_count(nll));
        const cg_borrow_conflict_t *conflict = cg_borrow_conflict_at(nll, 0);
        CG_TEST_ASSERT(runner, conflict != NULL && conflict->overlap == CG_BORROW_OVERLAP_PROVEN);
        cg_borrow_solution_free(nll);
    }
    cg_lifetime_solution_free(lifetimes);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* Non-lexical termination across blocks: the data write happens in the
 * conditional branch and `data` is never used again — the alias write after
 * the merge does not overlap the (ended) data borrow. The lexical model
 * records the may-overlap. */
static int test_nll_cross_block_terminates(cg_test_runner_t *runner) {
    borrow_env_t env;
    borrow_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "nll_cross_block");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *data = add_local(&env, func, "data", env.ptr_type, 3);
    cg_ir_variable_t *alias = add_local(&env, func, "alias", env.ptr_type, 4);
    cg_ir_variable_t *cond = add_param(&env, func, "cond", env.int_type, 5);
    CG_TEST_ASSERT(runner, data != NULL && alias != NULL && cond != NULL);
    cg_ir_stmt_t *branch_stmt = deref_assign(&env, data, 8);
    CG_TEST_ASSERT(runner, branch_stmt != NULL);
    cg_ir_stmt_t *branch = block_of(&env, &branch_stmt, 1, 7);
    cg_ir_expr_t *cond_expr = var_ref(&env, cond, 9);
    CG_TEST_ASSERT(runner, branch != NULL && cond_expr != NULL);
    cg_ir_stmt_t *if_stmt = cg_ir_stmt_if(env.module, cond_expr, branch, NULL, span_on_line(10));
    cg_ir_stmt_t *tail_stmt = deref_assign(&env, alias, 11);
    CG_TEST_ASSERT(runner, tail_stmt != NULL);
    cg_ir_stmt_t *stmts[4];
    stmts[0] = alloc_assign(&env, data, 4);
    stmts[1] = copy_assign(&env, alias, data, 5);
    stmts[2] = if_stmt;
    stmts[3] = tail_stmt;
    CG_TEST_ASSERT(runner, stmts[0] && stmts[1] && stmts[2] && stmts[3]);
    cg_ir_function_set_body(func, block_of(&env, stmts, 4, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    /* The lexical model records the branch/tail may-overlap. */
    CG_TEST_ASSERT_EQ_INT(runner, 2, cg_borrow_event_count(chain.borrows));
    CG_TEST_ASSERT_EQ_INT(runner, 1, cg_borrow_conflict_count(chain.borrows));

    /* The liveness-backed solve drops it: `data` is not used in or after
     * the tail block, so the branch's borrow ended before the tail write. */
    cg_lifetime_solution_t *lifetimes = cg_lifetime_solve(chain.ownership);
    cg_borrow_solution_t *nll =
        lifetimes != NULL ? cg_borrow_solve_with_lifetimes(chain.ownership, lifetimes) : NULL;
    CG_TEST_ASSERT(runner, nll != NULL);
    if (nll != NULL) {
        CG_TEST_ASSERT_EQ_INT(runner, 2, cg_borrow_event_count(nll));
        CG_TEST_ASSERT_EQ_INT(runner, 0, cg_borrow_conflict_count(nll));
        cg_borrow_solution_free(nll);
    }
    cg_lifetime_solution_free(lifetimes);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* The non-lexical model keeps a cross-block pair when the earlier borrow's
 * variable is used at or after the later access: the tail block re-reads
 * `data` after the alias write, so the branch's borrow may still be live at
 * the tail write. The same-block alias-read/data pair in the tail is dropped
 * (the data borrow there starts and ends within the tail block, after the
 * alias write — the pair's earlier variable, `alias`, is not used again). */
static int test_nll_cross_block_retains(cg_test_runner_t *runner) {
    borrow_env_t env;
    borrow_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "nll_cross_retains");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *data = add_local(&env, func, "data", env.ptr_type, 3);
    cg_ir_variable_t *alias = add_local(&env, func, "alias", env.ptr_type, 4);
    cg_ir_variable_t *value = add_local(&env, func, "value", env.int_type, 5);
    cg_ir_variable_t *cond = add_param(&env, func, "cond", env.int_type, 6);
    CG_TEST_ASSERT(runner, data != NULL && alias != NULL && value != NULL && cond != NULL);
    cg_ir_stmt_t *branch_stmt = deref_assign(&env, data, 9);
    CG_TEST_ASSERT(runner, branch_stmt != NULL);
    cg_ir_stmt_t *branch = block_of(&env, &branch_stmt, 1, 8);
    cg_ir_expr_t *cond_expr = var_ref(&env, cond, 10);
    CG_TEST_ASSERT(runner, branch != NULL && cond_expr != NULL);
    cg_ir_stmt_t *if_stmt = cg_ir_stmt_if(env.module, cond_expr, branch, NULL, span_on_line(11));
    cg_ir_stmt_t *tail_stmt = deref_assign(&env, alias, 12);
    cg_ir_stmt_t *tail_read = read_deref_assign(&env, value, data, 13);
    CG_TEST_ASSERT(runner, tail_stmt != NULL && tail_read != NULL);
    cg_ir_stmt_t *stmts[5];
    stmts[0] = alloc_assign(&env, data, 4);
    stmts[1] = copy_assign(&env, alias, data, 5);
    stmts[2] = if_stmt;
    stmts[3] = tail_stmt;
    stmts[4] = tail_read;
    CG_TEST_ASSERT(runner, stmts[0] && stmts[1] && stmts[2] && stmts[3] && stmts[4]);
    cg_ir_function_set_body(func, block_of(&env, stmts, 5, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    /* Three events (branch write, tail write, tail read); the lexical model
     * records the cross-block may-overlap and the tail same-block pair. */
    CG_TEST_ASSERT_EQ_INT(runner, 3, cg_borrow_event_count(chain.borrows));
    CG_TEST_ASSERT_EQ_INT(runner, 2, cg_borrow_conflict_count(chain.borrows));

    /* The liveness-backed solve keeps the cross-block pair (the tail re-read
     * keeps `data`'s branch borrow possibly live at the tail write) and drops
     * the tail pair (`alias` is not used after the tail write). */
    cg_lifetime_solution_t *lifetimes = cg_lifetime_solve(chain.ownership);
    cg_borrow_solution_t *nll =
        lifetimes != NULL ? cg_borrow_solve_with_lifetimes(chain.ownership, lifetimes) : NULL;
    CG_TEST_ASSERT(runner, nll != NULL);
    if (nll != NULL) {
        CG_TEST_ASSERT_EQ_INT(runner, 3, cg_borrow_event_count(nll));
        CG_TEST_ASSERT_EQ_INT(runner, 1, cg_borrow_conflict_count(nll));
        const cg_borrow_conflict_t *conflict = cg_borrow_conflict_at(nll, 0);
        CG_TEST_ASSERT(runner,
                       conflict != NULL && conflict->overlap == CG_BORROW_OVERLAP_POTENTIAL);
        cg_borrow_solution_free(nll);
    }
    cg_lifetime_solution_free(lifetimes);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* The lifetime linkage is validated: a foreign lifetime solution is
 * rejected, NULL runs the lexical model (identical facts), and a NULL
 * ownership solution answers NULL. */
static int test_nll_validation(cg_test_runner_t *runner) {
    borrow_env_t env_a;
    borrow_env_t env_b;
    borrow_chain_t chain_a;
    borrow_chain_t chain_b;
    CG_TEST_ASSERT(runner, env_init(&env_a));
    CG_TEST_ASSERT(runner, env_init(&env_b));
    cg_ir_function_t *func_a = add_function(&env_a, "case_a");
    cg_ir_function_t *func_b = add_function(&env_b, "case_b");
    CG_TEST_ASSERT(runner, func_a != NULL && func_b != NULL);
    cg_ir_variable_t *data_a = add_local(&env_a, func_a, "data", env_a.ptr_type, 3);
    cg_ir_variable_t *alias_a = add_local(&env_a, func_a, "alias", env_a.ptr_type, 4);
    cg_ir_variable_t *data_b = add_local(&env_b, func_b, "data", env_b.ptr_type, 3);
    CG_TEST_ASSERT(runner, data_a != NULL && alias_a != NULL && data_b != NULL);
    cg_ir_stmt_t *stmts_a[3];
    stmts_a[0] = alloc_assign(&env_a, data_a, 5);
    stmts_a[1] = copy_assign(&env_a, alias_a, data_a, 6);
    stmts_a[2] = deref_assign(&env_a, alias_a, 7);
    cg_ir_stmt_t *stmts_b[2];
    stmts_b[0] = alloc_assign(&env_b, data_b, 5);
    stmts_b[1] = deref_assign(&env_b, data_b, 6);
    CG_TEST_ASSERT(runner, stmts_a[0] && stmts_a[1] && stmts_a[2] && stmts_b[0] && stmts_b[1]);
    cg_ir_function_set_body(func_a, block_of(&env_a, stmts_a, 3, 2));
    cg_ir_function_set_body(func_b, block_of(&env_b, stmts_b, 2, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env_a, func_a));
    CG_TEST_ASSERT(runner, env_add_cfg(&env_b, func_b));
    CG_TEST_ASSERT(runner, chain_solve(&env_a, &chain_a));
    CG_TEST_ASSERT(runner, chain_solve(&env_b, &chain_b));

    /* A foreign lifetime solution is rejected. */
    cg_lifetime_solution_t *foreign = cg_lifetime_solve(chain_b.ownership);
    CG_TEST_ASSERT(runner, foreign != NULL);
    CG_TEST_ASSERT(runner, cg_borrow_solve_with_lifetimes(chain_a.ownership, foreign) == NULL);

    /* NULL runs the lexical model: identical events and conflicts. */
    cg_borrow_solution_t *lexical = cg_borrow_solve_with_lifetimes(chain_a.ownership, NULL);
    CG_TEST_ASSERT(runner, lexical != NULL);
    if (lexical != NULL) {
        bool same = cg_borrow_event_count(lexical) == cg_borrow_event_count(chain_a.borrows) &&
                    cg_borrow_conflict_count(lexical) == cg_borrow_conflict_count(chain_a.borrows);
        CG_TEST_ASSERT_EQ_INT(runner, 1, same ? 1 : 0);
        cg_borrow_solution_free(lexical);
    }

    /* A NULL ownership solution answers NULL even with a lifetime solution. */
    CG_TEST_ASSERT(runner, cg_borrow_solve_with_lifetimes(NULL, foreign) == NULL);

    cg_lifetime_solution_free(foreign);
    chain_free(&chain_a);
    chain_free(&chain_b);
    env_free(&env_a);
    env_free(&env_b);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};
    CG_TEST_RUN(&runner, test_invalid_input);
    CG_TEST_RUN(&runner, test_no_resources);
    CG_TEST_RUN(&runner, test_mutable_mutable_same_block);
    CG_TEST_RUN(&runner, test_mutable_immutable_same_block);
    CG_TEST_RUN(&runner, test_immutable_immutable_permitted);
    CG_TEST_RUN(&runner, test_same_variable_reborrow_permitted);
    CG_TEST_RUN(&runner, test_disjoint_resources_no_conflict);
    CG_TEST_RUN(&runner, test_cross_block_potential);
    CG_TEST_RUN(&runner, test_unmodeled_accesses_record_nothing);
    CG_TEST_RUN(&runner, test_modeled_access_records_event);
    CG_TEST_RUN(&runner, test_explain);
    CG_TEST_RUN(&runner, test_determinism);
    CG_TEST_RUN(&runner, test_nll_same_block_terminates);
    CG_TEST_RUN(&runner, test_nll_same_block_retains);
    CG_TEST_RUN(&runner, test_nll_cross_block_terminates);
    CG_TEST_RUN(&runner, test_nll_cross_block_retains);
    CG_TEST_RUN(&runner, test_nll_validation);
    printf("unit_borrow: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}

// NOLINTEND(readability-function-cognitive-complexity)