#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/ir.h"
#include "cguard/ownership.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Ownership inference tests over hand-built IR modules with per-function
 * CFGs. The contract under test is documented in cguard/ownership.h: path
 * facts keep may (some path) and all-paths release/move apart, branch
 * joins merge them, pointer assignment is not ownership transfer, holders
 * are alias-aware, and explanations carry the inferred relationships'
 * provenance.
 *
 * Test bodies are flat, assert-dense sequences by design; the cognitive
 * complexity they carry comes from CG_TEST_ASSERT/CG_TEST_RUN expansions,
 * so the check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

/* Tests build at most a handful of functions; a fixed CFG array keeps the
 * environment stack-owned. */
#define OWN_ENV_CFG_CAPACITY 4

typedef struct own_env {
    cg_ir_module_t *module;
    const cg_ir_type_t *int_type;
    const cg_ir_type_t *ptr_type;
    const cg_ir_type_t *fn_type;
    /* One CFG per module function, indexed like the functions. */
    cg_cfg_t *cfgs[OWN_ENV_CFG_CAPACITY];
    size_t cfg_count;
} own_env_t;

/* The three linked solutions a test queries through. */
typedef struct own_chain {
    cg_pt_flow_solution_t *points_to;
    cg_resource_solution_t *resources;
    cg_own_solution_t *ownership;
} own_chain_t;

static cg_ir_span_t span_on_line(unsigned int line) {
    cg_ir_span_t span;
    memset(&span, 0, sizeof(span));
    span.begin.line = line;
    span.end.line = line;
    span.end.column = 1;
    return span;
}

