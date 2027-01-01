#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/ir.h"
#include "test_harness.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Flow-sensitive points-to tests over hand-built IR modules with per-function
 * CFGs. The contract under test is documented in cguard/analysis.h:
 * assignment-kill transfer per block, union merge at block entry, least fixed
 * point over a block worklist. Tests query block-exit (OUT) states via
 * cg_pt_flow_points_to_at.
 *
 * Test bodies are flat, assert-dense sequences by design; the cognitive
 * complexity they carry comes from CG_TEST_ASSERT/CG_TEST_RUN expansions,
 * so the check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

/* Tests build at most a handful of functions; a fixed CFG array keeps the
 * environment stack-owned. */
#define FLOW_ENV_CFG_CAPACITY 4

typedef struct flow_env {
    cg_ir_module_t *module;
    const cg_ir_type_t *int_type;
    const cg_ir_type_t *ptr_type;
    const cg_ir_type_t *fn_type;
    /* One CFG per module function, indexed like the functions. */
    cg_cfg_t *cfgs[FLOW_ENV_CFG_CAPACITY];
    size_t cfg_count;
} flow_env_t;

static cg_ir_span_t span_on_line(unsigned int line) {
    cg_ir_span_t span;
    memset(&span, 0, sizeof(span));
    span.begin.line = line;
    span.end.line = line;
    span.end.column = 1;
    return span;
}

