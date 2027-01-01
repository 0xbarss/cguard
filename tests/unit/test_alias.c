#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/ir.h"
#include "test_harness.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Alias query tests over hand-built IR modules. The contract under test is
 * documented in cguard/analysis.h: four-way classification (must/may/no/
 * unknown) over points-to sets, flow-insensitively (cg_alias_query) and at a
 * CFG block boundary of a flow-sensitive solution (cg_alias_query_at). Empty
 * sets prove nothing and classify as unknown; no-alias requires both sets to
 * be non-empty and disjoint.
 *
 * Test bodies are flat, assert-dense sequences by design; the cognitive
 * complexity they carry comes from CG_TEST_ASSERT/CG_TEST_RUN expansions,
 * so the check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

/* Tests build at most a handful of functions; a fixed CFG array keeps the
 * environment stack-owned. */
#define ALIAS_ENV_CFG_CAPACITY 4

typedef struct alias_env {
    cg_ir_module_t *module;
    const cg_ir_type_t *int_type;
    const cg_ir_type_t *ptr_type;
    const cg_ir_type_t *fn_type;
    cg_cfg_t *cfgs[ALIAS_ENV_CFG_CAPACITY];
    size_t cfg_count;
} alias_env_t;

static cg_ir_span_t span_on_line(unsigned int line) {
    cg_ir_span_t span;
    memset(&span, 0, sizeof(span));
    span.begin.line = line;
    span.end.line = line;
    span.end.column = 1;
    return span;
}