static bool env_init(own_env_t *env) {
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
static bool env_add_cfg(own_env_t *env, cg_ir_function_t *func) {
    if (env->cfg_count >= OWN_ENV_CFG_CAPACITY) {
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
static const cg_cfg_t *const *env_cfg_view(const own_env_t *env) {
    return (const cg_cfg_t *const *)env->cfgs;
}

static void env_free(own_env_t *env) {
    for (size_t idx = 0; idx < env->cfg_count; idx++) {
        cg_cfg_free(env->cfgs[idx]);
        env->cfgs[idx] = NULL;
    }
    env->cfg_count = 0;
    cg_ir_module_free(env->module);
    env->module = NULL;
}

static cg_ir_function_t *add_function(own_env_t *env, const char *name, bool has_body) {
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

static cg_ir_variable_t *add_local(own_env_t *env, cg_ir_function_t *func, const char *name,
                                   const cg_ir_type_t *type, unsigned int line) {
    cg_ir_variable_t *var = cg_ir_variable_new(env->module, name, type, span_on_line(line));
    if (var == NULL || !cg_ir_function_add_local(func, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_expr_t *var_ref(own_env_t *env, const cg_ir_variable_t *var, unsigned int line) {
    return cg_ir_expr_var_ref(env->module, var, span_on_line(line));
}

static cg_ir_expr_t *int_const(own_env_t *env, int64_t value, unsigned int line) {
    return cg_ir_expr_const_int(env->module, value, env->int_type, span_on_line(line));
}

static cg_ir_expr_t *call_fn(own_env_t *env, const char *name, cg_ir_expr_t *const *args,
                             size_t arg_count, unsigned int line) {
    cg_ir_expr_t *callee = cg_ir_expr_func_ref(env->module, name, NULL, span_on_line(line));
    if (callee == NULL) {
        return NULL;
    }
    return cg_ir_expr_call(env->module, callee, args, arg_count, span_on_line(line));
}

/* A one-argument allocation call (the size argument is a placeholder);
 * NULL when the IR builders fail. */
static cg_ir_expr_t *alloc_call(own_env_t *env, const char *name, unsigned int line) {
    cg_ir_expr_t *size = int_const(env, 10, line);
    if (size == NULL) {
        return NULL;
    }
    cg_ir_expr_t *args[1] = {size};
    return call_fn(env, name, args, 1, line);
}

/* `realloc(arg, 20)` as an expression. */
static cg_ir_expr_t *realloc_call(own_env_t *env, cg_ir_expr_t *arg, unsigned int line) {
    cg_ir_expr_t *size = int_const(env, 20, line);
    if (arg == NULL || size == NULL) {
        return NULL;
    }
    cg_ir_expr_t *args[2] = {arg, size};
    return call_fn(env, "realloc", args, 2, line);
}

/* `free(arg)` as an expression statement. */
static cg_ir_stmt_t *free_stmt(own_env_t *env, cg_ir_expr_t *arg, unsigned int line) {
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

static cg_ir_stmt_t *assign(own_env_t *env, cg_ir_expr_t *target, cg_ir_expr_t *value,
                            unsigned int line) {
    return cg_ir_stmt_assign(env->module, target, value, span_on_line(line));
}

static cg_ir_stmt_t *block_of(own_env_t *env, cg_ir_stmt_t *const *stmts, size_t count,
                              unsigned int line) {
    return cg_ir_stmt_block(env->module, stmts, count, span_on_line(line));
}

static cg_ir_stmt_t *if_stmt(own_env_t *env, cg_ir_expr_t *cond, cg_ir_stmt_t *then_branch,
                             cg_ir_stmt_t *else_branch, unsigned int line) {
    return cg_ir_stmt_if(env->module, cond, then_branch, else_branch, span_on_line(line));
}

static cg_ir_stmt_t *while_stmt(own_env_t *env, cg_ir_expr_t *cond, cg_ir_stmt_t *body,
                                unsigned int line) {
    return cg_ir_stmt_while(env->module, cond, body, span_on_line(line));
}

static void chain_free(own_chain_t *chain) {
    cg_own_solution_free(chain->ownership);
    cg_resource_solution_free(chain->resources);
    cg_pt_flow_solution_free(chain->points_to);
    memset(chain, 0, sizeof(*chain));
}

static bool chain_solve(own_env_t *env, own_chain_t *chain) {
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

/* True when `stmt` is `target` or contains it inside a nested block
 * statement. */
static bool stmt_tree_has(const cg_ir_stmt_t *stmt, const cg_ir_stmt_t *target) {
    if (stmt == NULL) {
        return false;
    }
    if (stmt == target) {
        return true;
    }
    if (stmt->kind != CG_IR_STMT_BLOCK) {
        return false;
    }
    for (size_t idx = 0; idx < stmt->as.block.count; idx++) {
        if (stmt_tree_has(stmt->as.block.stmts[idx], target)) {
            return true;
        }
    }
    return false;
}

/* The index of the block whose statements contain `stmt` (nested blocks
 * included); false when no block does. Tests locate the blocks they query
 * by the statements they built instead of hard-coding CFG layouts. */
static bool find_block(const cg_cfg_t *cfg, const cg_ir_stmt_t *stmt, size_t *out) {
    for (size_t idx = 0; idx < cfg->block_count; idx++) {
        for (size_t stmt_idx = 0; stmt_idx < cfg->blocks[idx].stmt_count; stmt_idx++) {
            if (stmt_tree_has(cfg->blocks[idx].stmts[stmt_idx], stmt)) {
                *out = idx;
                return true;
            }
        }
    }
    return false;
}

/* --- Tests --- */

/* Invalid input reports absence everywhere; a valid solution reports
 * UNKNOWN for out-of-range identities and CFG-less functions. */
static int test_invalid_input(cg_test_runner_t *runner) {
    CG_TEST_ASSERT(runner, cg_own_solve(NULL) == NULL);
    cg_own_solution_free(NULL);
    CG_TEST_ASSERT(runner, cg_own_state_at(NULL, 0, 0, 0) == CG_OWN_LIFECYCLE_UNKNOWN);
    CG_TEST_ASSERT(runner, cg_own_facts_at(NULL, 0, 0, 0) == NULL);
    CG_TEST_ASSERT(runner, cg_own_transition_count(NULL, 0) == 0);
    CG_TEST_ASSERT(runner, cg_own_transition_at(NULL, 0, 0) == NULL);
    CG_TEST_ASSERT(runner, cg_own_holder_count(NULL, 0, 0, 0) == 0);
    CG_TEST_ASSERT(runner, cg_own_holder_at(NULL, 0, 0, 0, 0) == NULL);
    CG_TEST_ASSERT(runner, cg_own_explain(NULL, 0, 0, 0) == NULL);

    own_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL);
    /* A second function without a CFG: the array keeps the index alignment
     * the solve APIs require. */
    cg_ir_function_t *decl = add_function(&env, "g", false);
    CG_TEST_ASSERT(runner, decl != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 3);
    cg_ir_stmt_t *stmt = alloc != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc, 3) : NULL;
    cg_ir_stmt_t *body[1] = {stmt};
    CG_TEST_ASSERT(runner,
                   stmt != NULL && cg_ir_function_set_body(func, block_of(&env, body, 1, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    env.cfgs[1] = NULL;
    env.cfg_count = 2;

    own_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    CG_TEST_ASSERT(runner, chain.ownership->converged);
    /* Out-of-range resource, foreign function, out-of-range block. */
    CG_TEST_ASSERT(runner, cg_own_state_at(chain.ownership, 1, 0, 0) == CG_OWN_LIFECYCLE_UNKNOWN);
    CG_TEST_ASSERT(runner, cg_own_state_at(chain.ownership, 0, 1, 0) == CG_OWN_LIFECYCLE_UNKNOWN);
    CG_TEST_ASSERT(runner, cg_own_state_at(chain.ownership, 0, 0, 99) == CG_OWN_LIFECYCLE_UNKNOWN);
    CG_TEST_ASSERT(runner, cg_own_explain(chain.ownership, 1, 0, 0) == NULL);
    CG_TEST_ASSERT(runner, cg_own_transition_count(chain.ownership, 1) == 0);
    CG_TEST_ASSERT(runner, cg_own_holder_count(chain.ownership, 1, 0, 0) == 0);
    CG_TEST_ASSERT(runner, cg_own_holder_at(chain.ownership, 0, 0, 0, 5) == NULL);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `p = malloc(10);` — the resource is live at the exit; the pointer holds
 * it; the explanation names the allocation site. */
static int test_basic_alloc_live(cg_test_runner_t *runner) {
    own_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 3);
    cg_ir_stmt_t *stmt = alloc != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc, 3) : NULL;
    cg_ir_stmt_t *body[1] = {stmt};
    CG_TEST_ASSERT(runner,
                   stmt != NULL && cg_ir_function_set_body(func, block_of(&env, body, 1, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    own_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_own_solution_t *own = chain.ownership;
    cg_own_lifecycle_t state = cg_own_state_at(own, 0, 0, chain.points_to->cfgs[0]->exit);
    CG_TEST_ASSERT(runner, state == CG_OWN_LIFECYCLE_LIVE);
    const cg_own_facts_t *facts = cg_own_facts_at(own, 0, 0, chain.points_to->cfgs[0]->exit);
    CG_TEST_ASSERT(runner, facts != NULL && facts->allocated && !facts->released &&
                               !facts->released_all && !facts->moved && !facts->moved_all);
    CG_TEST_ASSERT(runner, cg_own_transition_count(own, 0) == 0);
    CG_TEST_ASSERT(runner,
                   cg_own_holder_count(own, 0, 0, chain.points_to->cfgs[0]->exit) == 1 &&
                       cg_own_holder_at(own, 0, 0, chain.points_to->cfgs[0]->exit, 0) == var_p);
    char *explain = cg_own_explain(own, 0, 0, chain.points_to->cfgs[0]->exit);
    CG_TEST_ASSERT(runner, explain != NULL);
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "malloc at line 3");
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "is live");
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "referenced by p");
    free(explain);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `p = malloc(10); free(p);` — FREED at the exit with the release recorded;
 * the effect carries the operation's program location. */
static int test_basic_free(cg_test_runner_t *runner) {
    own_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 3);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc, 3) : NULL;
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_p, 4), 4);
    cg_ir_expr_t *free_call = stmt_free != NULL ? stmt_free->as.expr_stmt.expr : NULL;
    cg_ir_stmt_t *body[2] = {stmt_alloc, stmt_free};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_free != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    own_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    /* The resolved effect carries its program location. */
    CG_TEST_ASSERT(runner, chain.points_to->effect_count == 1 &&
                               chain.points_to->effects[0].call == free_call &&
                               chain.points_to->effects[0].function == func &&
                               chain.points_to->effects[0].block == 0);
    cg_own_solution_t *own = chain.ownership;
    size_t exit_block = chain.points_to->cfgs[0]->exit;
    CG_TEST_ASSERT(runner, cg_own_state_at(own, 0, 0, exit_block) == CG_OWN_LIFECYCLE_FREED);
    CG_TEST_ASSERT(runner, cg_own_transition_count(own, 0) == 1);
    const cg_own_transition_t *transition = cg_own_transition_at(own, 0, 0);
    CG_TEST_ASSERT(runner, transition != NULL && transition->kind == CG_OWN_TRANSITION_RELEASED &&
                               transition->operation == free_call &&
                               transition->site.begin.line == 4);
    char *explain = cg_own_explain(own, 0, 0, exit_block);
    CG_TEST_ASSERT(runner, explain != NULL);
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "freed on all paths");
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "released by free at line 4");
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "on all paths");
    free(explain);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `p = malloc(10); if (c) { free(p); }` — the release is definite inside
 * the then block but only possible at the join. */
static int test_conditional_free_possibly(cg_test_runner_t *runner) {
    own_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_c = add_local(&env, func, "c", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_c != NULL && var_p != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 4);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 4), alloc, 4) : NULL;
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_p, 6), 6);
    cg_ir_stmt_t *then_body[1] = {stmt_free};
    cg_ir_stmt_t *if_one =
        stmt_free != NULL && var_c != NULL
            ? if_stmt(&env, var_ref(&env, var_c, 5), block_of(&env, then_body, 1, 5), NULL, 5)
            : NULL;
    cg_ir_stmt_t *body[2] = {stmt_alloc, if_one};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_free != NULL && if_one != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 4)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    own_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_own_solution_t *own = chain.ownership;
    const cg_cfg_t *cfg = chain.points_to->cfgs[0];
    size_t then_block = 0;
    CG_TEST_ASSERT(runner, find_block(cfg, stmt_free, &then_block));
    /* Inside the then block the release is definite. */
    CG_TEST_ASSERT(runner, cg_own_state_at(own, 0, 0, then_block) == CG_OWN_LIFECYCLE_FREED);
    /* At the join only some paths released. */
    CG_TEST_ASSERT(runner,
                   cg_own_state_at(own, 0, 0, cfg->exit) == CG_OWN_LIFECYCLE_POSSIBLY_FREED);
    const cg_own_facts_t *facts = cg_own_facts_at(own, 0, 0, cfg->exit);
    CG_TEST_ASSERT(runner,
                   facts != NULL && facts->allocated && facts->released && !facts->released_all);
    char *explain = cg_own_explain(own, 0, 0, cfg->exit);
    CG_TEST_ASSERT(runner, explain != NULL);
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "is possibly freed");
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "released by free at line 6 on some paths");
    free(explain);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `p = malloc(10); if (c) { free(p); } else { free(p); }` — every path
 * released: FREED at the join. */