static bool env_init(flow_env_t *env) {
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
static bool env_add_cfg(flow_env_t *env, cg_ir_function_t *func) {
    if (env->cfg_count >= FLOW_ENV_CFG_CAPACITY) {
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
static const cg_cfg_t *const *env_cfg_view(const flow_env_t *env) {
    return (const cg_cfg_t *const *)env->cfgs;
}

static void env_free(flow_env_t *env) {
    for (size_t idx = 0; idx < env->cfg_count; idx++) {
        cg_cfg_free(env->cfgs[idx]);
        env->cfgs[idx] = NULL;
    }
    env->cfg_count = 0;
    cg_ir_module_free(env->module);
    env->module = NULL;
}

static cg_ir_function_t *add_function(flow_env_t *env, const char *name, bool has_body) {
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

static cg_ir_variable_t *add_local(flow_env_t *env, cg_ir_function_t *func, const char *name,
                                   const cg_ir_type_t *type, unsigned int line) {
    cg_ir_variable_t *var = cg_ir_variable_new(env->module, name, type, span_on_line(line));
    if (var == NULL || !cg_ir_function_add_local(func, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_expr_t *var_ref(flow_env_t *env, const cg_ir_variable_t *var, unsigned int line) {
    return cg_ir_expr_var_ref(env->module, var, span_on_line(line));
}

static cg_ir_expr_t *addr_of(flow_env_t *env, cg_ir_expr_t *operand, unsigned int line) {
    return cg_ir_expr_addr_of(env->module, operand, span_on_line(line));
}

static cg_ir_stmt_t *assign(flow_env_t *env, cg_ir_expr_t *target, cg_ir_expr_t *value,
                            unsigned int line) {
    return cg_ir_stmt_assign(env->module, target, value, span_on_line(line));
}

static cg_ir_stmt_t *block_of(flow_env_t *env, cg_ir_stmt_t *const *stmts, size_t count,
                              unsigned int line) {
    return cg_ir_stmt_block(env->module, stmts, count, span_on_line(line));
}

/* --- Solution queries --- */

static const cg_pt_node_t *flow_var_node(const cg_pt_flow_solution_t *solution,
                                         const cg_ir_variable_t *var) {
    return cg_pt_flow_find_variable_node(solution, var);
}

/* Finds the STACK object of `var` in the flow solution. */
static size_t flow_object_of(const cg_pt_flow_solution_t *solution, const cg_ir_variable_t *var) {
    for (size_t idx = 0; idx < solution->base.node_count; idx++) {
        const cg_pt_node_t *node = &solution->base.nodes[idx];
        if (node->kind == CG_PT_NODE_OBJECT && node->object_kind == CG_PT_OBJECT_STACK &&
            node->variable == var) {
            return node->index;
        }
    }
    return CG_PT_NO_INDEX;
}

static size_t flow_field_node_of(const cg_pt_flow_solution_t *solution, size_t base,
                                 size_t field_index) {
    for (size_t idx = 0; idx < solution->base.node_count; idx++) {
        const cg_pt_node_t *node = &solution->base.nodes[idx];
        if (node->kind == CG_PT_NODE_OBJECT && node->object_kind == CG_PT_OBJECT_FIELD &&
            node->field_base == base && node->field_index == field_index) {
            return node->index;
        }
    }
    return CG_PT_NO_INDEX;
}

static bool set_points_to(const cg_pt_set_t *set, size_t object) {
    if (set == NULL) {
        return false;
    }
    for (size_t idx = 0; idx < set->count; idx++) {
        if (set->items[idx] == object) {
            return true;
        }
    }
    return false;
}

static bool set_only(const cg_pt_set_t *set, size_t object) {
    return set != NULL && set->count == 1 && set->items[0] == object;
}

/* --- Tests --- */

static int test_null_and_invalid_args(cg_test_runner_t *runner) {
    CG_TEST_ASSERT(runner, cg_pt_solve_flow(NULL, NULL, 0, NULL) == NULL);
    cg_pt_flow_solution_free(NULL);
    CG_TEST_ASSERT(runner, cg_pt_flow_find_variable_node(NULL, NULL) == NULL);
    CG_TEST_ASSERT(runner, cg_pt_flow_points_to_at(NULL, NULL, 0) == NULL);

    flow_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    CG_TEST_ASSERT(runner, func != NULL);
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    /* cfg_count must equal the module function count. */
    CG_TEST_ASSERT(runner, cg_pt_solve_flow(env.module, env_cfg_view(&env), 0, NULL) == NULL);
    CG_TEST_ASSERT(runner, cg_pt_solve_flow(env.module, env_cfg_view(&env), 2, NULL) == NULL);
    /* A non-NULL cfgs with cfg_count > 0 is required. */
    CG_TEST_ASSERT(runner, cg_pt_solve_flow(env.module, NULL, 1, NULL) == NULL);

    cg_pt_flow_solution_t *solution =
        cg_pt_solve_flow(env.module, env_cfg_view(&env), env.cfg_count, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    /* The CFG must be built from the function at its own index: a second
     * function shifts the alignment and invalidates the array. */
    cg_ir_function_t *second = add_function(&env, "g", true);
    CG_TEST_ASSERT(runner, second != NULL && env_add_cfg(&env, second));
    const cg_cfg_t *const swapped[2] = {env.cfgs[1], env.cfgs[0]};
    CG_TEST_ASSERT(runner, cg_pt_solve_flow(env.module, swapped, 2, NULL) == NULL);
    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

static int test_empty_module(cg_test_runner_t *runner) {
    flow_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_pt_flow_solution_t *solution = cg_pt_solve_flow(env.module, NULL, 0, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    CG_TEST_ASSERT(runner, solution->base.node_count == 0 && solution->base.constraint_count == 0 &&
                               solution->base.converged && solution->base.module == env.module);
    CG_TEST_ASSERT(runner, solution->out_states == NULL && solution->total_state_blocks == 0);
    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* `if (c) { p = &a; q = p; } else { p = &b; r = p; }` — reassignments on
 * different paths stay separated at the join. */
static int test_flow_reassignment_paths(cg_test_runner_t *runner) {
    flow_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_c = add_local(&env, func, "c", env.int_type, 2);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_b = add_local(&env, func, "b", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    cg_ir_variable_t *var_r = add_local(&env, func, "r", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_c != NULL && var_a != NULL && var_b != NULL &&
                               var_p != NULL && var_q != NULL && var_r != NULL);

    cg_ir_stmt_t *then_assign_one =
        assign(&env, var_ref(&env, var_p, 4), addr_of(&env, var_ref(&env, var_a, 4), 4), 4);
    cg_ir_stmt_t *then_assign_two =
        assign(&env, var_ref(&env, var_q, 5), var_ref(&env, var_p, 5), 5);
    cg_ir_stmt_t *then_body[2] = {then_assign_one, then_assign_two};
    cg_ir_stmt_t *else_assign_one =
        assign(&env, var_ref(&env, var_p, 7), addr_of(&env, var_ref(&env, var_b, 7), 7), 7);
    cg_ir_stmt_t *else_assign_two =
        assign(&env, var_ref(&env, var_r, 8), var_ref(&env, var_p, 8), 8);
    cg_ir_stmt_t *else_body[2] = {else_assign_one, else_assign_two};
    CG_TEST_ASSERT(runner, then_body[0] != NULL && then_body[1] != NULL && else_body[0] != NULL &&
                               else_body[1] != NULL);
    cg_ir_stmt_t *if_stmt =
        cg_ir_stmt_if(env.module, var_ref(&env, var_c, 3), block_of(&env, then_body, 2, 4),
                      block_of(&env, else_body, 2, 7), span_on_line(3));
    CG_TEST_ASSERT(runner, if_stmt != NULL);
    cg_ir_stmt_t *body[1] = {if_stmt};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 1, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution =
        cg_pt_solve_flow(env.module, env_cfg_view(&env), env.cfg_count, NULL);
    CG_TEST_ASSERT(runner,
                   solution != NULL && solution->base.converged && solution->iterations > 0);
    const cg_cfg_t *cfg = env.cfgs[0];
    size_t object_a = flow_object_of(solution, var_a);
    size_t object_b = flow_object_of(solution, var_b);
    const cg_pt_node_t *node_q = flow_var_node(solution, var_q);
    const cg_pt_node_t *node_r = flow_var_node(solution, var_r);
    const cg_pt_node_t *node_p = flow_var_node(solution, var_p);
    CG_TEST_ASSERT(runner, object_a != CG_PT_NO_INDEX && object_b != CG_PT_NO_INDEX &&
                               node_q != NULL && node_r != NULL && node_p != NULL);
    /* At the exit: q captured a, r captured b, p merged both. */
    const cg_pt_set_t *set_q = cg_pt_flow_points_to_at(solution, node_q, cfg->exit);
    const cg_pt_set_t *set_r = cg_pt_flow_points_to_at(solution, node_r, cfg->exit);
    const cg_pt_set_t *set_p = cg_pt_flow_points_to_at(solution, node_p, cfg->exit);
    CG_TEST_ASSERT(runner, set_only(set_q, object_a));
    CG_TEST_ASSERT(runner, set_only(set_r, object_b));
    CG_TEST_ASSERT(runner, set_p != NULL && set_p->count == 2 && set_points_to(set_p, object_a) &&
                               set_points_to(set_p, object_b));

    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Straight-line reassignment with kill semantics: `p = &a; q = p; p = &b;
 * r = q;` ends with p -> b, q -> a, r -> a. */
static int test_flow_straight_line_kill(cg_test_runner_t *runner) {
    flow_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_b = add_local(&env, func, "b", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    cg_ir_variable_t *var_r = add_local(&env, func, "r", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_a != NULL && var_b != NULL && var_p != NULL &&
                               var_q != NULL && var_r != NULL);

    cg_ir_stmt_t *stmt_one =
        assign(&env, var_ref(&env, var_p, 3), addr_of(&env, var_ref(&env, var_a, 3), 3), 3);
    cg_ir_stmt_t *stmt_two = assign(&env, var_ref(&env, var_q, 4), var_ref(&env, var_p, 4), 4);
    cg_ir_stmt_t *stmt_three =
        assign(&env, var_ref(&env, var_p, 5), addr_of(&env, var_ref(&env, var_b, 5), 5), 5);
    cg_ir_stmt_t *stmt_four = assign(&env, var_ref(&env, var_r, 6), var_ref(&env, var_q, 6), 6);
    CG_TEST_ASSERT(runner,
                   stmt_one != NULL && stmt_two != NULL && stmt_three != NULL && stmt_four != NULL);
    cg_ir_stmt_t *body[4] = {stmt_one, stmt_two, stmt_three, stmt_four};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 4, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution =
        cg_pt_solve_flow(env.module, env_cfg_view(&env), env.cfg_count, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    const cg_cfg_t *cfg = env.cfgs[0];
    size_t object_a = flow_object_of(solution, var_a);
    size_t object_b = flow_object_of(solution, var_b);
    const cg_pt_node_t *node_p = flow_var_node(solution, var_p);
    const cg_pt_node_t *node_q = flow_var_node(solution, var_q);
    const cg_pt_node_t *node_r = flow_var_node(solution, var_r);
    CG_TEST_ASSERT(runner, object_a != CG_PT_NO_INDEX && object_b != CG_PT_NO_INDEX &&
                               node_p != NULL && node_q != NULL && node_r != NULL);
    const cg_pt_set_t *set_p = cg_pt_flow_points_to_at(solution, node_p, cfg->exit);
    const cg_pt_set_t *set_q = cg_pt_flow_points_to_at(solution, node_q, cfg->exit);
    const cg_pt_set_t *set_r = cg_pt_flow_points_to_at(solution, node_r, cfg->exit);
    /* The second assignment killed p's first value; q and r captured the
     * values as they were at their copy points. */
    CG_TEST_ASSERT(runner, set_only(set_p, object_b));
    CG_TEST_ASSERT(runner, set_only(set_q, object_a));
    CG_TEST_ASSERT(runner, set_only(set_r, object_a));

    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Global storage flows through the engine like any variable: the store into
 * the global captures the target, and a later store kills the previous one. */
static int test_flow_global_store_kill(cg_test_runner_t *runner) {
    flow_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_b = add_local(&env, func, "b", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *global_g = cg_ir_variable_new(env.module, "g", env.ptr_type, span_on_line(1));
    CG_TEST_ASSERT(runner, func != NULL && var_a != NULL && var_b != NULL && var_p != NULL &&
                               global_g != NULL);
    CG_TEST_ASSERT(runner, cg_ir_module_add_global(env.module, global_g));

    /* p = &a; g = p; p = &b; g = p; */
    cg_ir_stmt_t *stmt_one =
        assign(&env, var_ref(&env, var_p, 3), addr_of(&env, var_ref(&env, var_a, 3), 3), 3);
    cg_ir_stmt_t *stmt_two = assign(&env, var_ref(&env, global_g, 4), var_ref(&env, var_p, 4), 4);
    cg_ir_stmt_t *stmt_three =
        assign(&env, var_ref(&env, var_p, 5), addr_of(&env, var_ref(&env, var_b, 5), 5), 5);
    cg_ir_stmt_t *stmt_four = assign(&env, var_ref(&env, global_g, 6), var_ref(&env, var_p, 6), 6);
    CG_TEST_ASSERT(runner,
                   stmt_one != NULL && stmt_two != NULL && stmt_three != NULL && stmt_four != NULL);
    cg_ir_stmt_t *body[4] = {stmt_one, stmt_two, stmt_three, stmt_four};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 4, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution =
        cg_pt_solve_flow(env.module, env_cfg_view(&env), env.cfg_count, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    const cg_cfg_t *cfg = env.cfgs[0];
    size_t object_a = flow_object_of(solution, var_a);
    size_t object_b = flow_object_of(solution, var_b);
    const cg_pt_node_t *node_g = flow_var_node(solution, global_g);
    CG_TEST_ASSERT(runner,
                   object_a != CG_PT_NO_INDEX && object_b != CG_PT_NO_INDEX && node_g != NULL);
    const cg_pt_set_t *set_g = cg_pt_flow_points_to_at(solution, node_g, cfg->exit);
    /* The second store killed the global's first value. */
    CG_TEST_ASSERT(runner, set_only(set_g, object_b));

    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Loops merge at the header: `p = &a; while (c) { p = &b; }` ends with
 * p -> {a, b}. */
static int test_flow_loop_merge(cg_test_runner_t *runner) {
    flow_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_c = add_local(&env, func, "c", env.int_type, 2);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_b = add_local(&env, func, "b", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_c != NULL && var_a != NULL && var_b != NULL &&
                               var_p != NULL);

    cg_ir_stmt_t *pre =
        assign(&env, var_ref(&env, var_p, 3), addr_of(&env, var_ref(&env, var_a, 3), 3), 3);
    cg_ir_stmt_t *loop_body =
        assign(&env, var_ref(&env, var_p, 5), addr_of(&env, var_ref(&env, var_b, 5), 5), 5);
    CG_TEST_ASSERT(runner, pre != NULL && loop_body != NULL);
    cg_ir_stmt_t *loop = cg_ir_stmt_while(env.module, var_ref(&env, var_c, 4),
                                          block_of(&env, &loop_body, 1, 5), span_on_line(4));
    CG_TEST_ASSERT(runner, loop != NULL);
    cg_ir_stmt_t *body[2] = {pre, loop};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution =
        cg_pt_solve_flow(env.module, env_cfg_view(&env), env.cfg_count, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    const cg_cfg_t *cfg = env.cfgs[0];
    size_t object_a = flow_object_of(solution, var_a);
    size_t object_b = flow_object_of(solution, var_b);
    const cg_pt_node_t *node_p = flow_var_node(solution, var_p);
    CG_TEST_ASSERT(runner,
                   object_a != CG_PT_NO_INDEX && object_b != CG_PT_NO_INDEX && node_p != NULL);
    const cg_pt_set_t *set_p = cg_pt_flow_points_to_at(solution, node_p, cfg->exit);
    CG_TEST_ASSERT(runner, set_p != NULL && set_p->count == 2 && set_points_to(set_p, object_a) &&
                               set_points_to(set_p, object_b));

    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* A load only sees stores that precede it: `x = *p; *p = &b;` keeps x empty
 * (the flow-insensitive engine would report x -> b). */
static int test_flow_load_before_store(cg_test_runner_t *runner) {
    flow_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_b = add_local(&env, func, "b", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_x = add_local(&env, func, "x", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_a != NULL && var_b != NULL && var_p != NULL &&
                               var_x != NULL);

    cg_ir_stmt_t *stmt_one =
        assign(&env, var_ref(&env, var_p, 3), addr_of(&env, var_ref(&env, var_a, 3), 3), 3);
    cg_ir_stmt_t *stmt_two =
        assign(&env, var_ref(&env, var_x, 4),
               cg_ir_expr_deref(env.module, var_ref(&env, var_p, 4), span_on_line(4)), 4);
    cg_ir_stmt_t *stmt_three =
        assign(&env, cg_ir_expr_deref(env.module, var_ref(&env, var_p, 5), span_on_line(5)),
               addr_of(&env, var_ref(&env, var_b, 5), 5), 5);
    CG_TEST_ASSERT(runner, stmt_one != NULL && stmt_two != NULL && stmt_three != NULL);
    cg_ir_stmt_t *body[3] = {stmt_one, stmt_two, stmt_three};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution =
        cg_pt_solve_flow(env.module, env_cfg_view(&env), env.cfg_count, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    const cg_cfg_t *cfg = env.cfgs[0];
    size_t object_a = flow_object_of(solution, var_a);
    size_t object_b = flow_object_of(solution, var_b);
    const cg_pt_node_t *node_x = flow_var_node(solution, var_x);
    CG_TEST_ASSERT(runner,
                   object_a != CG_PT_NO_INDEX && object_b != CG_PT_NO_INDEX && node_x != NULL);
    /* The load ran before the store: x stays empty, the pointee holds b. */
    const cg_pt_set_t *set_x = cg_pt_flow_points_to_at(solution, node_x, cfg->exit);
    CG_TEST_ASSERT(runner, set_x != NULL && set_x->count == 0);
    const cg_pt_node_t *pointee = &solution->base.nodes[object_a];
    CG_TEST_ASSERT(runner, pointee->point_to_count == 1 && pointee->points_to[0] == object_b);

    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Field stores merge across branches: the field slot holds both values at
 * the join. */
static int test_flow_field_branch_merge(cg_test_runner_t *runner) {
    flow_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_field_t fields[1];
    memset(fields, 0, sizeof(fields));
    fields[0].name = "f";
    fields[0].type = env.ptr_type;
    const cg_ir_type_t *struct_type =
        cg_ir_type_composite(env.module, CG_IR_TYPE_STRUCT, fields, 1);
    const cg_ir_type_t *struct_ptr =
        struct_type != NULL ? cg_ir_type_pointer(env.module, struct_type) : NULL;
    CG_TEST_ASSERT(runner, struct_type != NULL && struct_ptr != NULL);

    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_c = add_local(&env, func, "c", env.int_type, 2);
    cg_ir_variable_t *var_s = add_local(&env, func, "s", struct_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", struct_ptr, 2);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_b = add_local(&env, func, "b", env.int_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_c != NULL && var_s != NULL && var_p != NULL &&
                               var_a != NULL && var_b != NULL);

    cg_ir_stmt_t *pre =
        assign(&env, var_ref(&env, var_p, 4), addr_of(&env, var_ref(&env, var_s, 4), 4), 4);
    cg_ir_expr_t *then_deref =
        cg_ir_expr_deref(env.module, var_ref(&env, var_p, 5), span_on_line(5));
    cg_ir_stmt_t *then_store =
        then_deref != NULL
            ? assign(&env, cg_ir_expr_field(env.module, then_deref, 0, span_on_line(5)),
                     addr_of(&env, var_ref(&env, var_a, 5), 5), 5)
            : NULL;
    cg_ir_expr_t *else_deref =
        cg_ir_expr_deref(env.module, var_ref(&env, var_p, 7), span_on_line(7));
    cg_ir_stmt_t *else_store =
        else_deref != NULL
            ? assign(&env, cg_ir_expr_field(env.module, else_deref, 0, span_on_line(7)),
                     addr_of(&env, var_ref(&env, var_b, 7), 7), 7)
            : NULL;
    CG_TEST_ASSERT(runner, pre != NULL && then_store != NULL && else_store != NULL);
    cg_ir_stmt_t *then_body[1] = {then_store};
    cg_ir_stmt_t *else_body[1] = {else_store};
    cg_ir_stmt_t *if_stmt =
        cg_ir_stmt_if(env.module, var_ref(&env, var_c, 3), block_of(&env, then_body, 1, 5),
                      block_of(&env, else_body, 1, 7), span_on_line(3));
    CG_TEST_ASSERT(runner, if_stmt != NULL);
    cg_ir_stmt_t *body[2] = {pre, if_stmt};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution =
        cg_pt_solve_flow(env.module, env_cfg_view(&env), env.cfg_count, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    size_t object_s = flow_object_of(solution, var_s);
    size_t object_a = flow_object_of(solution, var_a);
    size_t object_b = flow_object_of(solution, var_b);
    size_t slot = flow_field_node_of(solution, object_s, 0);
    CG_TEST_ASSERT(runner, object_s != CG_PT_NO_INDEX && object_a != CG_PT_NO_INDEX &&
                               object_b != CG_PT_NO_INDEX && slot != CG_PT_NO_INDEX);
    /* The slot merged both branch stores at the join. */
    const cg_pt_node_t *slot_node = &solution->base.nodes[slot];
    CG_TEST_ASSERT(runner, slot_node->point_to_count == 2);
    bool has_a = false;
    bool has_b = false;
    for (size_t idx = 0; idx < slot_node->point_to_count; idx++) {
        has_a = has_a || slot_node->points_to[idx] == object_a;
        has_b = has_b || slot_node->points_to[idx] == object_b;
    }
    CG_TEST_ASSERT(runner, has_a && has_b);

    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Functions without a CFG get variable nodes but no block states. */
static int test_flow_function_without_cfg(cg_test_runner_t *runner) {
    flow_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *with_cfg = add_function(&env, "with_cfg", true);
    cg_ir_variable_t *var_a = add_local(&env, with_cfg, "a", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, with_cfg, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, with_cfg != NULL && var_a != NULL && var_p != NULL);
    cg_ir_stmt_t *stmt =
        assign(&env, var_ref(&env, var_p, 3), addr_of(&env, var_ref(&env, var_a, 3), 3), 3);
    CG_TEST_ASSERT(runner, stmt != NULL);
    cg_ir_stmt_t *body[1] = {stmt};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(with_cfg, block_of(&env, body, 1, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, with_cfg));

    cg_ir_function_t *without_cfg = add_function(&env, "without_cfg", true);
    cg_ir_variable_t *var_z = add_local(&env, without_cfg, "z", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, without_cfg != NULL && var_z != NULL);
    /* The second function gets no CFG entry. */
    CG_TEST_ASSERT(runner, env.cfg_count == 1);
    env.cfgs[1] = NULL;
    env.cfg_count = 2;

    cg_pt_flow_solution_t *solution =
        cg_pt_solve_flow(env.module, env_cfg_view(&env), env.cfg_count, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    const cg_pt_node_t *node_z = flow_var_node(solution, var_z);
    const cg_pt_node_t *node_p = flow_var_node(solution, var_p);
    CG_TEST_ASSERT(runner, node_z != NULL && node_p != NULL);
    /* The CFG-less function's variable has no queryable state. */
    CG_TEST_ASSERT(runner, cg_pt_flow_points_to_at(solution, node_z, 0) == NULL);
    const cg_cfg_t *cfg = env.cfgs[0];
    CG_TEST_ASSERT(runner, set_only(cg_pt_flow_points_to_at(solution, node_p, cfg->exit),
                                    flow_object_of(solution, var_a)));

    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* --- Determinism --- */

static bool flow_solutions_match(const cg_pt_flow_solution_t *left,
                                 const cg_pt_flow_solution_t *right) {
    if (left->base.node_count != right->base.node_count ||
        left->base.constraint_count != right->base.constraint_count ||
        left->total_state_blocks != right->total_state_blocks) {
        return false;
    }
    for (size_t idx = 0; idx < left->base.node_count; idx++) {
        const cg_pt_node_t *one = &left->base.nodes[idx];
        const cg_pt_node_t *two = &right->base.nodes[idx];
        if (one->kind != two->kind || one->object_kind != two->object_kind ||
            one->point_to_count != two->point_to_count || one->field_base != two->field_base ||
            one->field_index != two->field_index) {
            return false;
        }
        for (size_t inner = 0; inner < one->point_to_count; inner++) {
            if (one->points_to[inner] != two->points_to[inner]) {
                return false;
            }
        }
    }
    for (size_t block = 0; block < left->total_state_blocks; block++) {
        for (size_t node = 0; node < left->base.node_count; node++) {
            const cg_pt_set_t *one = &left->out_states[(block * left->state_slot_count) + node];
            const cg_pt_set_t *two = &right->out_states[(block * right->state_slot_count) + node];
            if (one->count != two->count) {
                return false;
            }
            for (size_t idx = 0; idx < one->count; idx++) {
                if (one->items[idx] != two->items[idx]) {
                    return false;
                }
            }
        }
    }
    return true;
}

/* Rebuilds the then/else sample module used by the determinism test. */
static bool build_sample_flow_module(cg_ir_module_t **out_module, cg_cfg_t **out_cfg) {
    *out_module = NULL;
    *out_cfg = NULL;
    cg_ir_module_t *module = cg_ir_module_new();
    if (module == NULL) {
        return false;
    }
    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    const cg_ir_type_t *ptr_type = int_type != NULL ? cg_ir_type_pointer(module, int_type) : NULL;
    const cg_ir_type_t *fn_type =
        int_type != NULL ? cg_ir_type_function(module, int_type, NULL, 0) : NULL;
    bool built_ok = int_type != NULL && ptr_type != NULL && fn_type != NULL;

    cg_ir_function_t *func =
        built_ok ? cg_ir_function_new(module, "sample", fn_type, span_on_line(1)) : NULL;
    cg_ir_variable_t *var_c =
        built_ok ? cg_ir_variable_new(module, "c", int_type, span_on_line(2)) : NULL;
    cg_ir_variable_t *var_a =
        built_ok ? cg_ir_variable_new(module, "a", int_type, span_on_line(2)) : NULL;
    cg_ir_variable_t *var_b =
        built_ok ? cg_ir_variable_new(module, "b", int_type, span_on_line(2)) : NULL;
    cg_ir_variable_t *var_p =
        built_ok ? cg_ir_variable_new(module, "p", ptr_type, span_on_line(2)) : NULL;
    built_ok = built_ok && func != NULL && var_c != NULL && var_a != NULL && var_b != NULL &&
               var_p != NULL;
    if (built_ok) {
        built_ok = cg_ir_function_add_local(func, var_c) && cg_ir_function_add_local(func, var_a) &&
                   cg_ir_function_add_local(func, var_b) && cg_ir_function_add_local(func, var_p);
    }

    cg_ir_stmt_t *then_stmt =
        built_ok ? cg_ir_stmt_assign(module, cg_ir_expr_var_ref(module, var_p, span_on_line(4)),
                                     cg_ir_expr_addr_of(
                                         module, cg_ir_expr_var_ref(module, var_a, span_on_line(4)),
                                         span_on_line(4)),
                                     span_on_line(4))
                 : NULL;
    cg_ir_stmt_t *else_stmt =
        built_ok ? cg_ir_stmt_assign(module, cg_ir_expr_var_ref(module, var_p, span_on_line(6)),
                                     cg_ir_expr_addr_of(
                                         module, cg_ir_expr_var_ref(module, var_b, span_on_line(6)),
                                         span_on_line(6)),
                                     span_on_line(6))
                 : NULL;
    built_ok = built_ok && then_stmt != NULL && else_stmt != NULL;
    if (built_ok) {
        cg_ir_stmt_t *then_body[1] = {then_stmt};
        cg_ir_stmt_t *else_body[1] = {else_stmt};
        cg_ir_stmt_t *if_stmt =
            cg_ir_stmt_if(module, cg_ir_expr_var_ref(module, var_c, span_on_line(3)),
                          cg_ir_stmt_block(module, then_body, 1, span_on_line(4)),
                          cg_ir_stmt_block(module, else_body, 1, span_on_line(6)), span_on_line(3));
        built_ok =
            if_stmt != NULL &&
            cg_ir_function_set_body(func, cg_ir_stmt_block(module, &if_stmt, 1, span_on_line(3)));
    }
    if (!built_ok) {
        cg_ir_module_free(module);
        return false;
    }
    cg_cfg_t *cfg = cg_cfg_build(func);
    if (cfg == NULL) {
        cg_ir_module_free(module);
        return false;
    }
    *out_module = module;
    *out_cfg = cfg;
    return true;
}

static int test_flow_determinism(cg_test_runner_t *runner) {
    cg_ir_module_t *module = NULL;
    cg_cfg_t *cfg = NULL;
    CG_TEST_ASSERT(runner, build_sample_flow_module(&module, &cfg));
    const cg_cfg_t *const cfgs[1] = {cfg};
    cg_pt_flow_solution_t *first = cg_pt_solve_flow(module, cfgs, 1, NULL);
    CG_TEST_ASSERT(runner, first != NULL);
    cg_pt_flow_solution_t *second = cg_pt_solve_flow(module, cfgs, 1, NULL);
    CG_TEST_ASSERT(runner, second != NULL);
    bool same = flow_solutions_match(first, second);
    CG_TEST_ASSERT(runner, same);
    CG_TEST_ASSERT(runner,
                   first->base.converged && first->base.node_count > 0 && first->iterations > 0);

    /* A rebuilt equivalent module produces identical states. */
    cg_ir_module_t *rebuilt = NULL;
    cg_cfg_t *rebuilt_cfg = NULL;
    bool rebuilt_ok = build_sample_flow_module(&rebuilt, &rebuilt_cfg);
    const cg_cfg_t *const rebuilt_cfgs[1] = {rebuilt_cfg};
    cg_pt_flow_solution_t *third =
        rebuilt_ok ? cg_pt_solve_flow(rebuilt, rebuilt_cfgs, 1, NULL) : NULL;
    bool rebuilt_match = third != NULL && flow_solutions_match(first, third);
    CG_TEST_ASSERT(runner, rebuilt_match);

    cg_pt_flow_solution_free(third);
    cg_pt_flow_solution_free(second);
    cg_pt_flow_solution_free(first);
    cg_cfg_free(rebuilt_cfg);
    cg_ir_module_free(rebuilt);
    cg_cfg_free(cfg);
    cg_ir_module_free(module);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0};
    CG_TEST_RUN(&runner, test_null_and_invalid_args);
    CG_TEST_RUN(&runner, test_empty_module);
    CG_TEST_RUN(&runner, test_flow_reassignment_paths);
    CG_TEST_RUN(&runner, test_flow_straight_line_kill);
    CG_TEST_RUN(&runner, test_flow_global_store_kill);
    CG_TEST_RUN(&runner, test_flow_loop_merge);
    CG_TEST_RUN(&runner, test_flow_load_before_store);
    CG_TEST_RUN(&runner, test_flow_field_branch_merge);
    CG_TEST_RUN(&runner, test_flow_function_without_cfg);
    CG_TEST_RUN(&runner, test_flow_determinism);

    (void)fprintf(stdout, "unit_pointsto_flow: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}

// NOLINTEND(readability-function-cognitive-complexity)