static bool env_init(alias_env_t *env) {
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

static bool env_add_cfg(alias_env_t *env, cg_ir_function_t *func) {
    if (env->cfg_count >= ALIAS_ENV_CFG_CAPACITY) {
        return false;
    }
    cg_cfg_t *cfg = cg_cfg_build(func);
    if (cfg == NULL) {
        return false;
    }
    env->cfgs[env->cfg_count++] = cfg;
    return true;
}

static const cg_cfg_t *const *env_cfg_view(const alias_env_t *env) {
    return (const cg_cfg_t *const *)env->cfgs;
}

static void env_free(alias_env_t *env) {
    for (size_t idx = 0; idx < env->cfg_count; idx++) {
        cg_cfg_free(env->cfgs[idx]);
        env->cfgs[idx] = NULL;
    }
    env->cfg_count = 0;
    cg_ir_module_free(env->module);
    env->module = NULL;
}

static cg_ir_function_t *add_function(alias_env_t *env, const char *name, bool has_body) {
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

static cg_ir_variable_t *add_local(alias_env_t *env, cg_ir_function_t *func, const char *name,
                                   const cg_ir_type_t *type, unsigned int line) {
    cg_ir_variable_t *var = cg_ir_variable_new(env->module, name, type, span_on_line(line));
    if (var == NULL || !cg_ir_function_add_local(func, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_expr_t *var_ref(alias_env_t *env, const cg_ir_variable_t *var, unsigned int line) {
    return cg_ir_expr_var_ref(env->module, var, span_on_line(line));
}

static cg_ir_expr_t *addr_of(alias_env_t *env, cg_ir_expr_t *operand, unsigned int line) {
    return cg_ir_expr_addr_of(env->module, operand, span_on_line(line));
}

static cg_ir_stmt_t *assign(alias_env_t *env, cg_ir_expr_t *target, cg_ir_expr_t *value,
                            unsigned int line) {
    return cg_ir_stmt_assign(env->module, target, value, span_on_line(line));
}

static cg_ir_stmt_t *block_of(alias_env_t *env, cg_ir_stmt_t *const *stmts, size_t count,
                              unsigned int line) {
    return cg_ir_stmt_block(env->module, stmts, count, span_on_line(line));
}

/* Builds `p = &a; q = p;` (must-alias / no-alias / unknown fixtures). */
static bool build_alias_fixture(alias_env_t *env, cg_ir_function_t **out_func,
                                cg_ir_variable_t **out_p, cg_ir_variable_t **out_q,
                                cg_ir_variable_t **out_r, cg_ir_variable_t **out_unused) {
    cg_ir_function_t *func = add_function(env, "f", true);
    cg_ir_variable_t *var_a = add_local(env, func, "a", env->int_type, 2);
    cg_ir_variable_t *var_p = add_local(env, func, "p", env->ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(env, func, "q", env->ptr_type, 2);
    cg_ir_variable_t *var_r = add_local(env, func, "r", env->ptr_type, 2);
    bool built_ok =
        func != NULL && var_a != NULL && var_p != NULL && var_q != NULL && var_r != NULL;
    if (!built_ok) {
        return false;
    }
    cg_ir_stmt_t *stmt_one =
        assign(env, var_ref(env, var_p, 3), addr_of(env, var_ref(env, var_a, 3), 3), 3);
    cg_ir_stmt_t *stmt_two = assign(env, var_ref(env, var_q, 4), var_ref(env, var_p, 4), 4);
    built_ok = stmt_one != NULL && stmt_two != NULL;
    if (!built_ok) {
        return false;
    }
    cg_ir_stmt_t *body[2] = {stmt_one, stmt_two};
    built_ok = cg_ir_function_set_body(func, block_of(env, body, 2, 3));
    if (!built_ok) {
        return false;
    }
    *out_func = func;
    *out_p = var_p;
    *out_q = var_q;
    *out_r = var_r;
    *out_unused = var_a;
    return true;
}

/* --- Tests --- */

static int test_alias_invalid_inputs(cg_test_runner_t *runner) {
    CG_TEST_ASSERT(runner, cg_alias_query(NULL, NULL, NULL) == CG_ALIAS_UNKNOWN);
    CG_TEST_ASSERT(runner, cg_alias_query_at(NULL, NULL, NULL, 0) == CG_ALIAS_UNKNOWN);

    alias_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = NULL;
    cg_ir_variable_t *var_p = NULL;
    cg_ir_variable_t *var_q = NULL;
    cg_ir_variable_t *var_r = NULL;
    cg_ir_variable_t *var_a = NULL;
    CG_TEST_ASSERT(runner, build_alias_fixture(&env, &func, &var_p, &var_q, &var_r, &var_a));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);

    /* NULL and foreign variables classify as unknown. */
    CG_TEST_ASSERT(runner, cg_alias_query(solution, NULL, var_p) == CG_ALIAS_UNKNOWN);
    CG_TEST_ASSERT(runner, cg_alias_query(solution, var_p, NULL) == CG_ALIAS_UNKNOWN);
    cg_ir_variable_t *foreign =
        cg_ir_variable_new(env.module, "foreign", env.ptr_type, span_on_line(9));
    CG_TEST_ASSERT(runner, foreign != NULL);
    CG_TEST_ASSERT(runner, cg_alias_query(solution, var_p, foreign) == CG_ALIAS_UNKNOWN);
    /* A non-pointer variable has an empty set: unknown, not no-alias. */
    CG_TEST_ASSERT(runner, cg_alias_query(solution, var_p, var_a) == CG_ALIAS_UNKNOWN);

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* must-alias for copies of one pointer; no-alias for disjoint targets. */
static int test_alias_must_and_no(cg_test_runner_t *runner) {
    alias_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_b = add_local(&env, func, "b", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    cg_ir_variable_t *var_r = add_local(&env, func, "r", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_a != NULL && var_b != NULL && var_p != NULL &&
                               var_q != NULL && var_r != NULL);
    /* p = &a; q = p; r = &b; */
    cg_ir_stmt_t *stmt_one =
        assign(&env, var_ref(&env, var_p, 3), addr_of(&env, var_ref(&env, var_a, 3), 3), 3);
    cg_ir_stmt_t *stmt_two = assign(&env, var_ref(&env, var_q, 4), var_ref(&env, var_p, 4), 4);
    cg_ir_stmt_t *stmt_three =
        assign(&env, var_ref(&env, var_r, 5), addr_of(&env, var_ref(&env, var_b, 5), 5), 5);
    CG_TEST_ASSERT(runner, stmt_one != NULL && stmt_two != NULL && stmt_three != NULL);
    cg_ir_stmt_t *body[3] = {stmt_one, stmt_two, stmt_three};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    /* p and q copy the same single object: must-alias. */
    CG_TEST_ASSERT(runner, cg_alias_query(solution, var_p, var_q) == CG_ALIAS_MUST);
    /* A variable must-aliases itself. */
    CG_TEST_ASSERT(runner, cg_alias_query(solution, var_p, var_p) == CG_ALIAS_MUST);
    /* p -> a and r -> b: non-empty disjoint sets, no-alias. */
    CG_TEST_ASSERT(runner, cg_alias_query(solution, var_p, var_r) == CG_ALIAS_NO);
    /* q and r are disjoint too. */
    CG_TEST_ASSERT(runner, cg_alias_query(solution, var_q, var_r) == CG_ALIAS_NO);

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Intersecting but not identically-singleton sets classify as may-alias. */
static int test_alias_may(cg_test_runner_t *runner) {
    alias_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_b = add_local(&env, func, "b", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_a != NULL && var_b != NULL && var_p != NULL &&
                               var_q != NULL);
    /* p = &a; q = p; p = &b; — flow-insensitive: p -> {a, b}, and q (a copy
     * of p) -> {a, b} as well: copies take the source's merged set. */
    cg_ir_stmt_t *stmt_one =
        assign(&env, var_ref(&env, var_p, 3), addr_of(&env, var_ref(&env, var_a, 3), 3), 3);
    cg_ir_stmt_t *stmt_two = assign(&env, var_ref(&env, var_q, 4), var_ref(&env, var_p, 4), 4);
    cg_ir_stmt_t *stmt_three =
        assign(&env, var_ref(&env, var_p, 5), addr_of(&env, var_ref(&env, var_b, 5), 5), 5);
    CG_TEST_ASSERT(runner, stmt_one != NULL && stmt_two != NULL && stmt_three != NULL);
    cg_ir_stmt_t *body[3] = {stmt_one, stmt_two, stmt_three};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    /* Flow-insensitive copies take the source's merged set: q -> {a, b}
     * like p, so the intersecting sets report may-alias, not must-alias. */
    CG_TEST_ASSERT(runner, cg_alias_query(solution, var_p, var_q) == CG_ALIAS_MAY);
    /* A variable with a merged set does not must-alias itself either. */
    CG_TEST_ASSERT(runner, cg_alias_query(solution, var_q, var_q) == CG_ALIAS_MAY);

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Field slots give field-precise must/no-alias answers. */
static int test_alias_field_precision(cg_test_runner_t *runner) {
    alias_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_field_t fields[2];
    memset(fields, 0, sizeof(fields));
    fields[0].name = "f";
    fields[0].type = env.ptr_type;
    fields[1].name = "g";
    fields[1].type = env.ptr_type;
    const cg_ir_type_t *struct_type =
        cg_ir_type_composite(env.module, CG_IR_TYPE_STRUCT, fields, 2);
    CG_TEST_ASSERT(runner, struct_type != NULL);

    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_s = add_local(&env, func, "s", struct_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    cg_ir_variable_t *var_r = add_local(&env, func, "r", env.ptr_type, 2);
    cg_ir_variable_t *var_t = add_local(&env, func, "t", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_s != NULL && var_q != NULL && var_r != NULL &&
                               var_t != NULL);
    /* q = &s.f; r = &s.g; t = &s.f; */
    cg_ir_stmt_t *stmt_one = assign(
        &env, var_ref(&env, var_q, 3),
        addr_of(&env, cg_ir_expr_field(env.module, var_ref(&env, var_s, 3), 0, span_on_line(3)), 3),
        3);
    cg_ir_stmt_t *stmt_two = assign(
        &env, var_ref(&env, var_r, 4),
        addr_of(&env, cg_ir_expr_field(env.module, var_ref(&env, var_s, 4), 1, span_on_line(4)), 4),
        4);
    cg_ir_stmt_t *stmt_three = assign(
        &env, var_ref(&env, var_t, 5),
        addr_of(&env, cg_ir_expr_field(env.module, var_ref(&env, var_s, 5), 0, span_on_line(5)), 5),
        5);
    CG_TEST_ASSERT(runner, stmt_one != NULL && stmt_two != NULL && stmt_three != NULL);
    cg_ir_stmt_t *body[3] = {stmt_one, stmt_two, stmt_three};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    /* Different fields: non-empty disjoint slots, no-alias. */
    CG_TEST_ASSERT(runner, cg_alias_query(solution, var_q, var_r) == CG_ALIAS_NO);
    /* Same field: identical singleton slots, must-alias. */
    CG_TEST_ASSERT(runner, cg_alias_query(solution, var_q, var_t) == CG_ALIAS_MUST);

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Point queries over the flow-sensitive solution. */
static int test_alias_at_points(cg_test_runner_t *runner) {
    alias_env_t env;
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
    /* p = &a; q = p; p = &b; r = p; — at the exit q -> a, r -> b. */
    cg_ir_stmt_t *stmt_one =
        assign(&env, var_ref(&env, var_p, 3), addr_of(&env, var_ref(&env, var_a, 3), 3), 3);
    cg_ir_stmt_t *stmt_two = assign(&env, var_ref(&env, var_q, 4), var_ref(&env, var_p, 4), 4);
    cg_ir_stmt_t *stmt_three =
        assign(&env, var_ref(&env, var_p, 5), addr_of(&env, var_ref(&env, var_b, 5), 5), 5);
    cg_ir_stmt_t *stmt_four = assign(&env, var_ref(&env, var_r, 6), var_ref(&env, var_p, 6), 6);
    CG_TEST_ASSERT(runner,
                   stmt_one != NULL && stmt_two != NULL && stmt_three != NULL && stmt_four != NULL);
    cg_ir_stmt_t *body[4] = {stmt_one, stmt_two, stmt_three, stmt_four};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 4, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    /* A second function for the cross-function unknown case. */
    cg_ir_function_t *other = add_function(&env, "g", true);
    cg_ir_variable_t *var_z = add_local(&env, other, "z", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, other != NULL && var_z != NULL);
    cg_ir_stmt_t *empty_body = cg_ir_stmt_block(env.module, NULL, 0, span_on_line(8));
    CG_TEST_ASSERT(runner, empty_body != NULL && cg_ir_function_set_body(other, empty_body));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, other));

    cg_pt_flow_solution_t *solution =
        cg_pt_solve_flow(env.module, env_cfg_view(&env), env.cfg_count, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    const cg_cfg_t *cfg = env.cfgs[0];
    /* q captured a before the reassignment, r captured b after: no-alias at
     * the exit (the flow-insensitive view would report may-alias). */
    CG_TEST_ASSERT(runner, cg_alias_query_at(solution, var_q, var_r, cfg->exit) == CG_ALIAS_NO);
    /* p and r: p -> b, r -> b: must-alias at the exit. */
    CG_TEST_ASSERT(runner, cg_alias_query_at(solution, var_p, var_r, cfg->exit) == CG_ALIAS_MUST);
    /* Cross-function queries classify as unknown. */
    CG_TEST_ASSERT(runner,
                   cg_alias_query_at(solution, var_q, var_z, cfg->exit) == CG_ALIAS_UNKNOWN);
    /* Out-of-range blocks classify as unknown. */
    CG_TEST_ASSERT(runner, cg_alias_query_at(solution, var_q, var_r, 9999) == CG_ALIAS_UNKNOWN);

    /* The flow-insensitive view loses the reassignment ordering: q and r
     * both copy p's merged {a, b}, so the any-point query reports
     * may-alias where the point query proved no-alias. */
    cg_pt_solution_t *insensitive = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, insensitive != NULL);
    CG_TEST_ASSERT(runner, cg_alias_query(insensitive, var_q, var_r) == CG_ALIAS_MAY);
    CG_TEST_ASSERT(runner, cg_alias_query(insensitive, var_p, var_q) == CG_ALIAS_MAY);

    cg_pt_solution_free(insensitive);
    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0};
    CG_TEST_RUN(&runner, test_alias_invalid_inputs);
    CG_TEST_RUN(&runner, test_alias_must_and_no);
    CG_TEST_RUN(&runner, test_alias_may);
    CG_TEST_RUN(&runner, test_alias_field_precision);
    CG_TEST_RUN(&runner, test_alias_at_points);

    (void)fprintf(stdout, "unit_alias: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}

// NOLINTEND(readability-function-cognitive-complexity)