static int test_conditional_free_all_paths(cg_test_runner_t *runner) {
    own_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_c = add_local(&env, func, "c", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_c != NULL && var_p != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 4);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 4), alloc, 4) : NULL;
    cg_ir_stmt_t *stmt_free_then = free_stmt(&env, var_ref(&env, var_p, 6), 6);
    cg_ir_stmt_t *stmt_free_else = free_stmt(&env, var_ref(&env, var_p, 8), 8);
    cg_ir_stmt_t *then_body[1] = {stmt_free_then};
    cg_ir_stmt_t *else_body[1] = {stmt_free_else};
    cg_ir_stmt_t *if_one =
        stmt_free_then != NULL && stmt_free_else != NULL && var_c != NULL
            ? if_stmt(&env, var_ref(&env, var_c, 5), block_of(&env, then_body, 1, 6),
                      block_of(&env, else_body, 1, 8), 5)
            : NULL;
    cg_ir_stmt_t *body[2] = {stmt_alloc, if_one};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_free_then != NULL && stmt_free_else != NULL &&
                               if_one != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 4)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    own_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_own_solution_t *own = chain.ownership;
    CG_TEST_ASSERT(runner, cg_own_state_at(own, 0, 0, chain.points_to->cfgs[0]->exit) ==
                               CG_OWN_LIFECYCLE_FREED);
    const cg_own_facts_t *facts = cg_own_facts_at(own, 0, 0, chain.points_to->cfgs[0]->exit);
    CG_TEST_ASSERT(runner, facts != NULL && facts->released_all);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `p = malloc(10); free(p); free(p);` — a double-free shape: FREED with
 * both releases recorded. */
static int test_sequential_double_free(cg_test_runner_t *runner) {
    own_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 3);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc, 3) : NULL;
    cg_ir_stmt_t *stmt_free_one = free_stmt(&env, var_ref(&env, var_p, 4), 4);
    cg_ir_stmt_t *stmt_free_two = free_stmt(&env, var_ref(&env, var_p, 5), 5);
    cg_ir_stmt_t *body[3] = {stmt_alloc, stmt_free_one, stmt_free_two};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_free_one != NULL && stmt_free_two != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    own_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_own_solution_t *own = chain.ownership;
    CG_TEST_ASSERT(runner, cg_own_state_at(own, 0, 0, chain.points_to->cfgs[0]->exit) ==
                               CG_OWN_LIFECYCLE_FREED);
    CG_TEST_ASSERT(runner, cg_own_transition_count(own, 0) == 2);
    const cg_own_transition_t *first = cg_own_transition_at(own, 0, 0);
    const cg_own_transition_t *second = cg_own_transition_at(own, 0, 1);
    CG_TEST_ASSERT(runner, first != NULL && second != NULL &&
                               first->kind == CG_OWN_TRANSITION_RELEASED &&
                               second->kind == CG_OWN_TRANSITION_RELEASED &&
                               first->operation != second->operation &&
                               first->site.begin.line == 4 && second->site.begin.line == 5);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `p = malloc(10); q = p; free(q);` — the alias releases the resource
 * (alias-aware), and both pointers still hold it at the exit. */
static int test_alias_aware_release(cg_test_runner_t *runner) {
    own_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL && var_q != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 3);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc, 3) : NULL;
    cg_ir_stmt_t *stmt_copy =
        alloc != NULL ? assign(&env, var_ref(&env, var_q, 4), var_ref(&env, var_p, 4), 4) : NULL;
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_q, 5), 5);
    cg_ir_stmt_t *body[3] = {stmt_alloc, stmt_copy, stmt_free};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_copy != NULL && stmt_free != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    own_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_own_solution_t *own = chain.ownership;
    size_t exit_block = chain.points_to->cfgs[0]->exit;
    CG_TEST_ASSERT(runner, cg_own_state_at(own, 0, 0, exit_block) == CG_OWN_LIFECYCLE_FREED);
    CG_TEST_ASSERT(runner, cg_own_holder_count(own, 0, 0, exit_block) == 2 &&
                               cg_own_holder_at(own, 0, 0, exit_block, 0) == var_p &&
                               cg_own_holder_at(own, 0, 0, exit_block, 1) == var_q);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `p = malloc(10); q = p;` — alias creation is not ownership transfer:
 * the resource stays live for both pointers (no MOVED state, no
 * transition). */
