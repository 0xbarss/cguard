#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/ir.h"
#include "test_harness.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * Alias/points-to benchmark and precision baseline.
 *
 * Builds a synthetic module (a pointer grid with reassignments, a loop, and
 * struct-field operations), runs both points-to engines over it, and answers
 * a fixed query set under both views: the flow-insensitive solution (any
 * point) and the flow-sensitive solution at block exits. The run prints the
 * baseline (node/constraint/state counts, wall time, and the must/may/no/
 * unknown profile of both views) and asserts structural invariants — query
 * outcomes on sampled pairs, field-slot creation, convergence, and
 * determinism — without asserting wall-clock bounds (those are measured,
 * not gated, to keep the suite deterministic).
 *
 * Test bodies are flat, assert-dense sequences by design; the cognitive
 * complexity they carry comes from CG_TEST_ASSERT/CG_TEST_RUN expansions,
 * so the check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

#define BENCH_POINTER_COUNT 192
#define BENCH_QUERIED_POINTERS 64
#define BENCH_SWAP_COUNT 16

typedef struct bench_env {
    cg_ir_module_t *module;
    const cg_ir_type_t *int_type;
    const cg_ir_type_t *ptr_type;
    const cg_ir_type_t *fn_type;
    cg_ir_function_t *function;
    /* Pointers p0..p{M-1} and values v0..v{M-1}. */
    cg_ir_variable_t **pointers;
    cg_ir_variable_t **values;
    /* Struct-field fixtures. */
    cg_ir_variable_t *node_a;
    cg_ir_variable_t *node_b;
    cg_ir_variable_t *node_ptr;
    cg_ir_variable_t *field_load;
    cg_ir_variable_t *field_addr_a;
    cg_ir_variable_t *field_addr_b;
    cg_ir_variable_t *flag;
    cg_cfg_t *cfg;
} bench_env_t;

static cg_ir_span_t span_on_line(unsigned int line) {
    cg_ir_span_t span;
    memset(&span, 0, sizeof(span));
    span.begin.line = line;
    span.end.line = line;
    span.end.column = 1;
    return span;
}

static double bench_now_seconds(void) {
    struct timespec now;
    /* CLOCK_MONOTONIC comes from <time.h> under _POSIX_C_SOURCE (set for
     * this target); the include cleaner does not evaluate feature macros. */
    (void)clock_gettime(CLOCK_MONOTONIC, &now); // NOLINT(misc-include-cleaner)
    return (double)now.tv_sec + ((double)now.tv_nsec / 1e9);
}

