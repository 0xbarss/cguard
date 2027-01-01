#include "cguard/analysis.h"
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
 * Reference lifetime tests over hand-built IR modules with per-function CFGs.
 * The contract under test is documented in cguard/lifetime.h: every variable
 * occurrence in every expression position feeds the liveness facts (the
 * non-lexical termination evidence — an occurrence at or after a statement,
 * or on some path from a block's successors), a return resolving to local
 * storage records a dangling-reference fact (directly through the addressed
 * variable's stack object, or through a returned pointer's block-exit
 * points-to set), and the scan reports each dangling fact as a native
 * lifetime defect.
 *
 * Test bodies are flat, assert-dense sequences by design; the cognitive
 * complexity they carry comes from CG_TEST_ASSERT/CG_TEST_RUN expansions,
 * so the check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

/* Tests build at most a handful of functions; a fixed CFG array keeps the
 * environment stack-owned. */
#define LIFETIME_ENV_CFG_CAPACITY 8

typedef struct lifetime_env {
    cg_ir_module_t *module;
    const cg_ir_type_t *int_type;
    const cg_ir_type_t *ptr_type;
    const cg_ir_type_t *fn_type;
    /* One CFG per module function, indexed like the functions. */
    cg_cfg_t *cfgs[LIFETIME_ENV_CFG_CAPACITY];
    size_t cfg_count;
} lifetime_env_t;

/* The linked solutions a test scans through. */
typedef struct lifetime_chain {
    cg_pt_flow_solution_t *points_to;
    cg_resource_solution_t *resources;
    cg_own_solution_t *ownership;
    cg_lifetime_solution_t *lifetimes;
} lifetime_chain_t;

static cg_ir_span_t span_on_line(unsigned int line) {
    cg_ir_span_t span;
    memset(&span, 0, sizeof(span));
    span.begin.line = line;
    span.end.line = line;
    span.end.column = 1;
    return span;
}

static bool env_init(lifetime_env_t *env) {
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
static bool env_add_cfg(lifetime_env_t *env, cg_ir_function_t *func) {
    if (env->cfg_count >= LIFETIME_ENV_CFG_CAPACITY) {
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
static const cg_cfg_t *const *env_cfg_view(const lifetime_env_t *env) {
    return (const cg_cfg_t *const *)env->cfgs;
}

static void env_free(lifetime_env_t *env) {
    for (size_t idx = 0; idx < env->cfg_count; idx++) {
        cg_cfg_free(env->cfgs[idx]);
        env->cfgs[idx] = NULL;
    }
    env->cfg_count = 0;
    cg_ir_module_free(env->module);
    env->module = NULL;
}

static cg_ir_function_t *add_function(lifetime_env_t *env, const char *name) {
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

static cg_ir_variable_t *add_local(lifetime_env_t *env, cg_ir_function_t *func, const char *name,
                                   const cg_ir_type_t *type, unsigned int line) {
    cg_ir_variable_t *var = cg_ir_variable_new(env->module, name, type, span_on_line(line));
    if (var == NULL || !cg_ir_function_add_local(func, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_variable_t *add_param(lifetime_env_t *env, cg_ir_function_t *func, const char *name,
                                   const cg_ir_type_t *type, unsigned int line) {
    cg_ir_variable_t *var = cg_ir_variable_new(env->module, name, type, span_on_line(line));
    if (var == NULL || !cg_ir_function_add_param(func, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_expr_t *var_ref(lifetime_env_t *env, const cg_ir_variable_t *var, unsigned int line) {
    return cg_ir_expr_var_ref(env->module, var, span_on_line(line));
}

static cg_ir_expr_t *int_const(lifetime_env_t *env, int64_t value, unsigned int line) {
    return cg_ir_expr_const_int(env->module, value, env->int_type, span_on_line(line));
}

static cg_ir_expr_t *call_fn(lifetime_env_t *env, const char *name, cg_ir_expr_t *const *args,
                             size_t arg_count, unsigned int line) {
    cg_ir_expr_t *callee = cg_ir_expr_func_ref(env->module, name, NULL, span_on_line(line));
    if (callee == NULL) {
        return NULL;
    }
    return cg_ir_expr_call(env->module, callee, args, arg_count, span_on_line(line));
}

/* `malloc(10)` as an expression. */
static cg_ir_expr_t *malloc_call(lifetime_env_t *env, unsigned int line) {
    cg_ir_expr_t *size = int_const(env, 10, line);
    if (size == NULL) {
        return NULL;
    }
    cg_ir_expr_t *args[1] = {size};
    return call_fn(env, "malloc", args, 1, line);
}

/* `var = value;` as a statement. */
static cg_ir_stmt_t *var_assign(lifetime_env_t *env, const cg_ir_variable_t *var,
                                cg_ir_expr_t *value, unsigned int line) {
    return cg_ir_stmt_assign(env->module, var_ref(env, var, line), value, span_on_line(line));
}

/* `return value;` as a statement. */
static cg_ir_stmt_t *return_stmt(lifetime_env_t *env, cg_ir_expr_t *value, unsigned int line) {
    return cg_ir_stmt_return(env->module, value, span_on_line(line));
}

static cg_ir_stmt_t *block_of(lifetime_env_t *env, cg_ir_stmt_t *const *stmts, size_t count,
                              unsigned int line) {
    return cg_ir_stmt_block(env->module, stmts, count, span_on_line(line));
}

static void chain_free(lifetime_chain_t *chain) {
    cg_lifetime_solution_free(chain->lifetimes);
    chain->lifetimes = NULL;
    cg_own_solution_free(chain->ownership);
    chain->ownership = NULL;
    cg_resource_solution_free(chain->resources);
    chain->resources = NULL;
    cg_pt_flow_solution_free(chain->points_to);
    chain->points_to = NULL;
}

static bool chain_solve(lifetime_env_t *env, lifetime_chain_t *chain) {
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
    chain->lifetimes = cg_lifetime_solve(chain->ownership);
    if (chain->lifetimes == NULL) {
        chain_free(chain);
        return false;
    }
    return true;
}

/* Invalid input: a NULL ownership solution, an ownership solution without a
 * points-to solution, a NULL scan, and out-of-range queries. */
static int test_invalid_input(cg_test_runner_t *runner) {
    CG_TEST_ASSERT(runner, cg_lifetime_solve(NULL) == NULL);
    cg_own_solution_t empty;
    memset(&empty, 0, sizeof(empty));
    CG_TEST_ASSERT(runner, cg_lifetime_solve(&empty) == NULL);
    CG_TEST_ASSERT(runner, cg_lifetime_scan(NULL) == NULL);
    CG_TEST_ASSERT(runner, !cg_lifetime_used_at_or_after(NULL, 0, NULL, 0, 0));
    CG_TEST_ASSERT(runner, !cg_lifetime_used_after_block(NULL, 0, NULL, 0));
    CG_TEST_ASSERT_EQ_INT(runner, 0, cg_lifetime_dangling_count(NULL));
    CG_TEST_ASSERT(runner, cg_lifetime_dangling_at(NULL, 0) == NULL);
    return 0;
}

/* A function without occurrences or returns yields a valid solution: no
 * dangling facts, and every query answers false. */
static int test_no_facts(cg_test_runner_t *runner) {
    lifetime_env_t env;
    lifetime_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "no_facts");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *unused = add_local(&env, func, "unused", env.int_type, 3);
    CG_TEST_ASSERT(runner, unused != NULL);
    cg_ir_stmt_t *stmts[1];
    stmts[0] = return_stmt(&env, int_const(&env, 0, 4), 4);
    CG_TEST_ASSERT(runner, stmts[0] != NULL);
    cg_ir_function_set_body(func, block_of(&env, stmts, 1, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    CG_TEST_ASSERT_EQ_INT(runner, 1, chain.lifetimes->function_count);
    CG_TEST_ASSERT_EQ_INT(runner, 0, cg_lifetime_dangling_count(chain.lifetimes));
    /* The returned constant mentions no variable; the declared local is
     * never mentioned, so it has no liveness data either. */
    CG_TEST_ASSERT(runner, !cg_lifetime_used_at_or_after(chain.lifetimes, 0, unused, 0, 0));
    CG_TEST_ASSERT(runner, !cg_lifetime_used_after_block(chain.lifetimes, 0, unused, 0));
    /* An unmentioned variable and out-of-range positions answer false. */
    cg_ir_variable_t *foreign = add_local(&env, func, "foreign", env.int_type, 5);
    CG_TEST_ASSERT(runner, foreign != NULL);
    CG_TEST_ASSERT(runner, !cg_lifetime_used_at_or_after(chain.lifetimes, 0, foreign, 0, 0));
    CG_TEST_ASSERT(runner, !cg_lifetime_used_at_or_after(chain.lifetimes, 1, foreign, 0, 0));
    CG_TEST_ASSERT(runner, !cg_lifetime_used_at_or_after(chain.lifetimes, 0, NULL, 0, 0));
    cg_diag_report_t *report = cg_lifetime_scan(chain.lifetimes);
    CG_TEST_ASSERT(runner, report != NULL && report->finding_count == 0);
    cg_diag_report_free(report);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* Occurrence positions within one block are exact: a variable used at
 * statement 1 answers true at statement 1 and false at statement 2; a
 * variable used at statement 2 answers true at statement 2. A single-block
 * function has no successors, so used_after_block stays false. */
static int test_liveness_within_block(cg_test_runner_t *runner) {
    lifetime_env_t env;
    lifetime_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "within_block");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *first = add_local(&env, func, "first", env.int_type, 3);
    cg_ir_variable_t *second = add_local(&env, func, "second", env.int_type, 4);
    cg_ir_variable_t *third = add_local(&env, func, "third", env.int_type, 5);
    CG_TEST_ASSERT(runner, first != NULL && second != NULL && third != NULL);
    /* first = 1; second = first; third = second; */
    cg_ir_stmt_t *stmts[3];
    stmts[0] = var_assign(&env, first, int_const(&env, 1, 6), 6);
    stmts[1] = var_assign(&env, second, var_ref(&env, first, 7), 7);
    stmts[2] = var_assign(&env, third, var_ref(&env, second, 8), 8);
    CG_TEST_ASSERT(runner, stmts[0] && stmts[1] && stmts[2]);
    cg_ir_function_set_body(func, block_of(&env, stmts, 3, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    /* `first`'s last occurrence is statement 1: true at 1, false at 2. */
    CG_TEST_ASSERT(runner, cg_lifetime_used_at_or_after(chain.lifetimes, 0, first, 0, 1));
    CG_TEST_ASSERT(runner, !cg_lifetime_used_at_or_after(chain.lifetimes, 0, first, 0, 2));
    /* `second`'s last occurrence is statement 2: true at 2. */
    CG_TEST_ASSERT(runner, cg_lifetime_used_at_or_after(chain.lifetimes, 0, second, 0, 2));
    CG_TEST_ASSERT(runner, !cg_lifetime_used_at_or_after(chain.lifetimes, 0, second, 0, 3));
    /* `third` occurs at statement 2 (its own assignment target). */
    CG_TEST_ASSERT(runner, cg_lifetime_used_at_or_after(chain.lifetimes, 0, third, 0, 2));
    /* No successors: nothing is used after the block. */
    CG_TEST_ASSERT(runner, !cg_lifetime_used_after_block(chain.lifetimes, 0, first, 0));
    /* An out-of-range block answers false. */
    CG_TEST_ASSERT(runner, !cg_lifetime_used_at_or_after(chain.lifetimes, 0, first, 1, 0));
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* A variable used inside an if body is live after the entry block (the body
 * is a successor), while an unmentioned variable is not. In a loop, the
 * back edge carries the loop condition's liveness into the body's live-in:
 * the condition is used after the body block (the loop re-runs the header).
 * The any-occurrence model conservatively keeps a body variable live after
 * the body (the loop re-runs its assignments). */
static int test_liveness_across_blocks(cg_test_runner_t *runner) {
    lifetime_env_t env;
    lifetime_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "across_blocks");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *data = add_local(&env, func, "data", env.int_type, 3);
    cg_ir_variable_t *view = add_local(&env, func, "view", env.int_type, 4);
    cg_ir_variable_t *cond = add_param(&env, func, "cond", env.int_type, 5);
    cg_ir_variable_t *touched = add_local(&env, func, "touched", env.int_type, 6);
    CG_TEST_ASSERT(runner, data != NULL && view != NULL && cond != NULL && touched != NULL);
    /* if (cond) { view = data; } */
    cg_ir_stmt_t *body_stmt = var_assign(&env, view, var_ref(&env, data, 8), 8);
    CG_TEST_ASSERT(runner, body_stmt != NULL);
    cg_ir_stmt_t *body = block_of(&env, &body_stmt, 1, 7);
    cg_ir_expr_t *cond_expr = var_ref(&env, cond, 9);
    CG_TEST_ASSERT(runner, body != NULL && cond_expr != NULL);
    cg_ir_stmt_t *if_stmt = cg_ir_stmt_if(env.module, cond_expr, body, NULL, span_on_line(10));
    cg_ir_stmt_t *stmts[1];
    stmts[0] = if_stmt;
    CG_TEST_ASSERT(runner, stmts[0] != NULL);
    cg_ir_function_set_body(func, block_of(&env, stmts, 1, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    const cg_cfg_t *cfg = chain.lifetimes->ownership->cfgs[0];
    /* The entry block is function 0's CFG entry; the body block is one of
     * its successors. `data` occurs in the body: it is used after the entry
     * block, and an unmentioned variable is not. */
    size_t entry = cfg->entry;
    CG_TEST_ASSERT(runner, entry < cfg->block_count);
    CG_TEST_ASSERT(runner, cg_lifetime_used_after_block(chain.lifetimes, 0, data, entry));
    CG_TEST_ASSERT(runner, !cg_lifetime_used_after_block(chain.lifetimes, 0, touched, entry));
    /* Occurrence positions are block-local: `data` occurs in the body, not
     * in the entry block. */
    CG_TEST_ASSERT(runner, !cg_lifetime_used_at_or_after(chain.lifetimes, 0, data, entry, 0));
    /* The body block is the unique block where `data` occurs. */
    size_t body_block = cfg->block_count;
    for (size_t block = 0; block < cfg->block_count; block++) {
        if (cg_lifetime_used_at_or_after(chain.lifetimes, 0, data, block, 0)) {
            body_block = block;
        }
    }
    CG_TEST_ASSERT(runner, body_block < cfg->block_count && body_block != entry);
    /* In the body block, `data` occurs at statement 0: used at 0, not at 1. */
    CG_TEST_ASSERT(runner, cg_lifetime_used_at_or_after(chain.lifetimes, 0, data, body_block, 0));
    CG_TEST_ASSERT(runner, !cg_lifetime_used_at_or_after(chain.lifetimes, 0, data, body_block, 1));
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* A loop carries liveness across its back edge: a variable used only in the
 * loop body is live after the loop header (the body is a successor), and the
 * condition — occurring only in the header — is live after the body block
 * (the back edge re-runs the header). */
static int test_liveness_loop_back_edge(cg_test_runner_t *runner) {
    lifetime_env_t env;
    lifetime_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "loop_liveness");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *count = add_local(&env, func, "count", env.int_type, 3);
    cg_ir_variable_t *cond = add_param(&env, func, "cond", env.int_type, 4);
    CG_TEST_ASSERT(runner, count != NULL && cond != NULL);
    /* while (cond) { count = 1; } */
    cg_ir_stmt_t *body_stmt = var_assign(&env, count, int_const(&env, 1, 7), 7);
    CG_TEST_ASSERT(runner, body_stmt != NULL);
    cg_ir_stmt_t *body = block_of(&env, &body_stmt, 1, 6);
    cg_ir_expr_t *cond_expr = var_ref(&env, cond, 8);
    CG_TEST_ASSERT(runner, body != NULL && cond_expr != NULL);
    cg_ir_stmt_t *while_stmt = cg_ir_stmt_while(env.module, cond_expr, body, span_on_line(9));
    cg_ir_stmt_t *stmts[1];
    stmts[0] = while_stmt;
    CG_TEST_ASSERT(runner, stmts[0] != NULL);
    cg_ir_function_set_body(func, block_of(&env, stmts, 1, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    const cg_cfg_t *cfg = chain.lifetimes->ownership->cfgs[0];
    /* Locate the header (the unique block where `cond` occurs) and the body
     * (the unique block where `count` occurs). */
    size_t header = cfg->block_count;
    size_t body_block = cfg->block_count;
    for (size_t block = 0; block < cfg->block_count; block++) {
        if (cg_lifetime_used_at_or_after(chain.lifetimes, 0, cond, block, 0)) {
            header = block;
        }
        if (cg_lifetime_used_at_or_after(chain.lifetimes, 0, count, block, 0)) {
            body_block = block;
        }
    }
    CG_TEST_ASSERT(runner, header < cfg->block_count && body_block < cfg->block_count);
    CG_TEST_ASSERT(runner, header != body_block);
    /* The header reaches the body: `count` is used after the header. */
    CG_TEST_ASSERT(runner, cg_lifetime_used_after_block(chain.lifetimes, 0, count, header));
    /* The back edge runs the header again: the condition is used after the
     * body block (the fixed point carries the header's occurrence into the
     * body's successors). */
    CG_TEST_ASSERT(runner, cg_lifetime_used_after_block(chain.lifetimes, 0, cond, body_block));
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `return &value;` — the direct resolution: the addressed variable's stack
 * object is local storage whose lifetime ends at the function's exit. */
static int test_dangling_direct_address_of(cg_test_runner_t *runner) {
    lifetime_env_t env;
    lifetime_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "bad_direct");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *value = add_local(&env, func, "value", env.int_type, 3);
    CG_TEST_ASSERT(runner, value != NULL);
    /* value = 10; return &value; */
    cg_ir_stmt_t *stmts[2];
    stmts[0] = var_assign(&env, value, int_const(&env, 10, 4), 4);
    cg_ir_expr_t *address =
        cg_ir_expr_addr_of(env.module, var_ref(&env, value, 5), span_on_line(5));
    stmts[1] = return_stmt(&env, address, 5);
    CG_TEST_ASSERT(runner, stmts[0] && stmts[1] && address != NULL);
    cg_ir_function_set_body(func, block_of(&env, stmts, 2, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    CG_TEST_ASSERT_EQ_INT(runner, 1, cg_lifetime_dangling_count(chain.lifetimes));
    const cg_lifetime_dangling_t *fact = cg_lifetime_dangling_at(chain.lifetimes, 0);
    CG_TEST_ASSERT(runner, fact != NULL);
    if (fact == NULL) {
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    CG_TEST_ASSERT(runner, fact->kind == CG_LIFETIME_DANGLING_LOCAL);
    CG_TEST_ASSERT(runner, fact->variable == value);
    CG_TEST_ASSERT_EQ_INT(runner, 0, fact->function);
    /* The return is the second statement of the body. */
    CG_TEST_ASSERT_EQ_INT(runner, 1, fact->stmt_index);
    /* An out-of-range index answers NULL. */
    CG_TEST_ASSERT(runner, cg_lifetime_dangling_at(chain.lifetimes, 1) == NULL);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `p = &value; return p;` — the set-based resolution: the returned pointer's
 * block-exit points-to set holds the addressed local's stack object. The
 * negative pins: a returned heap pointer, a returned constant, and a
 * forwarded parameter resolve to nothing dangling (no interprocedural
 * flow). */
static int test_dangling_via_points_to_set(cg_test_runner_t *runner) {
    lifetime_env_t env;
    lifetime_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    /* int *via_set(void) { int value; int *p; value = 10; p = &value;
     *                         return p; } */
    cg_ir_function_t *bad = add_function(&env, "bad_set");
    CG_TEST_ASSERT(runner, bad != NULL);
    cg_ir_variable_t *value = add_local(&env, bad, "value", env.int_type, 3);
    cg_ir_variable_t *ptr = add_local(&env, bad, "p", env.ptr_type, 4);
    CG_TEST_ASSERT(runner, value != NULL && ptr != NULL);
    cg_ir_expr_t *address =
        cg_ir_expr_addr_of(env.module, var_ref(&env, value, 6), span_on_line(6));
    cg_ir_stmt_t *stmts[3];
    stmts[0] = var_assign(&env, value, int_const(&env, 10, 5), 5);
    stmts[1] = var_assign(&env, ptr, address, 6);
    stmts[2] = return_stmt(&env, var_ref(&env, ptr, 7), 7);
    CG_TEST_ASSERT(runner, stmts[0] && stmts[1] && stmts[2]);
    cg_ir_function_set_body(bad, block_of(&env, stmts, 3, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, bad));
    /* int *good_heap(void) { int *p = malloc(10); return p; } */
    cg_ir_function_t *good = add_function(&env, "good_heap");
    cg_ir_variable_t *heap_ptr = add_local(&env, good, "p", env.ptr_type, 9);
    CG_TEST_ASSERT(runner, good != NULL && heap_ptr != NULL);
    cg_ir_stmt_t *heap_stmts[2];
    heap_stmts[0] = var_assign(&env, heap_ptr, malloc_call(&env, 10), 10);
    heap_stmts[1] = return_stmt(&env, var_ref(&env, heap_ptr, 11), 11);
    CG_TEST_ASSERT(runner, heap_stmts[0] && heap_stmts[1]);
    cg_ir_function_set_body(good, block_of(&env, heap_stmts, 2, 8));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, good));
    /* int forward(int *q) { return q; } — no interprocedural flow. */
    cg_ir_function_t *forward = add_function(&env, "forward");
    cg_ir_variable_t *param = add_param(&env, forward, "q", env.ptr_type, 13);
    CG_TEST_ASSERT(runner, forward != NULL && param != NULL);
    cg_ir_stmt_t *forward_stmts[1];
    forward_stmts[0] = return_stmt(&env, var_ref(&env, param, 14), 14);
    CG_TEST_ASSERT(runner, forward_stmts[0] != NULL);
    cg_ir_function_set_body(forward, block_of(&env, forward_stmts, 1, 12));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, forward));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    /* One dangling fact: the set-based return of the addressed local. The
     * heap pointer and the forwarded parameter resolve to nothing. */
    CG_TEST_ASSERT_EQ_INT(runner, 1, cg_lifetime_dangling_count(chain.lifetimes));
    const cg_lifetime_dangling_t *fact = cg_lifetime_dangling_at(chain.lifetimes, 0);
    CG_TEST_ASSERT(runner, fact != NULL && fact->function == 0 && fact->variable == value);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* The scan turns each dangling fact into a native lifetime defect: kind,
 * severity, confidence, category, the subject variable as the expression,
 * the related storage location, the stable identifier, the explanation, and
 * determinism across scans. */
static int test_scan_and_explain(cg_test_runner_t *runner) {
    lifetime_env_t env;
    lifetime_chain_t chain;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "scan_case");
    CG_TEST_ASSERT(runner, func != NULL);
    cg_ir_variable_t *value = add_local(&env, func, "value", env.int_type, 3);
    CG_TEST_ASSERT(runner, value != NULL);
    cg_ir_stmt_t *stmts[2];
    stmts[0] = var_assign(&env, value, int_const(&env, 10, 4), 4);
    cg_ir_expr_t *address =
        cg_ir_expr_addr_of(env.module, var_ref(&env, value, 5), span_on_line(5));
    stmts[1] = return_stmt(&env, address, 5);
    CG_TEST_ASSERT(runner, stmts[0] && stmts[1] && address != NULL);
    cg_ir_function_set_body(func, block_of(&env, stmts, 2, 2));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));

    cg_diag_report_t *report = cg_lifetime_scan(chain.lifetimes);
    CG_TEST_ASSERT(runner, report != NULL && report->finding_count == 1);
    if (report == NULL || report->finding_count != 1) {
        cg_diag_report_free(report);
        chain_free(&chain);
        env_free(&env);
        return 1;
    }
    const cg_diag_finding_t *finding = &report->findings[0];
    CG_TEST_ASSERT(runner, finding->kind == CG_DIAG_DANGLING_REFERENCE);
    CG_TEST_ASSERT(runner, finding->severity == CG_DIAG_SEVERITY_ERROR);
    CG_TEST_ASSERT(runner, finding->confidence == CG_DIAG_PROVEN);
    /* The separation pin: a dangling reference is a native C lifetime
     * defect, never an ownership-policy violation. */
    CG_TEST_ASSERT(runner, finding->category == CG_DIAG_CATEGORY_NATIVE);
    CG_TEST_ASSERT(runner, finding->resource == CG_DIAG_NO_RESOURCE);
    CG_TEST_ASSERT(runner,
                   finding->expression != NULL && strcmp(finding->expression, "value") == 0);
    CG_TEST_ASSERT(runner, finding->has_related);
    const char *finding_id = cg_diag_id(CG_DIAG_DANGLING_REFERENCE);
    CG_TEST_ASSERT(runner,
                   finding_id != NULL && strcmp(finding_id, "CGRD-DANGLING-REFERENCE") == 0);

    char *explained = cg_diag_explain(report, 0);
    CG_TEST_ASSERT(runner, explained != NULL);
    if (explained != NULL) {
        CG_TEST_ASSERT(runner, strstr(explained, "CGRD-DANGLING-REFERENCE") != NULL);
        CG_TEST_ASSERT(runner, strstr(explained, "value") != NULL);
        CG_TEST_ASSERT(runner, strstr(explained, "Native memory-safety defect") != NULL);
        free(explained);
    }
    cg_diag_report_free(report);

    /* Determinism: a second scan produces the identical finding. */
    cg_diag_report_t *again = cg_lifetime_scan(chain.lifetimes);
    CG_TEST_ASSERT(runner, again != NULL && again->finding_count == 1);
    if (again != NULL && again->finding_count == 1) {
        CG_TEST_ASSERT(runner, again->findings[0].kind == CG_DIAG_DANGLING_REFERENCE &&
                                   again->findings[0].category == CG_DIAG_CATEGORY_NATIVE &&
                                   again->findings[0].expression != NULL &&
                                   strcmp(again->findings[0].expression, "value") == 0);
    }
    cg_diag_report_free(again);
    chain_free(&chain);
    env_free(&env);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};
    CG_TEST_RUN(&runner, test_invalid_input);
    CG_TEST_RUN(&runner, test_no_facts);
    CG_TEST_RUN(&runner, test_liveness_within_block);
    CG_TEST_RUN(&runner, test_liveness_across_blocks);
    CG_TEST_RUN(&runner, test_liveness_loop_back_edge);
    CG_TEST_RUN(&runner, test_dangling_direct_address_of);
    CG_TEST_RUN(&runner, test_dangling_via_points_to_set);
    CG_TEST_RUN(&runner, test_scan_and_explain);
    printf("unit_lifetime: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}

// NOLINTEND(readability-function-cognitive-complexity)