static int test_alias_not_transfer(cg_test_runner_t *runner) {
    own_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL && var_q != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 3);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc, 3) : NULL;
    cg_ir_stmt_t *stmt_copy =
        alloc != NULL ? assign(&env, var_ref(&env, var_q, 4), var_ref(&env, var_p, 4), 4) : NULL;
    cg_ir_stmt_t *body[2] = {stmt_alloc, stmt_copy};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_copy != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    own_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_own_solution_t *own = chain.ownership;
    size_t exit_block = chain.points_to->cfgs[0]->exit;
    CG_TEST_ASSERT(runner, cg_own_state_at(own, 0, 0, exit_block) == CG_OWN_LIFECYCLE_LIVE);
    CG_TEST_ASSERT(runner, cg_own_transition_count(own, 0) == 0);
    CG_TEST_ASSERT(runner, cg_own_holder_count(own, 0, 0, exit_block) == 2);
    char *explain = cg_own_explain(own, 0, 0, exit_block);
    CG_TEST_ASSERT(runner, explain != NULL);
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "is live");
    CG_TEST_ASSERT(runner, strstr(explain, "moved") == NULL && strstr(explain, "released") == NULL);
    free(explain);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `p = malloc(10); p = realloc(p, 20);` — the old resource moves (the
 * modeled ownership transfer), the new allocation is live. */
static int test_realloc_move(cg_test_runner_t *runner) {
    own_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 3);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc, 3) : NULL;
    cg_ir_expr_t *grown = realloc_call(&env, var_ref(&env, var_p, 4), 4);
    cg_ir_stmt_t *stmt_realloc =
        grown != NULL ? assign(&env, var_ref(&env, var_p, 4), grown, 4) : NULL;
    cg_ir_stmt_t *body[2] = {stmt_alloc, stmt_realloc};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_realloc != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    own_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_own_solution_t *own = chain.ownership;
    size_t exit_block = chain.points_to->cfgs[0]->exit;
    /* Resource 0 (malloc) moved; resource 1 (realloc) is live. */
    CG_TEST_ASSERT(runner, own->resources->resource_count == 2);
    CG_TEST_ASSERT(runner, cg_own_state_at(own, 0, 0, exit_block) == CG_OWN_LIFECYCLE_MOVED);
    CG_TEST_ASSERT(runner, cg_own_state_at(own, 1, 0, exit_block) == CG_OWN_LIFECYCLE_LIVE);
    CG_TEST_ASSERT(runner,
                   cg_own_transition_count(own, 0) == 1 && cg_own_transition_count(own, 1) == 0);
    const cg_own_transition_t *transition = cg_own_transition_at(own, 0, 0);
    CG_TEST_ASSERT(runner, transition != NULL && transition->kind == CG_OWN_TRANSITION_REPLACED &&
                               transition->operation == grown);
    char *explain = cg_own_explain(own, 0, 0, exit_block);
    CG_TEST_ASSERT(runner, explain != NULL);
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "replaced by realloc at line 4 on all paths");
    free(explain);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `p = malloc(10); if (c) { p = realloc(p, 20); }` — the move is definite
 * inside the then block, possible at the join. */
static int test_realloc_conditional(cg_test_runner_t *runner) {
    own_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_c = add_local(&env, func, "c", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_c != NULL && var_p != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 4);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 4), alloc, 4) : NULL;
    cg_ir_expr_t *grown = realloc_call(&env, var_ref(&env, var_p, 6), 6);
    cg_ir_stmt_t *stmt_realloc =
        grown != NULL ? assign(&env, var_ref(&env, var_p, 6), grown, 6) : NULL;
    cg_ir_stmt_t *then_body[1] = {stmt_realloc};
    cg_ir_stmt_t *if_one =
        stmt_realloc != NULL && var_c != NULL
            ? if_stmt(&env, var_ref(&env, var_c, 5), block_of(&env, then_body, 1, 6), NULL, 5)
            : NULL;
    cg_ir_stmt_t *body[2] = {stmt_alloc, if_one};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_realloc != NULL && if_one != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 4)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    own_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_own_solution_t *own = chain.ownership;
    const cg_cfg_t *cfg = chain.points_to->cfgs[0];
    size_t then_block = 0;
    CG_TEST_ASSERT(runner, find_block(cfg, stmt_realloc, &then_block));
    CG_TEST_ASSERT(runner, cg_own_state_at(own, 0, 0, then_block) == CG_OWN_LIFECYCLE_MOVED);
    CG_TEST_ASSERT(runner,
                   cg_own_state_at(own, 0, 0, cfg->exit) == CG_OWN_LIFECYCLE_POSSIBLY_MOVED);
    /* The successor allocation exists on the path that grew it. */
    CG_TEST_ASSERT(runner, own->resources->resource_count == 2 &&
                               cg_own_state_at(own, 1, 0, cfg->exit) == CG_OWN_LIFECYCLE_LIVE);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `p = malloc(10); while (c) { free(p); }` — the loop may run zero times:
 * the release is possible, not definite, at the header and the exit (the
 * entry anchor keeps the back edge from laundering it). */
static int test_loop_may_free(cg_test_runner_t *runner) {
    own_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_c = add_local(&env, func, "c", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_c != NULL && var_p != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 4);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 4), alloc, 4) : NULL;
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_p, 6), 6);
    cg_ir_stmt_t *loop_body[1] = {stmt_free};
    cg_ir_stmt_t *loop =
        stmt_free != NULL && var_c != NULL
            ? while_stmt(&env, var_ref(&env, var_c, 5), block_of(&env, loop_body, 1, 5), 5)
            : NULL;
    cg_ir_stmt_t *body[2] = {stmt_alloc, loop};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_free != NULL && loop != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 4)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    own_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_own_solution_t *own = chain.ownership;
    const cg_cfg_t *cfg = chain.points_to->cfgs[0];
    size_t header = 0;
    CG_TEST_ASSERT(runner, find_block(cfg, loop, &header));
    CG_TEST_ASSERT(runner, cg_own_state_at(own, 0, 0, header) == CG_OWN_LIFECYCLE_POSSIBLY_FREED);
    CG_TEST_ASSERT(runner,
                   cg_own_state_at(own, 0, 0, cfg->exit) == CG_OWN_LIFECYCLE_POSSIBLY_FREED);
    const cg_own_facts_t *facts = cg_own_facts_at(own, 0, 0, cfg->exit);
    CG_TEST_ASSERT(runner, facts != NULL && facts->released && !facts->released_all);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `while (c) { p = malloc(10); free(p); }` — the allocation lives inside
 * the loop body: the allocated may-dimension reaches the header and the
 * exit through the back edge, while the path that skipped the body keeps
 * the all-paths release dimension clear (POSSIBLY_FREED, not FREED). */