static bool build_bench_module(bench_env_t *env) {
    memset(env, 0, sizeof(*env));
    env->module = cg_ir_module_new();
    if (env->module == NULL) {
        return false;
    }
    env->int_type = cg_ir_type_integer(env->module, 32, true);
    env->ptr_type = env->int_type != NULL ? cg_ir_type_pointer(env->module, env->int_type) : NULL;
    env->fn_type =
        env->int_type != NULL ? cg_ir_type_function(env->module, env->int_type, NULL, 0) : NULL;
    bool built_ok = env->ptr_type != NULL && env->fn_type != NULL;

    env->pointers = (cg_ir_variable_t **)calloc(BENCH_POINTER_COUNT, sizeof(*env->pointers));
    env->values = (cg_ir_variable_t **)calloc(BENCH_POINTER_COUNT, sizeof(*env->values));
    built_ok = built_ok && env->pointers != NULL && env->values != NULL;

    env->function =
        built_ok ? cg_ir_function_new(env->module, "bench", env->fn_type, span_on_line(1)) : NULL;
    built_ok = built_ok && env->function != NULL;

    env->flag =
        built_ok ? cg_ir_variable_new(env->module, "flag", env->int_type, span_on_line(2)) : NULL;
    built_ok = built_ok && env->flag != NULL;
    if (built_ok && !cg_ir_function_add_local(env->function, env->flag)) {
        return false;
    }

    /* Pointer grid: p{i} = &v{i} for every i. */
    for (size_t idx = 0; built_ok && idx < BENCH_POINTER_COUNT; idx++) {
        char name[24];
        (void)snprintf(name, sizeof(name), "p%zu", idx);
        env->pointers[idx] = cg_ir_variable_new(env->module, name, env->ptr_type, span_on_line(3));
        (void)snprintf(name, sizeof(name), "v%zu", idx);
        env->values[idx] = cg_ir_variable_new(env->module, name, env->int_type, span_on_line(3));
        built_ok = built_ok && env->pointers[idx] != NULL && env->values[idx] != NULL &&
                   cg_ir_function_add_local(env->function, env->pointers[idx]) &&
                   cg_ir_function_add_local(env->function, env->values[idx]);
    }

    /* Struct-field fixtures: Node { next, data } with two instances. */
    cg_ir_field_t fields[2];
    memset(fields, 0, sizeof(fields));
    fields[0].name = "next";
    fields[0].type = env->ptr_type;
    fields[1].name = "data";
    fields[1].type = env->ptr_type;
    const cg_ir_type_t *node_type =
        built_ok ? cg_ir_type_composite(env->module, CG_IR_TYPE_STRUCT, fields, 2) : NULL;
    const cg_ir_type_t *node_ptr =
        node_type != NULL ? cg_ir_type_pointer(env->module, node_type) : NULL;
    built_ok = built_ok && node_type != NULL && node_ptr != NULL;

    env->node_a =
        built_ok ? cg_ir_variable_new(env->module, "node_a", node_type, span_on_line(4)) : NULL;
    env->node_b =
        built_ok ? cg_ir_variable_new(env->module, "node_b", node_type, span_on_line(4)) : NULL;
    env->node_ptr =
        built_ok ? cg_ir_variable_new(env->module, "node_ptr", node_ptr, span_on_line(4)) : NULL;
    env->field_load =
        built_ok ? cg_ir_variable_new(env->module, "field_load", env->ptr_type, span_on_line(4))
                 : NULL;
    env->field_addr_a =
        built_ok ? cg_ir_variable_new(env->module, "field_addr_a", env->ptr_type, span_on_line(4))
                 : NULL;
    env->field_addr_b =
        built_ok ? cg_ir_variable_new(env->module, "field_addr_b", env->ptr_type, span_on_line(4))
                 : NULL;
    built_ok = built_ok && env->node_a != NULL && env->node_b != NULL && env->node_ptr != NULL &&
               env->field_load != NULL && env->field_addr_a != NULL && env->field_addr_b != NULL;
    if (built_ok) {
        built_ok = cg_ir_function_add_local(env->function, env->node_a) &&
                   cg_ir_function_add_local(env->function, env->node_b) &&
                   cg_ir_function_add_local(env->function, env->node_ptr) &&
                   cg_ir_function_add_local(env->function, env->field_load) &&
                   cg_ir_function_add_local(env->function, env->field_addr_a) &&
                   cg_ir_function_add_local(env->function, env->field_addr_b);
    }
    if (!built_ok) {
        return false;
    }

    /* Statements: the grid assignments, BENCH_SWAP_COUNT reassignments, the
     * field operations, and a loop that reassigns node_ptr. */
    size_t statement_capacity =
        BENCH_POINTER_COUNT + BENCH_SWAP_COUNT + 16; /* field ops + loop + extras */
    cg_ir_stmt_t **statements = (cg_ir_stmt_t **)calloc(statement_capacity, sizeof(*statements));
    built_ok = statements != NULL;
    size_t statement_count = 0;
    for (size_t idx = 0; built_ok && idx < BENCH_POINTER_COUNT; idx++) {
        cg_ir_expr_t *target = cg_ir_expr_var_ref(env->module, env->pointers[idx], span_on_line(5));
        cg_ir_expr_t *value = cg_ir_expr_addr_of(
            env->module, cg_ir_expr_var_ref(env->module, env->values[idx], span_on_line(5)),
            span_on_line(5));
        statements[statement_count] =
            target != NULL && value != NULL
                ? cg_ir_stmt_assign(env->module, target, value, span_on_line(5))
                : NULL;
        built_ok = built_ok && statements[statement_count] != NULL;
        statement_count++;
    }
    /* Reassignments: p{i} = &v{i+1} for the first BENCH_SWAP_COUNT pointers
     * (flow-sensitive views separate the before/after states). */
    for (size_t idx = 0; built_ok && idx < BENCH_SWAP_COUNT; idx++) {
        cg_ir_expr_t *target = cg_ir_expr_var_ref(env->module, env->pointers[idx], span_on_line(6));
        cg_ir_expr_t *value = cg_ir_expr_addr_of(
            env->module, cg_ir_expr_var_ref(env->module, env->values[idx + 1], span_on_line(6)),
            span_on_line(6));
        statements[statement_count] =
            target != NULL && value != NULL
                ? cg_ir_stmt_assign(env->module, target, value, span_on_line(6))
                : NULL;
        built_ok = built_ok && statements[statement_count] != NULL;
        statement_count++;
    }
    /* Field operations: node_ptr = &node_a; field_load = node_ptr->next;
     * node_ptr->next = &node_b; field_addr_a = &node_ptr->next;
     * field_addr_b = &node_ptr->data; */
    cg_ir_expr_t *node_ptr_ref = cg_ir_expr_var_ref(env->module, env->node_ptr, span_on_line(7));
    cg_ir_expr_t *node_ptr_addr =
        node_ptr_ref != NULL ? cg_ir_expr_addr_of(env->module, node_ptr_ref, span_on_line(7))
                             : NULL;
    statements[statement_count] =
        node_ptr_addr != NULL
            ? cg_ir_stmt_assign(env->module,
                                cg_ir_expr_var_ref(env->module, env->node_ptr, span_on_line(7)),
                                node_ptr_addr, span_on_line(7))
            : NULL;
    built_ok = built_ok && statements[statement_count] != NULL;
    statement_count++;

    cg_ir_expr_t *node_deref = cg_ir_expr_deref(
        env->module, cg_ir_expr_var_ref(env->module, env->node_ptr, span_on_line(8)),
        span_on_line(8));
    cg_ir_expr_t *next_field =
        node_deref != NULL ? cg_ir_expr_field(env->module, node_deref, 0, span_on_line(8)) : NULL;
    cg_ir_expr_t *next_addr =
        node_deref != NULL
            ? cg_ir_expr_addr_of(env->module,
                                 cg_ir_expr_field(env->module, node_deref, 0, span_on_line(8)),
                                 span_on_line(8))
            : NULL;
    cg_ir_expr_t *data_addr =
        node_deref != NULL
            ? cg_ir_expr_addr_of(env->module,
                                 cg_ir_expr_field(env->module, node_deref, 1, span_on_line(10)),
                                 span_on_line(10))
            : NULL;
    statements[statement_count] =
        next_field != NULL
            ? cg_ir_stmt_assign(env->module,
                                cg_ir_expr_var_ref(env->module, env->field_load, span_on_line(8)),
                                next_field, span_on_line(8))
            : NULL;
    built_ok = built_ok && statements[statement_count] != NULL;
    statement_count++;
    /* node_ptr->next = &node_b (the field store the loads/addresses see). */
    cg_ir_expr_t *next_store_target =
        node_deref != NULL ? cg_ir_expr_field(env->module, node_deref, 0, span_on_line(9)) : NULL;
    cg_ir_expr_t *node_b_addr =
        node_deref != NULL
            ? cg_ir_expr_addr_of(env->module,
                                 cg_ir_expr_var_ref(env->module, env->node_b, span_on_line(9)),
                                 span_on_line(9))
            : NULL;
    statements[statement_count] =
        next_store_target != NULL && node_b_addr != NULL
            ? cg_ir_stmt_assign(env->module, next_store_target, node_b_addr, span_on_line(9))
            : NULL;
    built_ok = built_ok && statements[statement_count] != NULL;
    statement_count++;
    statements[statement_count] =
        next_addr != NULL
            ? cg_ir_stmt_assign(env->module,
                                cg_ir_expr_var_ref(env->module, env->field_addr_a, span_on_line(9)),
                                next_addr, span_on_line(9))
            : NULL;
    built_ok = built_ok && statements[statement_count] != NULL;
    statement_count++;
    statements[statement_count] =
        data_addr != NULL
            ? cg_ir_stmt_assign(
                  env->module, cg_ir_expr_var_ref(env->module, env->field_addr_b, span_on_line(10)),
                  data_addr, span_on_line(10))
            : NULL;
    built_ok = built_ok && statements[statement_count] != NULL;
    statement_count++;

    /* Loop: while (flag) { node_ptr = &node_b; } */
    cg_ir_stmt_t *loop_body = cg_ir_stmt_assign(
        env->module, cg_ir_expr_var_ref(env->module, env->node_ptr, span_on_line(12)),
        cg_ir_expr_addr_of(env->module,
                           cg_ir_expr_var_ref(env->module, env->node_b, span_on_line(12)),
                           span_on_line(12)),
        span_on_line(12));
    cg_ir_stmt_t *loop =
        loop_body != NULL
            ? cg_ir_stmt_while(
                  env->module, cg_ir_expr_var_ref(env->module, env->flag, span_on_line(11)),
                  cg_ir_stmt_block(env->module, &loop_body, 1, span_on_line(12)), span_on_line(11))
            : NULL;
    statements[statement_count] = loop;
    built_ok = built_ok && loop != NULL;
    statement_count++;

    cg_ir_stmt_t *body =
        built_ok ? cg_ir_stmt_block(env->module, statements, statement_count, span_on_line(5))
                 : NULL;
    built_ok = built_ok && body != NULL && cg_ir_function_set_body(env->function, body);
    free((void *)statements);
    if (!built_ok) {
        return false;
    }

    env->cfg = cg_cfg_build(env->function);
    if (env->cfg == NULL) {
        return false;
    }
    return true;
}

