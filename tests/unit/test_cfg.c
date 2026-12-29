#include "cguard/cfg.h"
#include "cguard/ir.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/*
 * CFG construction tests over hand-built IR functions. Expected block
 * layouts follow the construction rules documented in cguard/cfg.h:
 * blocks[0] is the entry, one unified exit block collects every return and
 * the fall-off-the-end, and unsupported flow becomes explicit opaque blocks.
 *
 * Test bodies are flat, assert-dense sequences by design. Each CG_TEST_ASSERT
 * and CG_TEST_RUN expansion adds control flow that dominates the
 * cognitive-complexity metric without reflecting real branching logic, so the
 * check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

typedef struct cfg_env {
    cg_ir_module_t *module;
    cg_ir_function_t *function;
} cfg_env_t;

static cg_ir_span_t span_on_line(unsigned int line) {
    cg_ir_span_t span;
    memset(&span, 0, sizeof(span));
    span.begin.line = line;
    span.end.line = line;
    span.end.column = 1;
    return span;
}

static bool env_init(cfg_env_t *env) {
    memset(env, 0, sizeof(*env));
    env->module = cg_ir_module_new();
    if (env->module == NULL) {
        return false;
    }
    const cg_ir_type_t *int_type = cg_ir_type_integer(env->module, 32, true);
    const cg_ir_type_t *fn_type =
        int_type != NULL ? cg_ir_type_function(env->module, int_type, NULL, 0) : NULL;
    if (fn_type == NULL) {
        return false;
    }
    env->function = cg_ir_function_new(env->module, "test_fn", fn_type, span_on_line(1));
    return env->function != NULL;
}

static void env_free(cfg_env_t *env) {
    cg_ir_module_free(env->module);
    env->module = NULL;
    env->function = NULL;
}

static const cg_ir_type_t *env_int(cfg_env_t *env) {
    return cg_ir_type_integer(env->module, 32, true);
}