static int test_loop_body_alloc_may_free(cg_test_runner_t *runner) {
    own_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_c = add_local(&env, func, "c", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_c != NULL && var_p != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 5);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 5), alloc, 5) : NULL;
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_p, 6), 6);
    cg_ir_stmt_t *loop_body[2] = {stmt_alloc, stmt_free};
    cg_ir_stmt_t *loop =
        stmt_alloc != NULL && stmt_free != NULL && var_c != NULL
            ? while_stmt(&env, var_ref(&env, var_c, 4), block_of(&env, loop_body, 2, 5), 4)
            : NULL;
    cg_ir_stmt_t *body[1] = {loop};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_free != NULL && loop != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 1, 4)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    own_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_own_solution_t *own = chain.ownership;
    const cg_cfg_t *cfg = chain.points_to->cfgs[0];
    size_t header = 0;
    CG_TEST_ASSERT(runner, find_block(cfg, loop, &header));
    CG_TEST_ASSERT(runner, cg_own_state_at(own, 0, 0, header) == CG_OWN_LIFECYCLE_POSSIBLY_FREED);
    CG_TEST_ASSERT(runner,
                   cg_own_state_at(own, 0, 0, cfg->exit) == CG_OWN_LIFECYCLE_POSSIBLY_FREED);
    const cg_own_facts_t *facts = cg_own_facts_at(own, 0, 0, cfg->exit);
    CG_TEST_ASSERT(runner,
                   facts != NULL && facts->allocated && facts->released && !facts->released_all);
    /* The header's facts carry the body's allocation through the back
     * edge even though the header's own statements allocate nothing. */
    const cg_own_facts_t *header_facts = cg_own_facts_at(own, 0, 0, header);
    CG_TEST_ASSERT(runner,
                   header_facts != NULL && header_facts->allocated && !header_facts->released_all);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `if (c) { q = p; } else { p = malloc(10); }` — the then block has no
 * path that allocated the resource: UNALLOCATED there, LIVE at the join. */
static int test_unallocated_branch(cg_test_runner_t *runner) {
    own_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_c = add_local(&env, func, "c", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_c != NULL && var_p != NULL && var_q != NULL);

    cg_ir_stmt_t *stmt_copy =
        var_q != NULL ? assign(&env, var_ref(&env, var_q, 5), var_ref(&env, var_p, 5), 5) : NULL;
    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 7);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 7), alloc, 7) : NULL;
    cg_ir_stmt_t *then_body[1] = {stmt_copy};
    cg_ir_stmt_t *else_body[1] = {stmt_alloc};
    cg_ir_stmt_t *if_one =
        stmt_copy != NULL && stmt_alloc != NULL && var_c != NULL
            ? if_stmt(&env, var_ref(&env, var_c, 4), block_of(&env, then_body, 1, 5),
                      block_of(&env, else_body, 1, 7), 4)
            : NULL;
    cg_ir_stmt_t *body[1] = {if_one};
    CG_TEST_ASSERT(runner, stmt_copy != NULL && stmt_alloc != NULL && if_one != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 1, 4)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    own_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_own_solution_t *own = chain.ownership;
    const cg_cfg_t *cfg = chain.points_to->cfgs[0];
    size_t then_block = 0;
    CG_TEST_ASSERT(runner, find_block(cfg, stmt_copy, &then_block));
    CG_TEST_ASSERT(runner, cg_own_state_at(own, 0, 0, then_block) == CG_OWN_LIFECYCLE_UNALLOCATED);
    CG_TEST_ASSERT(runner, cg_own_state_at(own, 0, 0, cfg->exit) == CG_OWN_LIFECYCLE_LIVE);
    char *explain = cg_own_explain(own, 0, 0, then_block);
    CG_TEST_ASSERT(runner, explain != NULL);
    CG_TEST_ASSERT_STR_CONTAINS(runner, explain, "not allocated on any path");
    free(explain);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* `p = malloc(10); q = p; if (c) { free(q); } else { p = realloc(p, 20); }`
 * — the explanation scopes transitions to the queried program point: the
 * entry-side block names no release or replacement (both operations are
 * downstream), the then block names only the free, the else block only the
 * realloc, and the join names both. */
static int test_explanation_scope(cg_test_runner_t *runner) {
    own_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_c = add_local(&env, func, "c", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_c != NULL && var_p != NULL && var_q != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 3);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc, 3) : NULL;
    cg_ir_stmt_t *stmt_copy =
        alloc != NULL ? assign(&env, var_ref(&env, var_q, 4), var_ref(&env, var_p, 4), 4) : NULL;
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_q, 6), 6);
    cg_ir_expr_t *grown = realloc_call(&env, var_ref(&env, var_p, 8), 8);
    cg_ir_stmt_t *stmt_realloc =
        grown != NULL ? assign(&env, var_ref(&env, var_p, 8), grown, 8) : NULL;
    cg_ir_stmt_t *then_body[1] = {stmt_free};
    cg_ir_stmt_t *else_body[1] = {stmt_realloc};
    cg_ir_stmt_t *if_one =
        stmt_free != NULL && stmt_realloc != NULL && var_c != NULL
            ? if_stmt(&env, var_ref(&env, var_c, 5), block_of(&env, then_body, 1, 6),
                      block_of(&env, else_body, 1, 8), 5)
            : NULL;
    cg_ir_stmt_t *body[3] = {stmt_alloc, stmt_copy, if_one};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_copy != NULL && stmt_free != NULL &&
                               stmt_realloc != NULL && if_one != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    own_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_own_solution_t *own = chain.ownership;
    const cg_cfg_t *cfg = chain.points_to->cfgs[0];
    size_t entry_block = 0;
    size_t then_block = 0;
    size_t else_block = 0;
    CG_TEST_ASSERT(runner, find_block(cfg, stmt_alloc, &entry_block) &&
                               find_block(cfg, stmt_free, &then_block) &&
                               find_block(cfg, stmt_realloc, &else_block));

    /* Entry-side block: live, no transition clauses. */
    char *entry_explain = cg_own_explain(own, 0, 0, entry_block);
    CG_TEST_ASSERT(runner, entry_explain != NULL);
    CG_TEST_ASSERT_STR_CONTAINS(runner, entry_explain, "is live");
    CG_TEST_ASSERT(runner, strstr(entry_explain, "released") == NULL &&
                               strstr(entry_explain, "replaced") == NULL);
    free(entry_explain);

    /* Then block: only the free (definite inside the branch). */
    char *then_explain = cg_own_explain(own, 0, 0, then_block);
    CG_TEST_ASSERT(runner, then_explain != NULL);
    CG_TEST_ASSERT_STR_CONTAINS(runner, then_explain, "released by free at line 6 on all paths");
    CG_TEST_ASSERT(runner, strstr(then_explain, "replaced") == NULL);
    free(then_explain);

    /* Else block: only the realloc (definite inside the branch). */
    char *else_explain = cg_own_explain(own, 0, 0, else_block);
    CG_TEST_ASSERT(runner, else_explain != NULL);
    CG_TEST_ASSERT_STR_CONTAINS(runner, else_explain, "replaced by realloc at line 8 on all paths");
    CG_TEST_ASSERT(runner, strstr(else_explain, "released") == NULL);
    free(else_explain);

    /* The join: both operations, each on some paths. */
    char *join_explain = cg_own_explain(own, 0, 0, cfg->exit);
    CG_TEST_ASSERT(runner, join_explain != NULL);
    CG_TEST_ASSERT_STR_CONTAINS(runner, join_explain, "released by free at line 6 on some paths");
    CG_TEST_ASSERT_STR_CONTAINS(runner, join_explain,
                                "replaced by realloc at line 8 on some paths");
    free(join_explain);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* Holder queries follow the points-to sets in node order: every pointer
 * referencing the resource counts, aliases included. */