static void bench_env_free(bench_env_t *env) {
    cg_cfg_free(env->cfg);
    free((void *)env->pointers);
    free((void *)env->values);
    cg_ir_module_free(env->module);
    memset(env, 0, sizeof(*env));
}

/* Counts a query result across a profile. */
typedef struct bench_profile {
    size_t must;
    size_t may;
    size_t no;
    size_t unknown;
} bench_profile_t;

static void profile_add(bench_profile_t *profile, cg_alias_result_t result) {
    switch (result) {
    case CG_ALIAS_MUST:
        profile->must++;
        break;
    case CG_ALIAS_MAY:
        profile->may++;
        break;
    case CG_ALIAS_NO:
        profile->no++;
        break;
    case CG_ALIAS_UNKNOWN:
        profile->unknown++;
        break;
    }
}

static int test_bench_alias_workload(cg_test_runner_t *runner) {
    bench_env_t env;
    CG_TEST_ASSERT(runner, build_bench_module(&env));

    /* Flow-insensitive baseline. */
    double start = bench_now_seconds();
    cg_pt_solution_t *insensitive = cg_pt_solve(env.module, NULL);
    double insensitive_seconds = bench_now_seconds() - start;
    CG_TEST_ASSERT(runner, insensitive != NULL && insensitive->converged);

    /* Flow-sensitive solve over the function CFG. */
    start = bench_now_seconds();
    const cg_cfg_t *const cfgs[1] = {env.cfg};
    cg_pt_flow_solution_t *flow = cg_pt_solve_flow(env.module, cfgs, 1, NULL);
    double flow_seconds = bench_now_seconds() - start;
    CG_TEST_ASSERT(runner, flow != NULL && flow->base.converged && flow->iterations > 0);

    /* Field slots must exist (the field operations create them: next and
     * data of node_a's object). */
    size_t field_slots = 0;
    for (size_t idx = 0; idx < flow->base.node_count; idx++) {
        if (flow->base.nodes[idx].object_kind == CG_PT_OBJECT_FIELD) {
            field_slots++;
        }
    }
    CG_TEST_ASSERT(runner, field_slots >= 2);

    /* Fixed query set: distinct pointer pairs (no-alias), self pairs
     * (must-alias), the reassignment pairs, and the field-address pairs. */
    bench_profile_t insensitive_profile = {0};
    bench_profile_t flow_profile = {0};
    for (size_t idx = 0; idx < BENCH_QUERIED_POINTERS; idx++) {
        profile_add(&insensitive_profile,
                    cg_alias_query(insensitive, env.pointers[idx], env.pointers[idx]));
        profile_add(&flow_profile,
                    cg_alias_query_at(flow, env.pointers[idx], env.pointers[idx], env.cfg->exit));
    }
    for (size_t idx = 0; idx + 1 < BENCH_QUERIED_POINTERS; idx++) {
        profile_add(&insensitive_profile,
                    cg_alias_query(insensitive, env.pointers[idx], env.pointers[idx + 1]));
        profile_add(&flow_profile, cg_alias_query_at(flow, env.pointers[idx], env.pointers[idx + 1],
                                                     env.cfg->exit));
    }
    /* Reassignment-boundary pairs around the swaps (p15/p16 converge on
     * v16: must-alias at the exit, may-alias flow-insensitively). */
    for (size_t idx = 0; idx < BENCH_SWAP_COUNT + 2; idx++) {
        profile_add(&insensitive_profile,
                    cg_alias_query(insensitive, env.pointers[idx], env.pointers[idx + 1]));
        profile_add(&flow_profile, cg_alias_query_at(flow, env.pointers[idx], env.pointers[idx + 1],
                                                     env.cfg->exit));
    }
    profile_add(&insensitive_profile,
                cg_alias_query(insensitive, env.field_addr_a, env.field_addr_b));
    profile_add(&flow_profile,
                cg_alias_query_at(flow, env.field_addr_a, env.field_addr_b, env.cfg->exit));

    /* Sampled outcome assertions: the grid pointers stay disjoint, self
     * queries must-alias (using a non-swapped pointer: the swapped ones
     * merge two targets flow-insensitively), and the two field-address
     * pointers (next vs data of the same node) are no-alias under both
     * views. */
    CG_TEST_ASSERT(runner, cg_alias_query(insensitive, env.pointers[100], env.pointers[101]) ==
                               CG_ALIAS_NO);
    CG_TEST_ASSERT(runner, cg_alias_query_at(flow, env.pointers[100], env.pointers[101],
                                             env.cfg->exit) == CG_ALIAS_NO);
    CG_TEST_ASSERT(runner, cg_alias_query(insensitive, env.pointers[100], env.pointers[100]) ==
                               CG_ALIAS_MUST);
    CG_TEST_ASSERT(runner, cg_alias_query_at(flow, env.pointers[100], env.pointers[100],
                                             env.cfg->exit) == CG_ALIAS_MUST);
    CG_TEST_ASSERT(runner,
                   cg_alias_query(insensitive, env.field_addr_a, env.field_addr_b) == CG_ALIAS_NO);
    CG_TEST_ASSERT(runner, cg_alias_query_at(flow, env.field_addr_a, env.field_addr_b,
                                             env.cfg->exit) == CG_ALIAS_NO);
    /* The loop merges node_ptr's targets at the exit: both nodes appear. */
    const cg_pt_node_t *node_ptr_node = cg_pt_flow_find_variable_node(flow, env.node_ptr);
    CG_TEST_ASSERT(runner, node_ptr_node != NULL && node_ptr_node->point_to_count == 2);

    /* Determinism: a second run reproduces the counts and the profiles. */
    cg_pt_solution_t *insensitive_again = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, insensitive_again != NULL);
    CG_TEST_ASSERT(runner,
                   insensitive_again->node_count == insensitive->node_count &&
                       insensitive_again->constraint_count == insensitive->constraint_count);
    cg_pt_flow_solution_t *flow_again = cg_pt_solve_flow(env.module, cfgs, 1, NULL);
    CG_TEST_ASSERT(runner, flow_again != NULL);
    CG_TEST_ASSERT(runner, flow_again->base.node_count == flow->base.node_count &&
                               flow_again->total_state_blocks == flow->total_state_blocks);

    (void)fprintf(stdout, "bench_alias: points-to nodes=%zu constraints=%zu solve_us=%.0f\n",
                  insensitive->node_count, insensitive->constraint_count,
                  insensitive_seconds * 1e6);
    (void)fprintf(stdout,
                  "bench_alias: flow nodes=%zu blocks=%zu iterations=%zu state_sets=%zu "
                  "solve_us=%.0f\n",
                  flow->base.node_count, flow->total_state_blocks, flow->iterations,
                  flow->total_state_blocks * flow->state_slot_count, flow_seconds * 1e6);
    (void)fprintf(stdout,
                  "bench_alias: precision_flow_insensitive must=%zu may=%zu no=%zu "
                  "unknown=%zu\n",
                  insensitive_profile.must, insensitive_profile.may, insensitive_profile.no,
                  insensitive_profile.unknown);
    (void)fprintf(stdout,
                  "bench_alias: precision_flow_at_exit must=%zu may=%zu no=%zu unknown=%zu\n",
                  flow_profile.must, flow_profile.may, flow_profile.no, flow_profile.unknown);

    cg_pt_flow_solution_free(flow_again);
    cg_pt_solution_free(insensitive_again);
    cg_pt_flow_solution_free(flow);
    cg_pt_solution_free(insensitive);
    bench_env_free(&env);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0};
    CG_TEST_RUN(&runner, test_bench_alias_workload);

    (void)fprintf(stdout, "bench_alias: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}

// NOLINTEND(readability-function-cognitive-complexity)