static cg_ir_variable_t *add_local(cfg_env_t *env, const char *name, unsigned int line) {
    cg_ir_variable_t *var = cg_ir_variable_new(env->module, name, env_int(env), span_on_line(line));
    if (var == NULL || !cg_ir_function_add_local(env->function, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_expr_t *const_int(cfg_env_t *env, int64_t value, unsigned int line) {
    return cg_ir_expr_const_int(env->module, value, env_int(env), span_on_line(line));
}

static cg_ir_expr_t *local_ref(cfg_env_t *env, const cg_ir_variable_t *var, unsigned int line) {
    return cg_ir_expr_var_ref(env->module, var, span_on_line(line));
}

static cg_ir_stmt_t *assign_local(cfg_env_t *env, cg_ir_variable_t *target, int64_t value,
                                  unsigned int line) {
    cg_ir_expr_t *value_expr = const_int(env, value, line);
    cg_ir_expr_t *target_expr = value_expr != NULL ? local_ref(env, target, line) : NULL;
    if (target_expr == NULL) {
        return NULL;
    }
    return cg_ir_stmt_assign(env->module, target_expr, value_expr, span_on_line(line));
}

static cg_ir_stmt_t *return_const(cfg_env_t *env, int64_t value, unsigned int line) {
    cg_ir_expr_t *value_expr = const_int(env, value, line);
    if (value_expr == NULL) {
        return NULL;
    }
    return cg_ir_stmt_return(env->module, value_expr, span_on_line(line));
}

static cg_ir_stmt_t *block_of(cfg_env_t *env, cg_ir_stmt_t *const *stmts, size_t count,
                              unsigned int line) {
    return cg_ir_stmt_block(env->module, stmts, count, span_on_line(line));
}

static bool set_body(cfg_env_t *env, cg_ir_stmt_t *body) {
    return cg_ir_function_set_body(env->function, body);
}

static bool has_edge(const cg_cfg_block_t *block, size_t target, cg_cfg_edge_kind_t kind) {
    for (size_t idx = 0; idx < block->edge_count; idx++) {
        if (block->edges[idx].target == target && block->edges[idx].kind == kind) {
            return true;
        }
    }
    return false;
}

static size_t count_edges_to(const cg_cfg_t *cfg, size_t target) {
    size_t count = 0;
    for (size_t blk = 0; blk < cfg->block_count; blk++) {
        const cg_cfg_block_t *block = &cfg->blocks[blk];
        for (size_t idx = 0; idx < block->edge_count; idx++) {
            if (block->edges[idx].target == target) {
                count++;
            }
        }
    }
    return count;
}

static bool block_has_stmt(const cg_cfg_block_t *block, const cg_ir_stmt_t *stmt) {
    for (size_t idx = 0; idx < block->stmt_count; idx++) {
        if (block->stmts[idx] == stmt) {
            return true;
        }
    }
    return false;
}

static int test_null_and_free_null(cg_test_runner_t *runner) {
    CG_TEST_ASSERT(runner, cg_cfg_build(NULL) == NULL);
    cg_cfg_free(NULL);
    return 0;
}

/* A declaration (no body) becomes one block that is both entry and exit. */
static int test_declaration_no_body(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    CG_TEST_ASSERT(runner, cfg->block_count == 1);
    CG_TEST_ASSERT(runner, cfg->entry == 0 && cfg->exit == 0);
    CG_TEST_ASSERT(runner, cfg->blocks[0].is_entry && cfg->blocks[0].is_exit);
    CG_TEST_ASSERT(runner, cfg->blocks[0].stmt_count == 0 && cfg->blocks[0].edge_count == 0);
    CG_TEST_ASSERT(runner, cfg->unresolved_jump_count == 0);

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/* An empty body still produces entry -> exit. */
static int test_empty_body(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_stmt_t *empty[1] = {NULL};
    CG_TEST_ASSERT(runner, set_body(&env, block_of(&env, empty, 0, 2)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    CG_TEST_ASSERT(runner, cfg->block_count == 2);
    CG_TEST_ASSERT(runner, cfg->blocks[0].is_entry && cfg->blocks[1].is_exit);
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], cfg->exit, CG_CFG_EDGE_UNCOND));

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/* `return 1;` — one entry block with the return, one unified exit. */
static int test_simple_return(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_stmt_t *ret = return_const(&env, 1, 3);
    cg_ir_stmt_t *body[1] = {ret};
    CG_TEST_ASSERT(runner, ret != NULL && set_body(&env, block_of(&env, body, 1, 3)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    CG_TEST_ASSERT(runner, cfg->block_count == 2);
    CG_TEST_ASSERT(runner, cfg->entry == 0 && cfg->exit == 1);
    CG_TEST_ASSERT(runner, cfg->blocks[0].stmt_count == 1);
    CG_TEST_ASSERT(runner, block_has_stmt(&cfg->blocks[0], ret));
    CG_TEST_ASSERT(runner, cfg->blocks[0].edge_count == 1);
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 1, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, cfg->blocks[1].is_exit && cfg->blocks[1].stmt_count == 0);

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/* Fall-off-the-end flows into the exit; block spans cover first..last stmt. */
static int test_fallthrough_to_exit(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *var = add_local(&env, "x", 2);
    cg_ir_stmt_t *first = assign_local(&env, var, 1, 5);
    cg_ir_stmt_t *second = assign_local(&env, var, 2, 9);
    cg_ir_stmt_t *body[2] = {first, second};
    CG_TEST_ASSERT(runner, var != NULL && first != NULL && second != NULL &&
                               set_body(&env, block_of(&env, body, 2, 5)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    CG_TEST_ASSERT(runner, cfg->block_count == 2);
    CG_TEST_ASSERT(runner, cfg->blocks[0].stmt_count == 2);
    CG_TEST_ASSERT(runner, cfg->blocks[0].span.begin.line == 5);
    CG_TEST_ASSERT(runner, cfg->blocks[0].span.end.line == 9);
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], cfg->exit, CG_CFG_EDGE_UNCOND));

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/* `if (c) { a = 1; } else { a = 2; }` — cond, then, else, join, exit. */
static int test_if_else_join(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *var = add_local(&env, "a", 2);
    cg_ir_variable_t *cond_var = add_local(&env, "c", 2);
    cg_ir_stmt_t *then_stmt = assign_local(&env, var, 1, 4);
    cg_ir_stmt_t *else_stmt = assign_local(&env, var, 2, 6);
    cg_ir_stmt_t *then_body[1] = {then_stmt};
    cg_ir_stmt_t *else_body[1] = {else_stmt};
    CG_TEST_ASSERT(runner,
                   var != NULL && cond_var != NULL && then_stmt != NULL && else_stmt != NULL);
    cg_ir_stmt_t *then_block = block_of(&env, then_body, 1, 4);
    cg_ir_stmt_t *else_block = block_of(&env, else_body, 1, 6);
    cg_ir_expr_t *cond = local_ref(&env, cond_var, 3);
    cg_ir_stmt_t *if_stmt =
        cond != NULL && then_block != NULL && else_block != NULL
            ? cg_ir_stmt_if(env.module, cond, then_block, else_block, span_on_line(3))
            : NULL;
    cg_ir_stmt_t *body[1] = {if_stmt};
    CG_TEST_ASSERT(runner, if_stmt != NULL && set_body(&env, block_of(&env, body, 1, 3)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    CG_TEST_ASSERT(runner, cfg->block_count == 5);
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 1, CG_CFG_EDGE_TRUE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 2, CG_CFG_EDGE_FALSE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[1], 3, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[2], 3, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[3], cfg->exit, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, count_edges_to(cfg, 3) == 2);
    CG_TEST_ASSERT(runner, count_edges_to(cfg, cfg->exit) == 1);

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/* `if (c) { a = 1; } x = 1;` — the false edge skips the then block. */
static int test_if_without_else(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *var = add_local(&env, "a", 2);
    cg_ir_variable_t *cond_var = add_local(&env, "c", 2);
    cg_ir_stmt_t *then_stmt = assign_local(&env, var, 1, 4);
    cg_ir_stmt_t *tail_stmt = assign_local(&env, var, 2, 7);
    cg_ir_stmt_t *then_body[1] = {then_stmt};
    CG_TEST_ASSERT(runner,
                   var != NULL && cond_var != NULL && then_stmt != NULL && tail_stmt != NULL);
    cg_ir_stmt_t *then_block = block_of(&env, then_body, 1, 4);
    cg_ir_expr_t *cond = local_ref(&env, cond_var, 3);
    cg_ir_stmt_t *if_stmt = cond != NULL && then_block != NULL
                                ? cg_ir_stmt_if(env.module, cond, then_block, NULL, span_on_line(3))
                                : NULL;
    cg_ir_stmt_t *body[2] = {if_stmt, tail_stmt};
    CG_TEST_ASSERT(runner, if_stmt != NULL && set_body(&env, block_of(&env, body, 2, 3)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    CG_TEST_ASSERT(runner, cfg->block_count == 4);
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 1, CG_CFG_EDGE_TRUE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 2, CG_CFG_EDGE_FALSE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[1], 2, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[2], cfg->exit, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, count_edges_to(cfg, 2) == 2);

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/* `if (c) { return 1; } x = 1;` — both the early return and the fall-through
 * path reach the unified exit. */
static int test_early_return_paths(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *var = add_local(&env, "a", 2);
    cg_ir_variable_t *cond_var = add_local(&env, "c", 2);
    cg_ir_stmt_t *ret = return_const(&env, 1, 4);
    cg_ir_stmt_t *tail_stmt = assign_local(&env, var, 2, 7);
    cg_ir_stmt_t *then_body[1] = {ret};
    CG_TEST_ASSERT(runner, var != NULL && cond_var != NULL && ret != NULL && tail_stmt != NULL);
    cg_ir_stmt_t *then_block = block_of(&env, then_body, 1, 4);
    cg_ir_expr_t *cond = local_ref(&env, cond_var, 3);
    cg_ir_stmt_t *if_stmt = cond != NULL && then_block != NULL
                                ? cg_ir_stmt_if(env.module, cond, then_block, NULL, span_on_line(3))
                                : NULL;
    cg_ir_stmt_t *body[2] = {if_stmt, tail_stmt};
    CG_TEST_ASSERT(runner, if_stmt != NULL && set_body(&env, block_of(&env, body, 2, 3)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    CG_TEST_ASSERT(runner, cfg->block_count == 4);
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 1, CG_CFG_EDGE_TRUE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 2, CG_CFG_EDGE_FALSE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[1], cfg->exit, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[2], cfg->exit, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, count_edges_to(cfg, cfg->exit) == 2);

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/*
 * `if (c) { return 1; } else { return 2; } x = 1;` — the join block stays
 * empty and edge-less, and the unreachable tail lands in its own block with
 * no incoming edges instead of being dropped.
 */
static int test_both_branches_return(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *var = add_local(&env, "a", 2);
    cg_ir_variable_t *cond_var = add_local(&env, "c", 2);
    cg_ir_stmt_t *then_ret = return_const(&env, 1, 4);
    cg_ir_stmt_t *else_ret = return_const(&env, 2, 5);
    cg_ir_stmt_t *tail_stmt = assign_local(&env, var, 3, 8);
    cg_ir_stmt_t *then_body[1] = {then_ret};
    cg_ir_stmt_t *else_body[1] = {else_ret};
    CG_TEST_ASSERT(runner, var != NULL && cond_var != NULL && then_ret != NULL &&
                               else_ret != NULL && tail_stmt != NULL);
    cg_ir_stmt_t *then_block = block_of(&env, then_body, 1, 4);
    cg_ir_stmt_t *else_block = block_of(&env, else_body, 1, 5);
    cg_ir_expr_t *cond = local_ref(&env, cond_var, 3);
    cg_ir_stmt_t *if_stmt =
        cond != NULL && then_block != NULL && else_block != NULL
            ? cg_ir_stmt_if(env.module, cond, then_block, else_block, span_on_line(3))
            : NULL;
    cg_ir_stmt_t *body[2] = {if_stmt, tail_stmt};
    CG_TEST_ASSERT(runner, if_stmt != NULL && set_body(&env, block_of(&env, body, 2, 3)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    CG_TEST_ASSERT(runner, cfg->block_count == 6);
    /* 0 cond, 1 then, 2 else, 3 join (unreachable), 4 exit, 5 tail. */
    CG_TEST_ASSERT(runner, cfg->blocks[3].stmt_count == 0 && cfg->blocks[3].edge_count == 0);
    CG_TEST_ASSERT(runner, count_edges_to(cfg, 3) == 0);
    /* Both returns and the unreachable tail (kept visible) reach the exit. */
    CG_TEST_ASSERT(runner, count_edges_to(cfg, cfg->exit) == 3);
    CG_TEST_ASSERT(runner, count_edges_to(cfg, 5) == 0);
    CG_TEST_ASSERT(runner, block_has_stmt(&cfg->blocks[5], tail_stmt));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[5], cfg->exit, CG_CFG_EDGE_UNCOND));

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/* `while (c) { x = 1; } y = 1;` — header, body with back edge, after, exit. */
static int test_while_loop(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *x_var = add_local(&env, "x", 2);
    cg_ir_variable_t *y_var = add_local(&env, "y", 2);
    cg_ir_variable_t *cond_var = add_local(&env, "c", 2);
    cg_ir_stmt_t *body_assign = assign_local(&env, x_var, 1, 5);
    cg_ir_stmt_t *tail_assign = assign_local(&env, y_var, 2, 8);
    cg_ir_stmt_t *loop_body[1] = {body_assign};
    CG_TEST_ASSERT(runner, x_var != NULL && y_var != NULL && cond_var != NULL &&
                               body_assign != NULL && tail_assign != NULL);
    cg_ir_stmt_t *body_block = block_of(&env, loop_body, 1, 5);
    cg_ir_expr_t *cond = local_ref(&env, cond_var, 4);
    cg_ir_stmt_t *while_stmt = cond != NULL && body_block != NULL
                                   ? cg_ir_stmt_while(env.module, cond, body_block, span_on_line(4))
                                   : NULL;
    cg_ir_stmt_t *body[2] = {while_stmt, tail_assign};
    CG_TEST_ASSERT(runner, while_stmt != NULL && set_body(&env, block_of(&env, body, 2, 4)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    /* 0 entry, 1 header, 2 body, 3 after, 4 exit. */
    CG_TEST_ASSERT(runner, cfg->block_count == 5);
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 1, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[1], 2, CG_CFG_EDGE_TRUE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[1], 3, CG_CFG_EDGE_FALSE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[2], 1, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[3], cfg->exit, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, count_edges_to(cfg, 1) == 2);

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/* `while (c) { if (d) { break; } else { continue; } }` — break leaves the
 * loop, continue re-enters the header, and the join block stays unreachable. */
static int test_while_break_continue(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *cond_var = add_local(&env, "c", 2);
    cg_ir_variable_t *inner_var = add_local(&env, "d", 2);
    cg_ir_stmt_t *break_stmt = cg_ir_stmt_break(env.module, span_on_line(5));
    cg_ir_stmt_t *continue_stmt = cg_ir_stmt_continue(env.module, span_on_line(6));
    cg_ir_stmt_t *then_body[1] = {break_stmt};
    cg_ir_stmt_t *else_body[1] = {continue_stmt};
    CG_TEST_ASSERT(runner, cond_var != NULL && inner_var != NULL && break_stmt != NULL &&
                               continue_stmt != NULL);
    cg_ir_stmt_t *then_block = block_of(&env, then_body, 1, 5);
    cg_ir_stmt_t *else_block = block_of(&env, else_body, 1, 6);
    cg_ir_expr_t *inner_cond = local_ref(&env, inner_var, 4);
    cg_ir_stmt_t *if_stmt =
        inner_cond != NULL && then_block != NULL && else_block != NULL
            ? cg_ir_stmt_if(env.module, inner_cond, then_block, else_block, span_on_line(4))
            : NULL;
    cg_ir_stmt_t *loop_body[1] = {if_stmt};
    cg_ir_expr_t *cond = local_ref(&env, cond_var, 3);
    cg_ir_stmt_t *while_stmt =
        cond != NULL && loop_body[0] != NULL
            ? cg_ir_stmt_while(env.module, cond, loop_body[0], span_on_line(3))
            : NULL;
    cg_ir_stmt_t *body[1] = {while_stmt};
    CG_TEST_ASSERT(runner, if_stmt != NULL && while_stmt != NULL &&
                               set_body(&env, block_of(&env, body, 1, 3)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    /* 0 entry, 1 header, 2 body, 3 after, 4 then, 5 else, 6 join, 7 exit. */
    CG_TEST_ASSERT(runner, cfg->block_count == 8);
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[1], 2, CG_CFG_EDGE_TRUE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[1], 3, CG_CFG_EDGE_FALSE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[4], 3, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[5], 1, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, count_edges_to(cfg, 6) == 0);
    /* Entry plus the continue edge target the header. */
    CG_TEST_ASSERT(runner, count_edges_to(cfg, 1) == 2);

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/* `for (i = 0; i < n; i = i + 1) { x = 1; } y = 1;` — init runs in the
 * pre-header, the step sits between body and header, continue hits the step. */
static int test_for_loop(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *i_var = add_local(&env, "i", 2);
    cg_ir_variable_t *n_var = add_local(&env, "n", 2);
    cg_ir_variable_t *x_var = add_local(&env, "x", 2);
    cg_ir_variable_t *y_var = add_local(&env, "y", 2);
    cg_ir_stmt_t *init = assign_local(&env, i_var, 0, 4);
    cg_ir_stmt_t *step = assign_local(&env, i_var, 1, 4);
    cg_ir_stmt_t *body_assign = assign_local(&env, x_var, 1, 5);
    cg_ir_stmt_t *tail_assign = assign_local(&env, y_var, 2, 8);
    cg_ir_stmt_t *loop_body[1] = {body_assign};
    CG_TEST_ASSERT(runner, i_var != NULL && n_var != NULL && x_var != NULL && y_var != NULL &&
                               init != NULL && step != NULL && body_assign != NULL &&
                               tail_assign != NULL);
    cg_ir_expr_t *i_ref = local_ref(&env, i_var, 4);
    cg_ir_expr_t *n_ref = local_ref(&env, n_var, 4);
    cg_ir_expr_t *cond =
        i_ref != NULL && n_ref != NULL
            ? cg_ir_expr_binary(env.module, CG_IR_BINOP_LT, i_ref, n_ref, span_on_line(4))
            : NULL;
    cg_ir_stmt_t *body_block = block_of(&env, loop_body, 1, 5);
    cg_ir_stmt_t *for_stmt =
        cond != NULL && init != NULL && step != NULL && body_block != NULL
            ? cg_ir_stmt_for(env.module, init, cond, step, body_block, span_on_line(4))
            : NULL;
    cg_ir_stmt_t *body[2] = {for_stmt, tail_assign};
    CG_TEST_ASSERT(runner, for_stmt != NULL && set_body(&env, block_of(&env, body, 2, 4)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    /* 0 entry+init, 1 header, 2 body, 3 step, 4 after, 5 exit. */
    CG_TEST_ASSERT(runner, cfg->block_count == 6);
    CG_TEST_ASSERT(runner, block_has_stmt(&cfg->blocks[0], init));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 1, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[1], 2, CG_CFG_EDGE_TRUE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[1], 4, CG_CFG_EDGE_FALSE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[2], 3, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[3], 1, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[4], cfg->exit, CG_CFG_EDGE_UNCOND));

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/*
 * `for (;;) { if (c) continue; else break; }` — without a step, continue
 * re-enters the header directly.
 */
static int test_for_without_step(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *cond_var = add_local(&env, "c", 2);
    cg_ir_stmt_t *continue_stmt = cg_ir_stmt_continue(env.module, span_on_line(5));
    cg_ir_stmt_t *break_stmt = cg_ir_stmt_break(env.module, span_on_line(6));
    cg_ir_stmt_t *then_body[1] = {continue_stmt};
    cg_ir_stmt_t *else_body[1] = {break_stmt};
    CG_TEST_ASSERT(runner, cond_var != NULL && continue_stmt != NULL && break_stmt != NULL);
    cg_ir_stmt_t *then_block = block_of(&env, then_body, 1, 5);
    cg_ir_stmt_t *else_block = block_of(&env, else_body, 1, 6);
    cg_ir_expr_t *cond = local_ref(&env, cond_var, 4);
    cg_ir_stmt_t *if_stmt =
        cond != NULL && then_block != NULL && else_block != NULL
            ? cg_ir_stmt_if(env.module, cond, then_block, else_block, span_on_line(4))
            : NULL;
    cg_ir_stmt_t *loop_body[1] = {if_stmt};
    cg_ir_stmt_t *for_stmt = loop_body[0] != NULL ? cg_ir_stmt_for(env.module, NULL, NULL, NULL,
                                                                   loop_body[0], span_on_line(4))
                                                  : NULL;
    cg_ir_stmt_t *body[1] = {for_stmt};
    CG_TEST_ASSERT(runner, if_stmt != NULL && for_stmt != NULL &&
                               set_body(&env, block_of(&env, body, 1, 4)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    /* 0 entry, 1 header, 2 body, 3 after, 4 then, 5 else, 6 join, 7 exit. */
    CG_TEST_ASSERT(runner, cfg->block_count == 8);
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[4], 1, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[5], 3, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, count_edges_to(cfg, 6) == 0);

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/*
 * `while (a) { while (b) { break; } x = 1; }` — break binds to the inner
 * loop; the statement after the inner loop still runs and feeds the outer
 * back edge.
 */
static int test_nested_loops_break_inner(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *a_var = add_local(&env, "a", 2);
    cg_ir_variable_t *b_var = add_local(&env, "b", 2);
    cg_ir_variable_t *x_var = add_local(&env, "x", 2);
    cg_ir_stmt_t *break_stmt = cg_ir_stmt_break(env.module, span_on_line(6));
    cg_ir_stmt_t *inner_body[1] = {break_stmt};
    cg_ir_stmt_t *x_assign = assign_local(&env, x_var, 1, 7);
    CG_TEST_ASSERT(runner, a_var != NULL && b_var != NULL && x_var != NULL && break_stmt != NULL &&
                               x_assign != NULL);
    cg_ir_stmt_t *inner_body_block = block_of(&env, inner_body, 1, 6);
    cg_ir_expr_t *b_cond = local_ref(&env, b_var, 5);
    cg_ir_stmt_t *inner_while =
        b_cond != NULL && inner_body_block != NULL
            ? cg_ir_stmt_while(env.module, b_cond, inner_body_block, span_on_line(5))
            : NULL;
    cg_ir_stmt_t *outer_body[2] = {inner_while, x_assign};
    cg_ir_expr_t *a_cond = local_ref(&env, a_var, 4);
    cg_ir_stmt_t *outer_while =
        a_cond != NULL ? cg_ir_stmt_while(env.module, a_cond, block_of(&env, outer_body, 2, 5),
                                          span_on_line(4))
                       : NULL;
    cg_ir_stmt_t *body[1] = {outer_while};
    CG_TEST_ASSERT(runner, inner_while != NULL && outer_while != NULL &&
                               set_body(&env, block_of(&env, body, 1, 4)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    /* 0 entry, 1 outer header, 2 outer body, 3 outer after, 4 inner header,
     * 5 inner body, 6 inner after (holds x = 1), 7 exit. */
    CG_TEST_ASSERT(runner, cfg->block_count == 8);
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[1], 2, CG_CFG_EDGE_TRUE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[1], 3, CG_CFG_EDGE_FALSE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[4], 5, CG_CFG_EDGE_TRUE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[4], 6, CG_CFG_EDGE_FALSE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[5], 6, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, block_has_stmt(&cfg->blocks[6], x_assign));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[6], 1, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[3], cfg->exit, CG_CFG_EDGE_UNCOND));

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/*
 * `while (c) { switch (x) { case 1: break; } y = 1; }` — the break inside
 * the switch leaves the switch, not the loop, so the statement after the
 * switch still runs and feeds the loop back edge.
 */
static int test_switch_break_inside_loop(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *c_var = add_local(&env, "c", 2);
    cg_ir_variable_t *x_var = add_local(&env, "x", 2);
    cg_ir_variable_t *y_var = add_local(&env, "y", 2);
    cg_ir_stmt_t *case_break = cg_ir_stmt_break(env.module, span_on_line(6));
    cg_ir_stmt_t *case_body[1] = {case_break};
    cg_ir_stmt_t *y_assign = assign_local(&env, y_var, 1, 8);
    CG_TEST_ASSERT(runner, c_var != NULL && x_var != NULL && y_var != NULL && case_break != NULL &&
                               y_assign != NULL);
    cg_ir_stmt_t *case_block = block_of(&env, case_body, 1, 6);

    cg_ir_expr_t *value_one = const_int(&env, 1, 5);
    cg_ir_expr_t *const values_one[1] = {value_one};
    cg_ir_case_t cases[1] = {{values_one, 1, case_block}};
    cg_ir_expr_t *switch_cond = local_ref(&env, x_var, 4);
    cg_ir_stmt_t *switch_stmt =
        switch_cond != NULL ? cg_ir_stmt_switch(env.module, switch_cond, cases, 1, span_on_line(4))
                            : NULL;
    cg_ir_stmt_t *loop_body[2] = {switch_stmt, y_assign};
    cg_ir_expr_t *loop_cond = local_ref(&env, c_var, 3);
    cg_ir_stmt_t *while_stmt =
        loop_cond != NULL && loop_body[0] != NULL
            ? cg_ir_stmt_while(env.module, loop_cond, block_of(&env, loop_body, 2, 4),
                               span_on_line(3))
            : NULL;
    cg_ir_stmt_t *body[1] = {while_stmt};
    CG_TEST_ASSERT(runner, value_one != NULL && case_block != NULL && switch_stmt != NULL &&
                               while_stmt != NULL && set_body(&env, block_of(&env, body, 1, 3)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    /* 0 entry, 1 header, 2 body, 3 outer after, 4 case1, 5 switch after,
     * 6 exit. */
    CG_TEST_ASSERT(runner, cfg->block_count == 7);
    CG_TEST_ASSERT(runner, cfg->unresolved_jump_count == 0);
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[2], 4, CG_CFG_EDGE_CASE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[4], 5, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, block_has_stmt(&cfg->blocks[5], y_assign));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[5], 1, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, count_edges_to(cfg, 3) == 1);

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/*
 * `while (c) { switch (x) { case 1: continue; } }` — continue skips the
 * switch frame and re-enters the loop header.
 */
static int test_switch_continue_inside_loop(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *c_var = add_local(&env, "c", 2);
    cg_ir_variable_t *x_var = add_local(&env, "x", 2);
    cg_ir_stmt_t *case_continue = cg_ir_stmt_continue(env.module, span_on_line(6));
    cg_ir_stmt_t *case_body[1] = {case_continue};
    CG_TEST_ASSERT(runner, c_var != NULL && x_var != NULL && case_continue != NULL);
    cg_ir_stmt_t *case_block = block_of(&env, case_body, 1, 6);

    cg_ir_expr_t *value_one = const_int(&env, 1, 5);
    cg_ir_expr_t *const values_one[1] = {value_one};
    cg_ir_case_t cases[1] = {{values_one, 1, case_block}};
    cg_ir_expr_t *switch_cond = local_ref(&env, x_var, 4);
    cg_ir_stmt_t *switch_stmt =
        switch_cond != NULL ? cg_ir_stmt_switch(env.module, switch_cond, cases, 1, span_on_line(4))
                            : NULL;
    cg_ir_stmt_t *loop_body[1] = {switch_stmt};
    cg_ir_expr_t *loop_cond = local_ref(&env, c_var, 3);
    cg_ir_stmt_t *while_stmt =
        loop_cond != NULL && loop_body[0] != NULL
            ? cg_ir_stmt_while(env.module, loop_cond, loop_body[0], span_on_line(3))
            : NULL;
    cg_ir_stmt_t *body[1] = {while_stmt};
    CG_TEST_ASSERT(runner, value_one != NULL && case_block != NULL && switch_stmt != NULL &&
                               while_stmt != NULL && set_body(&env, block_of(&env, body, 1, 3)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    /* 0 entry, 1 header, 2 body, 3 outer after, 4 case1, 5 switch after,
     * 6 exit. */
    CG_TEST_ASSERT(runner, cfg->block_count == 7);
    CG_TEST_ASSERT(runner, cfg->unresolved_jump_count == 0);
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[4], 1, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[5], 1, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, count_edges_to(cfg, 1) == 3);

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/*
 * switch with case, empty fall-through case, merged-value break, default
 * fall-through-off, and post-switch code.
 */
static int test_switch_cases_fallthrough(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *x_var = add_local(&env, "x", 2);
    cg_ir_variable_t *a_var = add_local(&env, "a", 2);
    cg_ir_variable_t *y_var = add_local(&env, "y", 2);
    cg_ir_stmt_t *case0_break = cg_ir_stmt_break(env.module, span_on_line(6));
    cg_ir_stmt_t *case0_assign = assign_local(&env, a_var, 1, 5);
    cg_ir_stmt_t *case2_break = cg_ir_stmt_break(env.module, span_on_line(9));
    cg_ir_stmt_t *case2_assign = assign_local(&env, a_var, 2, 8);
    cg_ir_stmt_t *default_assign = assign_local(&env, a_var, 3, 11);
    cg_ir_stmt_t *tail_assign = assign_local(&env, y_var, 1, 14);
    cg_ir_stmt_t *case0_body[2] = {case0_assign, case0_break};
    cg_ir_stmt_t *case2_body[2] = {case2_assign, case2_break};
    cg_ir_stmt_t *default_body[1] = {default_assign};
    CG_TEST_ASSERT(runner, x_var != NULL && a_var != NULL && y_var != NULL && case0_break != NULL &&
                               case0_assign != NULL && case2_break != NULL &&
                               case2_assign != NULL && default_assign != NULL &&
                               tail_assign != NULL);
    cg_ir_stmt_t *case0_block = block_of(&env, case0_body, 2, 5);
    cg_ir_stmt_t *case2_block = block_of(&env, case2_body, 2, 8);
    cg_ir_stmt_t *default_block = block_of(&env, default_body, 1, 11);
    /* The IR case builder rejects NULL case statements, so the empty
     * fall-through case uses an empty block. */
    cg_ir_stmt_t *empty_case[1] = {NULL};
    cg_ir_stmt_t *empty_block = block_of(&env, empty_case, 0, 7);

    cg_ir_expr_t *value_one = const_int(&env, 1, 4);
    cg_ir_expr_t *value_two = const_int(&env, 2, 7);
    cg_ir_expr_t *value_three = const_int(&env, 3, 8);
    cg_ir_expr_t *const values_one[1] = {value_one};
    cg_ir_expr_t *const values_two[1] = {value_two};
    cg_ir_expr_t *const values_three[1] = {value_three};
    cg_ir_case_t cases[4] = {
        {values_one, 1, case0_block},
        {values_two, 1, empty_block},
        {values_three, 1, case2_block},
        {NULL, 0, default_block},
    };
    cg_ir_expr_t *cond = local_ref(&env, x_var, 3);
    cg_ir_stmt_t *switch_stmt =
        cond != NULL ? cg_ir_stmt_switch(env.module, cond, cases, 4, span_on_line(3)) : NULL;
    cg_ir_stmt_t *body[2] = {switch_stmt, tail_assign};
    CG_TEST_ASSERT(runner, value_one != NULL && value_two != NULL && value_three != NULL &&
                               empty_block != NULL && switch_stmt != NULL &&
                               set_body(&env, block_of(&env, body, 2, 3)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    /* 0 cond, 1 case1, 2 case2 (empty), 3 case3, 4 default, 5 after, 6 exit. */
    CG_TEST_ASSERT(runner, cfg->block_count == 7);
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 1, CG_CFG_EDGE_CASE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 2, CG_CFG_EDGE_CASE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 3, CG_CFG_EDGE_CASE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 4, CG_CFG_EDGE_DEFAULT));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[1], 5, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[2], 3, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[3], 5, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[4], 5, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[5], cfg->exit, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, count_edges_to(cfg, 5) == 3);

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/* A switch without a default also gets the no-match edge to the block after
 * the switch, and the last case can fall through out of the switch. */
static int test_switch_no_default(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *x_var = add_local(&env, "x", 2);
    cg_ir_variable_t *a_var = add_local(&env, "a", 2);
    cg_ir_stmt_t *case0_break = cg_ir_stmt_break(env.module, span_on_line(6));
    cg_ir_stmt_t *case1_assign = assign_local(&env, a_var, 1, 8);
    cg_ir_stmt_t *case0_body[1] = {case0_break};
    cg_ir_stmt_t *case1_body[1] = {case1_assign};
    CG_TEST_ASSERT(runner,
                   x_var != NULL && a_var != NULL && case0_break != NULL && case1_assign != NULL);
    cg_ir_stmt_t *case0_block = block_of(&env, case0_body, 1, 6);
    cg_ir_stmt_t *case1_block = block_of(&env, case1_body, 1, 8);

    cg_ir_expr_t *value_one = const_int(&env, 1, 4);
    cg_ir_expr_t *value_two = const_int(&env, 2, 7);
    cg_ir_expr_t *const values_one[1] = {value_one};
    cg_ir_expr_t *const values_two[1] = {value_two};
    cg_ir_case_t cases[2] = {
        {values_one, 1, case0_block},
        {values_two, 1, case1_block},
    };
    cg_ir_expr_t *cond = local_ref(&env, x_var, 3);
    cg_ir_stmt_t *switch_stmt =
        cond != NULL ? cg_ir_stmt_switch(env.module, cond, cases, 2, span_on_line(3)) : NULL;
    cg_ir_stmt_t *body[1] = {switch_stmt};
    CG_TEST_ASSERT(runner, value_one != NULL && value_two != NULL && switch_stmt != NULL &&
                               set_body(&env, block_of(&env, body, 1, 3)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    /* 0 cond, 1 case1, 2 case2, 3 after, 4 exit. */
    CG_TEST_ASSERT(runner, cfg->block_count == 5);
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 1, CG_CFG_EDGE_CASE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 2, CG_CFG_EDGE_CASE));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 3, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[1], 3, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[2], 3, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, count_edges_to(cfg, 3) == 3);

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/* `goto end; start: x = 1; goto start; end: y = 1;` — forward and backward
 * jumps both resolve to UNCOND edges. */
static int test_goto_forward_backward(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *x_var = add_local(&env, "x", 2);
    cg_ir_variable_t *y_var = add_local(&env, "y", 2);
    cg_ir_stmt_t *goto_end = cg_ir_stmt_goto(env.module, "end", span_on_line(3));
    cg_ir_stmt_t *label_start = cg_ir_stmt_label(env.module, "start", span_on_line(4));
    cg_ir_stmt_t *x_assign = assign_local(&env, x_var, 1, 5);
    cg_ir_stmt_t *goto_start = cg_ir_stmt_goto(env.module, "start", span_on_line(6));
    cg_ir_stmt_t *label_end = cg_ir_stmt_label(env.module, "end", span_on_line(7));
    cg_ir_stmt_t *y_assign = assign_local(&env, y_var, 1, 8);
    cg_ir_stmt_t *body[6] = {goto_end, label_start, x_assign, goto_start, label_end, y_assign};
    CG_TEST_ASSERT(runner, x_var != NULL && y_var != NULL && goto_end != NULL &&
                               label_start != NULL && x_assign != NULL && goto_start != NULL &&
                               label_end != NULL && y_assign != NULL &&
                               set_body(&env, block_of(&env, body, 6, 3)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    /* 0 goto-end, 1 start label + x, 2 end label + y, 3 exit. */
    CG_TEST_ASSERT(runner, cfg->block_count == 4);
    CG_TEST_ASSERT(runner, cfg->unresolved_jump_count == 0);
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 2, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[1], 1, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[2], cfg->exit, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, count_edges_to(cfg, 2) == 1);

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/* A goto to an undefined label becomes an opaque edge-less block and is
 * counted; the code after it stays visible as an unreachable block. */
static int test_unresolved_goto(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *x_var = add_local(&env, "x", 2);
    cg_ir_stmt_t *goto_nowhere = cg_ir_stmt_goto(env.module, "nowhere", span_on_line(3));
    cg_ir_stmt_t *x_assign = assign_local(&env, x_var, 1, 4);
    cg_ir_stmt_t *body[2] = {goto_nowhere, x_assign};
    CG_TEST_ASSERT(runner, x_var != NULL && goto_nowhere != NULL && x_assign != NULL &&
                               set_body(&env, block_of(&env, body, 2, 3)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    CG_TEST_ASSERT(runner, cfg->block_count == 3);
    CG_TEST_ASSERT(runner, cfg->unresolved_jump_count == 1);
    CG_TEST_ASSERT(runner, cfg->blocks[0].is_opaque && cfg->blocks[0].edge_count == 0);
    CG_TEST_ASSERT(runner, count_edges_to(cfg, 1) == 0);
    CG_TEST_ASSERT(runner, block_has_stmt(&cfg->blocks[1], x_assign));

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/* An UNKNOWN statement (unsupported syntax such as do-while) becomes an
 * opaque block that keeps its fall-through edge so the path survives. */
static int test_unknown_stmt_opaque(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *x_var = add_local(&env, "x", 2);
    cg_ir_stmt_t *unknown = cg_ir_stmt_unknown(env.module, span_on_line(3));
    cg_ir_stmt_t *x_assign = assign_local(&env, x_var, 1, 4);
    cg_ir_stmt_t *body[2] = {unknown, x_assign};
    CG_TEST_ASSERT(runner, x_var != NULL && unknown != NULL && x_assign != NULL &&
                               set_body(&env, block_of(&env, body, 2, 3)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    CG_TEST_ASSERT(runner, cfg->block_count == 3);
    CG_TEST_ASSERT(runner, cfg->unresolved_jump_count == 0);
    CG_TEST_ASSERT(runner, cfg->blocks[0].is_opaque);
    CG_TEST_ASSERT(runner, !cfg->blocks[1].is_opaque);
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], 1, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, count_edges_to(cfg, 1) == 1);
    CG_TEST_ASSERT(runner, block_has_stmt(&cfg->blocks[1], x_assign));

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/* Code after a return in the same block is unreachable but kept: it lands
 * in a block with no incoming edges. */
static int test_unreachable_after_return(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *x_var = add_local(&env, "x", 2);
    cg_ir_stmt_t *ret = return_const(&env, 1, 3);
    cg_ir_stmt_t *x_assign = assign_local(&env, x_var, 2, 4);
    cg_ir_stmt_t *body[2] = {ret, x_assign};
    CG_TEST_ASSERT(runner, x_var != NULL && ret != NULL && x_assign != NULL &&
                               set_body(&env, block_of(&env, body, 2, 3)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    CG_TEST_ASSERT(runner, cfg->block_count == 3);
    /* 0 return, 1 exit, 2 unreachable tail. */
    CG_TEST_ASSERT(runner, cfg->exit == 1);
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[0], cfg->exit, CG_CFG_EDGE_UNCOND));
    CG_TEST_ASSERT(runner, count_edges_to(cfg, 2) == 0);
    CG_TEST_ASSERT(runner, block_has_stmt(&cfg->blocks[2], x_assign));
    CG_TEST_ASSERT(runner, has_edge(&cfg->blocks[2], cfg->exit, CG_CFG_EDGE_UNCOND));

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

/* break outside any loop (only reachable via hand-built IR) is explicit:
 * opaque block, counted, no outgoing edge. */
static int test_break_outside_loop(cg_test_runner_t *runner) {
    cfg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_variable_t *x_var = add_local(&env, "x", 2);
    cg_ir_stmt_t *x_assign = assign_local(&env, x_var, 1, 3);
    cg_ir_stmt_t *break_stmt = cg_ir_stmt_break(env.module, span_on_line(4));
    cg_ir_stmt_t *body[2] = {x_assign, break_stmt};
    CG_TEST_ASSERT(runner, x_var != NULL && x_assign != NULL && break_stmt != NULL &&
                               set_body(&env, block_of(&env, body, 2, 3)));

    cg_cfg_t *cfg = cg_cfg_build(env.function);
    CG_TEST_ASSERT(runner, cfg != NULL);
    CG_TEST_ASSERT(runner, cfg->block_count == 2);
    CG_TEST_ASSERT(runner, cfg->unresolved_jump_count == 1);
    CG_TEST_ASSERT(runner, cfg->blocks[0].is_opaque && cfg->blocks[0].edge_count == 0);
    CG_TEST_ASSERT(runner, cfg->blocks[1].is_exit);
    CG_TEST_ASSERT(runner, count_edges_to(cfg, cfg->exit) == 0);

    cg_cfg_free(cfg);
    env_free(&env);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0};
    CG_TEST_RUN(&runner, test_null_and_free_null);
    CG_TEST_RUN(&runner, test_declaration_no_body);
    CG_TEST_RUN(&runner, test_empty_body);
    CG_TEST_RUN(&runner, test_simple_return);
    CG_TEST_RUN(&runner, test_fallthrough_to_exit);
    CG_TEST_RUN(&runner, test_if_else_join);
    CG_TEST_RUN(&runner, test_if_without_else);
    CG_TEST_RUN(&runner, test_early_return_paths);
    CG_TEST_RUN(&runner, test_both_branches_return);
    CG_TEST_RUN(&runner, test_while_loop);
    CG_TEST_RUN(&runner, test_while_break_continue);
    CG_TEST_RUN(&runner, test_for_loop);
    CG_TEST_RUN(&runner, test_for_without_step);
    CG_TEST_RUN(&runner, test_nested_loops_break_inner);
    CG_TEST_RUN(&runner, test_switch_break_inside_loop);
    CG_TEST_RUN(&runner, test_switch_continue_inside_loop);
    CG_TEST_RUN(&runner, test_switch_cases_fallthrough);
    CG_TEST_RUN(&runner, test_switch_no_default);
    CG_TEST_RUN(&runner, test_goto_forward_backward);
    CG_TEST_RUN(&runner, test_unresolved_goto);
    CG_TEST_RUN(&runner, test_unknown_stmt_opaque);
    CG_TEST_RUN(&runner, test_unreachable_after_return);
    CG_TEST_RUN(&runner, test_break_outside_loop);

    (void)fprintf(stdout, "unit_cfg: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}

// NOLINTEND(readability-function-cognitive-complexity)