static int test_holder_query(cg_test_runner_t *runner) {
    own_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    cg_ir_variable_t *var_r = add_local(&env, func, "r", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL && var_q != NULL && var_r != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 3);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc, 3) : NULL;
    cg_ir_stmt_t *stmt_copy_q =
        alloc != NULL ? assign(&env, var_ref(&env, var_q, 4), var_ref(&env, var_p, 4), 4) : NULL;
    cg_ir_stmt_t *stmt_copy_r =
        alloc != NULL ? assign(&env, var_ref(&env, var_r, 5), var_ref(&env, var_p, 5), 5) : NULL;
    cg_ir_stmt_t *body[3] = {stmt_alloc, stmt_copy_q, stmt_copy_r};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_copy_q != NULL && stmt_copy_r != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    own_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_own_solution_t *own = chain.ownership;
    size_t exit_block = chain.points_to->cfgs[0]->exit;
    CG_TEST_ASSERT(runner, cg_own_holder_count(own, 0, 0, exit_block) == 3);
    CG_TEST_ASSERT(runner, cg_own_holder_at(own, 0, 0, exit_block, 0) == var_p &&
                               cg_own_holder_at(own, 0, 0, exit_block, 1) == var_q &&
                               cg_own_holder_at(own, 0, 0, exit_block, 2) == var_r &&
                               cg_own_holder_at(own, 0, 0, exit_block, 3) == NULL);
    /* Invalid function index holds nothing. */
    CG_TEST_ASSERT(runner, cg_own_holder_count(own, 0, 1, exit_block) == 0 &&
                               cg_own_holder_at(own, 0, 1, exit_block, 0) == NULL);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

/* Builds `void f(void) { p = malloc(10); p = realloc(p, 20); free(p); }`
 * into a fresh module + CFG for the determinism comparison. */
static bool build_determinism_module(cg_ir_module_t **module_out, cg_cfg_t **cfg_out) {
    *module_out = NULL;
    *cfg_out = NULL;
    cg_ir_module_t *module = cg_ir_module_new();
    if (module == NULL) {
        return false;
    }
    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    const cg_ir_type_t *ptr_type = int_type != NULL ? cg_ir_type_pointer(module, int_type) : NULL;
    const cg_ir_type_t *fn_type =
        int_type != NULL ? cg_ir_type_function(module, int_type, NULL, 0) : NULL;
    cg_ir_function_t *func = ptr_type != NULL && fn_type != NULL
                                 ? cg_ir_function_new(module, "f", fn_type, span_on_line(1))
                                 : NULL;
    cg_ir_variable_t *var_p =
        func != NULL ? cg_ir_variable_new(module, "p", ptr_type, span_on_line(2)) : NULL;
    if (func == NULL || var_p == NULL || !cg_ir_function_add_local(func, var_p)) {
        cg_ir_module_free(module);
        return false;
    }
    cg_ir_expr_t *size = cg_ir_expr_const_int(module, 10, int_type, span_on_line(3));
    cg_ir_expr_t *alloc_args[1] = {size};
    cg_ir_expr_t *alloc =
        size != NULL
            ? cg_ir_expr_call(module, cg_ir_expr_func_ref(module, "malloc", NULL, span_on_line(3)),
                              alloc_args, 1, span_on_line(3))
            : NULL;
    cg_ir_expr_t *realloc_arg = cg_ir_expr_var_ref(module, var_p, span_on_line(4));
    cg_ir_expr_t *size_two = cg_ir_expr_const_int(module, 20, int_type, span_on_line(4));
    cg_ir_expr_t *realloc_args[2] = {realloc_arg, size_two};
    cg_ir_expr_t *realloc_call_expr =
        realloc_arg != NULL && size_two != NULL
            ? cg_ir_expr_call(module, cg_ir_expr_func_ref(module, "realloc", NULL, span_on_line(4)),
                              realloc_args, 2, span_on_line(4))
            : NULL;
    cg_ir_expr_t *free_arg = cg_ir_expr_var_ref(module, var_p, span_on_line(5));
    cg_ir_expr_t *free_call =
        free_arg != NULL
            ? cg_ir_expr_call(module, cg_ir_expr_func_ref(module, "free", NULL, span_on_line(5)),
                              &free_arg, 1, span_on_line(5))
            : NULL;
    cg_ir_stmt_t *stmts[3];
    stmts[0] = alloc != NULL
                   ? cg_ir_stmt_assign(module, cg_ir_expr_var_ref(module, var_p, span_on_line(3)),
                                       alloc, span_on_line(3))
                   : NULL;
    stmts[1] = realloc_call_expr != NULL
                   ? cg_ir_stmt_assign(module, cg_ir_expr_var_ref(module, var_p, span_on_line(4)),
                                       realloc_call_expr, span_on_line(4))
                   : NULL;
    stmts[2] = free_call != NULL ? cg_ir_stmt_expr(module, free_call, span_on_line(5)) : NULL;
    if (stmts[0] == NULL || stmts[1] == NULL || stmts[2] == NULL) {
        cg_ir_module_free(module);
        return false;
    }
    cg_ir_stmt_t *body = cg_ir_stmt_block(module, stmts, 3, span_on_line(3));
    if (body == NULL || !cg_ir_function_set_body(func, body)) {
        cg_ir_module_free(module);
        return false;
    }
    cg_cfg_t *cfg = cg_cfg_build(func);
    if (cfg == NULL) {
        cg_ir_module_free(module);
        return false;
    }
    *module_out = module;
    *cfg_out = cfg;
    return true;
}

/* Repeated runs over equivalent modules produce identical facts, states,
 * and recorded transitions. */
/* The path-fact lattice join obeys its algebra directly: all-false facts
 * are the identity, the may-dimensions join with OR, the all-paths
 * dimensions with AND, and the join is commutative and idempotent. */
static int test_facts_join_lattice(cg_test_runner_t *runner) {
    cg_own_facts_t bottom = {false, false, false, false, false};
    cg_own_facts_t may_release = {true, true, false, false, false};
    cg_own_facts_t definite_release = {true, true, true, false, false};
    cg_own_facts_t moved = {true, false, false, true, false};

    cg_own_facts_t identity = may_release;
    cg_own_facts_join(&identity, &bottom);
    bool identity_ok = memcmp(&identity, &may_release, sizeof(identity)) == 0;

    cg_own_facts_t or_join = bottom;
    cg_own_facts_join(&or_join, &may_release);
    cg_own_facts_join(&or_join, &definite_release);
    bool or_ok = or_join.allocated && or_join.released && !or_join.released_all;

    /* AND at the all-paths dimension: a path that skipped the release keeps
     * the merged point from asserting a definite one. */
    cg_own_facts_t and_join = definite_release;
    cg_own_facts_join(&and_join, &may_release);
    bool and_ok = and_join.released && !and_join.released_all;
    cg_own_facts_t both_definite = definite_release;
    cg_own_facts_join(&both_definite, &definite_release);
    bool definite_ok = both_definite.released_all;

    cg_own_facts_t left = may_release;
    cg_own_facts_t right = moved;
    cg_own_facts_join(&left, &right);
    cg_own_facts_t mirrored = moved;
    cg_own_facts_join(&mirrored, &may_release);
    bool commutative_ok = memcmp(&left, &mirrored, sizeof(left)) == 0;
    bool cross_ok = left.allocated && left.released && left.moved && !left.moved_all;

    cg_own_facts_t idempotent = may_release;
    cg_own_facts_join(&idempotent, &may_release);
    bool idempotent_ok = memcmp(&idempotent, &may_release, sizeof(idempotent)) == 0;

    CG_TEST_ASSERT(runner, identity_ok);
    CG_TEST_ASSERT(runner, or_ok);
    CG_TEST_ASSERT(runner, and_ok);
    CG_TEST_ASSERT(runner, definite_ok);
    CG_TEST_ASSERT(runner, commutative_ok);
    CG_TEST_ASSERT(runner, cross_ok);
    CG_TEST_ASSERT(runner, idempotent_ok);
    return 0;
}

/* `p = malloc(10); while (c) { while (d) { q = malloc(20); if (e) { free(p); } } }`
 * — nested back edges: the conditional free of `p` reaches the inner header
 * and the outer exit as POSSIBLY_FREED (the paths that skipped the loop
 * bodies keep the all-paths dimension clear), while the inner allocation of
 * `q` propagates outward through the nested back edges as may-allocated,
 * LIVE at the inner header and the outer exit, never released. */
static int test_nested_loop_states(cg_test_runner_t *runner) {
    own_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_c = add_local(&env, func, "c", env.int_type, 2);
    cg_ir_variable_t *var_d = add_local(&env, func, "d", env.int_type, 2);
    cg_ir_variable_t *var_e = add_local(&env, func, "e", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_c != NULL && var_d != NULL && var_e != NULL &&
                               var_p != NULL && var_q != NULL);

    cg_ir_expr_t *alloc_p = alloc_call(&env, "malloc", 4);
    cg_ir_stmt_t *stmt_alloc_p =
        alloc_p != NULL ? assign(&env, var_ref(&env, var_p, 4), alloc_p, 4) : NULL;
    cg_ir_expr_t *alloc_q = alloc_call(&env, "malloc", 7);
    cg_ir_stmt_t *stmt_alloc_q =
        alloc_q != NULL ? assign(&env, var_ref(&env, var_q, 7), alloc_q, 7) : NULL;
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_p, 8), 8);
    cg_ir_stmt_t *free_body[1] = {stmt_free};
    cg_ir_stmt_t *if_one =
        stmt_free != NULL && var_e != NULL
            ? if_stmt(&env, var_ref(&env, var_e, 8), block_of(&env, free_body, 1, 8), NULL, 8)
            : NULL;
    cg_ir_stmt_t *inner_body[2] = {stmt_alloc_q, if_one};
    cg_ir_stmt_t *inner =
        stmt_alloc_q != NULL && if_one != NULL && var_d != NULL
            ? while_stmt(&env, var_ref(&env, var_d, 6), block_of(&env, inner_body, 2, 7), 6)
            : NULL;
    cg_ir_stmt_t *outer_body[1] = {inner};
    cg_ir_stmt_t *outer =
        inner != NULL && var_c != NULL
            ? while_stmt(&env, var_ref(&env, var_c, 5), block_of(&env, outer_body, 1, 6), 5)
            : NULL;
    cg_ir_stmt_t *body[2] = {stmt_alloc_p, outer};
    CG_TEST_ASSERT(runner, stmt_alloc_p != NULL && stmt_alloc_q != NULL && stmt_free != NULL &&
                               if_one != NULL && inner != NULL && outer != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 4)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    own_chain_t chain;
    CG_TEST_ASSERT(runner, chain_solve(&env, &chain));
    cg_own_solution_t *own = chain.ownership;
    const cg_cfg_t *cfg = chain.points_to->cfgs[0];

    /* Resource identities follow their allocation calls. */
    size_t res_p = CG_PT_NO_INDEX;
    size_t res_q = CG_PT_NO_INDEX;
    for (size_t idx = 0; idx < own->resources->resource_count; idx++) {
        const cg_resource_t *resource = cg_resource_at(own->resources, idx);
        if (resource == NULL) {
            continue;
        }
        if (resource->call == alloc_p) {
            res_p = idx;
        } else if (resource->call == alloc_q) {
            res_q = idx;
        }
    }
    CG_TEST_ASSERT(runner, res_p != CG_PT_NO_INDEX && res_q != CG_PT_NO_INDEX);

    size_t inner_header = 0;
    CG_TEST_ASSERT(runner, find_block(cfg, inner, &inner_header));

    /* The conditional free reaches the inner header through the back edge as
     * a may-release; the zero-iteration paths keep it from being definite. */
    CG_TEST_ASSERT(runner,
                   cg_own_state_at(own, res_p, 0, inner_header) == CG_OWN_LIFECYCLE_POSSIBLY_FREED);
    CG_TEST_ASSERT(runner,
                   cg_own_state_at(own, res_p, 0, cfg->exit) == CG_OWN_LIFECYCLE_POSSIBLY_FREED);
    const cg_own_facts_t *exit_facts = cg_own_facts_at(own, res_p, 0, cfg->exit);
    CG_TEST_ASSERT(runner, exit_facts != NULL && exit_facts->allocated && exit_facts->released &&
                               !exit_facts->released_all);

    /* The inner allocation propagates outward through the nested back edges:
     * may-allocated at the inner header, LIVE and never released at the
     * outer exit. */
    CG_TEST_ASSERT(runner, cg_own_state_at(own, res_q, 0, inner_header) == CG_OWN_LIFECYCLE_LIVE);
    CG_TEST_ASSERT(runner, cg_own_state_at(own, res_q, 0, cfg->exit) == CG_OWN_LIFECYCLE_LIVE);
    const cg_own_facts_t *q_facts = cg_own_facts_at(own, res_q, 0, cfg->exit);
    CG_TEST_ASSERT(runner, q_facts != NULL && q_facts->allocated && !q_facts->released);

    chain_free(&chain);
    env_free(&env);
    return 0;
}

static int test_determinism(cg_test_runner_t *runner) {
    cg_ir_module_t *module_one = NULL;
    cg_cfg_t *cfg_one = NULL;
    cg_ir_module_t *module_two = NULL;
    cg_cfg_t *cfg_two = NULL;
    CG_TEST_ASSERT(runner, build_determinism_module(&module_one, &cfg_one));
    CG_TEST_ASSERT(runner, build_determinism_module(&module_two, &cfg_two));
    const cg_cfg_t *cfgs_one[1] = {cfg_one};
    const cg_cfg_t *cfgs_two[1] = {cfg_two};
    cg_pt_flow_solution_t *flow_one = cg_pt_solve_flow(module_one, cfgs_one, 1, NULL);
    cg_pt_flow_solution_t *flow_two = cg_pt_solve_flow(module_two, cfgs_two, 1, NULL);
    CG_TEST_ASSERT(runner, flow_one != NULL && flow_two != NULL);
    cg_resource_solution_t *res_one = cg_resource_solve(flow_one, NULL);
    cg_resource_solution_t *res_two = cg_resource_solve(flow_two, NULL);
    CG_TEST_ASSERT(runner, res_one != NULL && res_two != NULL);
    cg_own_solution_t *own_one = cg_own_solve(res_one);
    cg_own_solution_t *own_two = cg_own_solve(res_two);
    CG_TEST_ASSERT(runner, own_one != NULL && own_two != NULL);

    bool same = own_one->converged && own_two->converged &&
                own_one->resources->resource_count == own_two->resources->resource_count &&
                own_one->resources->resource_count == 2;
    /* Per-block facts match. */
    for (size_t block = 0; same && block < cfg_one->block_count; block++) {
        for (size_t res = 0; same && res < own_one->resources->resource_count; res++) {
            const cg_own_facts_t *left = cg_own_facts_at(own_one, res, 0, block);
            const cg_own_facts_t *right = cg_own_facts_at(own_two, res, 0, block);
            same = left != NULL && right != NULL && memcmp(left, right, sizeof(*left)) == 0;
        }
    }
    /* States and transitions match. */
    for (size_t res = 0; same && res < own_one->resources->resource_count; res++) {
        same = cg_own_state_at(own_one, res, 0, cfg_one->exit) ==
                   cg_own_state_at(own_two, res, 0, cfg_two->exit) &&
               cg_own_transition_count(own_one, res) == cg_own_transition_count(own_two, res);
    }
    CG_TEST_ASSERT(runner, same);
    CG_TEST_ASSERT(runner,
                   cg_own_state_at(own_one, 0, 0, cfg_one->exit) == CG_OWN_LIFECYCLE_MOVED &&
                       cg_own_state_at(own_one, 1, 0, cfg_one->exit) == CG_OWN_LIFECYCLE_FREED);

    cg_own_solution_free(own_two);
    cg_own_solution_free(own_one);
    cg_resource_solution_free(res_two);
    cg_resource_solution_free(res_one);
    cg_pt_flow_solution_free(flow_two);
    cg_pt_flow_solution_free(flow_one);
    cg_cfg_free(cfg_two);
    cg_ir_module_free(module_two);
    cg_cfg_free(cfg_one);
    cg_ir_module_free(module_one);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0};
    CG_TEST_RUN(&runner, test_invalid_input);
    CG_TEST_RUN(&runner, test_basic_alloc_live);
    CG_TEST_RUN(&runner, test_basic_free);
    CG_TEST_RUN(&runner, test_conditional_free_possibly);
    CG_TEST_RUN(&runner, test_conditional_free_all_paths);
    CG_TEST_RUN(&runner, test_sequential_double_free);
    CG_TEST_RUN(&runner, test_alias_aware_release);
    CG_TEST_RUN(&runner, test_alias_not_transfer);
    CG_TEST_RUN(&runner, test_realloc_move);
    CG_TEST_RUN(&runner, test_realloc_conditional);
    CG_TEST_RUN(&runner, test_loop_may_free);
    CG_TEST_RUN(&runner, test_loop_body_alloc_may_free);
    CG_TEST_RUN(&runner, test_unallocated_branch);
    CG_TEST_RUN(&runner, test_explanation_scope);
    CG_TEST_RUN(&runner, test_holder_query);
    CG_TEST_RUN(&runner, test_facts_join_lattice);
    CG_TEST_RUN(&runner, test_nested_loop_states);
    CG_TEST_RUN(&runner, test_determinism);

    (void)fprintf(stdout, "unit_ownership: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}

// NOLINTEND(readability-function-cognitive-complexity)