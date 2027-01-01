#include "cguard/analysis.h"
#include "cguard/ir.h"
#include "test_harness.h"

#include <stdio.h>
#include <string.h>

/*
 * Points-to solver tests over hand-built IR modules. The contract under test
 * is documented in cguard/analysis.h: flow-insensitive Andersen-style
 * constraints over variable and object nodes, field-sensitive struct-field
 * slots, and one shared UNKNOWN object for unclassifiable pointer values.
 *
 * Test bodies are flat, assert-dense sequences by design; the cognitive
 * complexity they carry comes from CG_TEST_ASSERT/CG_TEST_RUN expansions,
 * so the check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

typedef struct pt_env {
    cg_ir_module_t *module;
    const cg_ir_type_t *int_type;
    const cg_ir_type_t *ptr_type;
    const cg_ir_type_t *fn_type;
} pt_env_t;

static cg_ir_span_t span_on_line(unsigned int line) {
    cg_ir_span_t span;
    memset(&span, 0, sizeof(span));
    span.begin.line = line;
    span.end.line = line;
    span.end.column = 1;
    return span;
}

static bool env_init(pt_env_t *env) {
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

static void env_free(pt_env_t *env) {
    cg_ir_module_free(env->module);
    env->module = NULL;
}

static cg_ir_function_t *add_function(pt_env_t *env, const char *name, bool has_body) {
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

/* Creates a variable and registers it as a local of `func`. */
static cg_ir_variable_t *add_local(pt_env_t *env, cg_ir_function_t *func, const char *name,
                                   const cg_ir_type_t *type, unsigned int line) {
    cg_ir_variable_t *var = cg_ir_variable_new(env->module, name, type, span_on_line(line));
    if (var == NULL || !cg_ir_function_add_local(func, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_variable_t *add_param(pt_env_t *env, cg_ir_function_t *func, const char *name,
                                   const cg_ir_type_t *type, unsigned int line) {
    cg_ir_variable_t *var = cg_ir_variable_new(env->module, name, type, span_on_line(line));
    if (var == NULL || !cg_ir_function_add_param(func, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_expr_t *var_ref(pt_env_t *env, const cg_ir_variable_t *var, unsigned int line) {
    return cg_ir_expr_var_ref(env->module, var, span_on_line(line));
}

static cg_ir_expr_t *addr_of(pt_env_t *env, cg_ir_expr_t *operand, unsigned int line) {
    return cg_ir_expr_addr_of(env->module, operand, span_on_line(line));
}

static cg_ir_stmt_t *assign(pt_env_t *env, cg_ir_expr_t *target, cg_ir_expr_t *value,
                            unsigned int line) {
    return cg_ir_stmt_assign(env->module, target, value, span_on_line(line));
}

static cg_ir_stmt_t *block_of(pt_env_t *env, cg_ir_stmt_t *const *stmts, size_t count,
                              unsigned int line) {
    return cg_ir_stmt_block(env->module, stmts, count, span_on_line(line));
}

static const cg_pt_node_t *var_node(const cg_pt_solution_t *solution, const cg_ir_variable_t *var) {
    return cg_pt_find_variable_node(solution, var);
}

/* Finds the STACK object of `var`, or CG_PT_NO_INDEX. */
static size_t object_of(const cg_pt_solution_t *solution, const cg_ir_variable_t *var) {
    for (size_t idx = 0; idx < solution->node_count; idx++) {
        const cg_pt_node_t *node = &solution->nodes[idx];
        if (node->kind == CG_PT_NODE_OBJECT && node->object_kind == CG_PT_OBJECT_STACK &&
            node->variable == var) {
            return node->index;
        }
    }
    return CG_PT_NO_INDEX;
}

/* Finds the GLOBAL object standing for the global variable `var`, or
 * CG_PT_NO_INDEX. */
static size_t global_object_of(const cg_pt_solution_t *solution, const cg_ir_variable_t *var) {
    for (size_t idx = 0; idx < solution->node_count; idx++) {
        const cg_pt_node_t *node = &solution->nodes[idx];
        if (node->kind == CG_PT_NODE_OBJECT && node->object_kind == CG_PT_OBJECT_GLOBAL &&
            node->variable == var) {
            return node->index;
        }
    }
    return CG_PT_NO_INDEX;
}

static bool node_points_to(const cg_pt_node_t *node, size_t object) {
    for (size_t idx = 0; idx < node->point_to_count; idx++) {
        if (node->points_to[idx] == object) {
            return true;
        }
    }
    return false;
}

/* Finds the field-slot node for (base object, field index), or
 * CG_PT_NO_INDEX. */
static size_t field_node_of(const cg_pt_solution_t *solution, size_t base, size_t field_index) {
    for (size_t idx = 0; idx < solution->node_count; idx++) {
        const cg_pt_node_t *node = &solution->nodes[idx];
        if (node->kind == CG_PT_NODE_OBJECT && node->object_kind == CG_PT_OBJECT_FIELD &&
            node->field_base == base && node->field_index == field_index) {
            return node->index;
        }
    }
    return CG_PT_NO_INDEX;
}

/* Counts the field-slot nodes in the solution. */
static size_t field_node_count(const cg_pt_solution_t *solution) {
    size_t count = 0;
    for (size_t idx = 0; idx < solution->node_count; idx++) {
        if (solution->nodes[idx].object_kind == CG_PT_OBJECT_FIELD) {
            count++;
        }
    }
    return count;
}

static bool points_to_only(const cg_pt_node_t *node, size_t object) {
    return node->point_to_count == 1 && node->points_to[0] == object;
}

/* --- Tests --- */

static int test_null_module_and_free_null(cg_test_runner_t *runner) {
    CG_TEST_ASSERT(runner, cg_pt_solve(NULL, NULL) == NULL);
    cg_pt_solution_free(NULL);
    CG_TEST_ASSERT(runner, cg_pt_find_variable_node(NULL, NULL) == NULL);
    CG_TEST_ASSERT(runner, !cg_pt_may_alias(NULL, NULL, NULL));
    return 0;
}

static int test_empty_module(cg_test_runner_t *runner) {
    pt_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    CG_TEST_ASSERT(runner, solution->node_count == 0 && solution->constraint_count == 0 &&
                               solution->converged && solution->module == env.module);
    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* `p = &a; q = p;` — the copy chain and STACK object attributes. */
static int test_address_of_and_copy_chain(cg_test_runner_t *runner) {
    pt_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_b = add_local(&env, func, "b", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 3);
    CG_TEST_ASSERT(runner, func != NULL && var_a != NULL && var_b != NULL && var_p != NULL &&
                               var_q != NULL);

    cg_ir_stmt_t *stmt_one =
        assign(&env, var_ref(&env, var_p, 4), addr_of(&env, var_ref(&env, var_a, 4), 4), 4);
    cg_ir_stmt_t *stmt_two = assign(&env, var_ref(&env, var_q, 5), var_ref(&env, var_p, 5), 5);
    CG_TEST_ASSERT(runner, stmt_one != NULL && stmt_two != NULL);
    cg_ir_stmt_t *body[2] = {stmt_one, stmt_two};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 4)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    CG_TEST_ASSERT(runner, solution->constraint_count == 2 && solution->converged);
    size_t object_a = object_of(solution, var_a);
    const cg_pt_node_t *node_p = var_node(solution, var_p);
    const cg_pt_node_t *node_q = var_node(solution, var_q);
    CG_TEST_ASSERT(runner, object_a != CG_PT_NO_INDEX && node_p != NULL && node_q != NULL);
    CG_TEST_ASSERT(runner, points_to_only(node_p, object_a) && points_to_only(node_q, object_a));

    const cg_pt_node_t *node_obj = &solution->nodes[object_a];
    CG_TEST_ASSERT(runner, node_obj->kind == CG_PT_NODE_OBJECT &&
                               node_obj->object_kind == CG_PT_OBJECT_STACK &&
                               node_obj->variable == var_a && node_obj->function == func &&
                               node_obj->name != NULL && strcmp(node_obj->name, "a") == 0);
    CG_TEST_ASSERT(runner, cg_pt_may_alias(solution, var_p, var_q));
    CG_TEST_ASSERT(runner, cg_pt_may_alias(solution, var_p, var_p));
    CG_TEST_ASSERT(runner, !cg_pt_may_alias(solution, var_p, var_b));

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Global storage: `&g` resolves to the GLOBAL object of the global variable,
 * and a pointer flowing into a global carries its target. */
static int test_global_objects(cg_test_runner_t *runner) {
    pt_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    cg_ir_variable_t *global_g = cg_ir_variable_new(env.module, "g", env.ptr_type, span_on_line(1));
    CG_TEST_ASSERT(runner, func != NULL && var_a != NULL && var_p != NULL && var_q != NULL &&
                               global_g != NULL);
    CG_TEST_ASSERT(runner, cg_ir_module_add_global(env.module, global_g));

    /* p = &a; g = p; q = &g; */
    cg_ir_stmt_t *stmt_one =
        assign(&env, var_ref(&env, var_p, 4), addr_of(&env, var_ref(&env, var_a, 4), 4), 4);
    cg_ir_stmt_t *stmt_two = assign(&env, var_ref(&env, global_g, 5), var_ref(&env, var_p, 5), 5);
    cg_ir_stmt_t *stmt_three =
        assign(&env, var_ref(&env, var_q, 6), addr_of(&env, var_ref(&env, global_g, 6), 6), 6);
    CG_TEST_ASSERT(runner, stmt_one != NULL && stmt_two != NULL && stmt_three != NULL);
    cg_ir_stmt_t *body[3] = {stmt_one, stmt_two, stmt_three};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 4)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    CG_TEST_ASSERT(runner, solution->converged);

    size_t object_a = object_of(solution, var_a);
    size_t object_g = global_object_of(solution, global_g);
    const cg_pt_node_t *node_g = var_node(solution, global_g);
    const cg_pt_node_t *node_q = var_node(solution, var_q);
    CG_TEST_ASSERT(runner, object_a != CG_PT_NO_INDEX && object_g != CG_PT_NO_INDEX &&
                               node_g != NULL && node_q != NULL);

    const cg_pt_node_t *global_obj = &solution->nodes[object_g];
    CG_TEST_ASSERT(runner, global_obj->kind == CG_PT_NODE_OBJECT &&
                               global_obj->object_kind == CG_PT_OBJECT_GLOBAL &&
                               global_obj->variable == global_g && global_obj->name != NULL &&
                               strcmp(global_obj->name, "g") == 0);
    /* g = p carries a's target into the global. */
    CG_TEST_ASSERT(runner, points_to_only(node_g, object_a));
    /* q = &g points at the global's storage object. */
    CG_TEST_ASSERT(runner, points_to_only(node_q, object_g));

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* `*q = &b` stores into the pointee; `x = *q` loads it back. */
static int test_store_and_load_through_pointer(cg_test_runner_t *runner) {
    pt_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_b = add_local(&env, func, "b", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    cg_ir_variable_t *var_x = add_local(&env, func, "x", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_a != NULL && var_b != NULL && var_p != NULL &&
                               var_q != NULL && var_x != NULL);

    cg_ir_stmt_t *stmt_one =
        assign(&env, var_ref(&env, var_p, 3), addr_of(&env, var_ref(&env, var_a, 3), 3), 3);
    cg_ir_stmt_t *stmt_two = assign(&env, var_ref(&env, var_q, 4), var_ref(&env, var_p, 4), 4);
    cg_ir_stmt_t *stmt_three =
        assign(&env, cg_ir_expr_deref(env.module, var_ref(&env, var_q, 5), span_on_line(5)),
               addr_of(&env, var_ref(&env, var_b, 5), 5), 5);
    cg_ir_stmt_t *stmt_four =
        assign(&env, var_ref(&env, var_x, 6),
               cg_ir_expr_deref(env.module, var_ref(&env, var_q, 6), span_on_line(6)), 6);
    CG_TEST_ASSERT(runner,
                   stmt_one != NULL && stmt_two != NULL && stmt_three != NULL && stmt_four != NULL);
    cg_ir_stmt_t *body[4] = {stmt_one, stmt_two, stmt_three, stmt_four};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 4, 3)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    CG_TEST_ASSERT(runner, solution->constraint_count == 4);
    size_t object_a = object_of(solution, var_a);
    size_t object_b = object_of(solution, var_b);
    const cg_pt_node_t *node_x = var_node(solution, var_x);
    CG_TEST_ASSERT(runner,
                   object_a != CG_PT_NO_INDEX && object_b != CG_PT_NO_INDEX && node_x != NULL);
    /* The store through q lands in a's object contents; the load picks it up. */
    CG_TEST_ASSERT(runner, node_points_to(&solution->nodes[object_a], object_b));
    CG_TEST_ASSERT(runner, node_points_to(node_x, object_b));

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Call results are explicit, shared UNKNOWN objects (conservative aliasing). */
static int test_unknown_call_result(cg_test_runner_t *runner) {
    pt_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL && var_q != NULL);

    /* p = helper(); q = other(); — call results flow into the pointers. */
    cg_ir_expr_t *call_one = cg_ir_expr_call(
        env.module, cg_ir_expr_func_ref(env.module, "helper", NULL, span_on_line(3)), NULL, 0,
        span_on_line(3));
    cg_ir_stmt_t *assign_one = assign(&env, var_ref(&env, var_p, 3), call_one, 3);
    cg_ir_expr_t *call_two =
        cg_ir_expr_call(env.module, cg_ir_expr_func_ref(env.module, "other", NULL, span_on_line(4)),
                        NULL, 0, span_on_line(4));
    cg_ir_stmt_t *assign_two = assign(&env, var_ref(&env, var_q, 4), call_two, 4);
    CG_TEST_ASSERT(runner, call_one != NULL && assign_one != NULL && call_two != NULL &&
                               assign_two != NULL);
    cg_ir_stmt_t *body[2] = {assign_one, assign_two};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 3)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    CG_TEST_ASSERT(runner, solution->constraint_count == 2);
    const cg_pt_node_t *node_p = var_node(solution, var_p);
    const cg_pt_node_t *node_q = var_node(solution, var_q);
    CG_TEST_ASSERT(runner, node_p != NULL && node_q != NULL && node_p->point_to_count == 1 &&
                               node_q->point_to_count == 1);
    CG_TEST_ASSERT(runner, node_p->points_to[0] == node_q->points_to[0]);
    const cg_pt_node_t *unknown = &solution->nodes[node_p->points_to[0]];
    CG_TEST_ASSERT(runner, unknown->kind == CG_PT_NODE_OBJECT &&
                               unknown->object_kind == CG_PT_OBJECT_UNKNOWN &&
                               unknown->variable == NULL && unknown->name != NULL &&
                               strcmp(unknown->name, "unknown") == 0);
    CG_TEST_ASSERT(runner, cg_pt_may_alias(solution, var_p, var_q));

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Allocator calls in value position produce per-call-site heap objects
 * (resource modeling), so two allocations stay disjoint; other calls remain
 * unknown. */
static int test_allocator_call_heap_objects(cg_test_runner_t *runner) {
    pt_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL && var_q != NULL);

    cg_ir_expr_t *size_one = cg_ir_expr_const_int(env.module, 10, env.int_type, span_on_line(3));
    cg_ir_expr_t *args_one[1] = {size_one};
    cg_ir_expr_t *alloc_one =
        size_one != NULL
            ? cg_ir_expr_call(env.module,
                              cg_ir_expr_func_ref(env.module, "malloc", NULL, span_on_line(3)),
                              args_one, 1, span_on_line(3))
            : NULL;
    cg_ir_stmt_t *assign_one =
        alloc_one != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc_one, 3) : NULL;
    cg_ir_expr_t *size_two = cg_ir_expr_const_int(env.module, 20, env.int_type, span_on_line(4));
    cg_ir_expr_t *args_two[1] = {size_two};
    cg_ir_expr_t *alloc_two =
        size_two != NULL
            ? cg_ir_expr_call(env.module,
                              cg_ir_expr_func_ref(env.module, "malloc", NULL, span_on_line(4)),
                              args_two, 1, span_on_line(4))
            : NULL;
    cg_ir_stmt_t *assign_two =
        alloc_two != NULL ? assign(&env, var_ref(&env, var_q, 4), alloc_two, 4) : NULL;
    CG_TEST_ASSERT(runner, alloc_one != NULL && assign_one != NULL && alloc_two != NULL &&
                               assign_two != NULL);
    cg_ir_stmt_t *body[2] = {assign_one, assign_two};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 3)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    const cg_pt_node_t *node_p = var_node(solution, var_p);
    const cg_pt_node_t *node_q = var_node(solution, var_q);
    CG_TEST_ASSERT(runner, node_p != NULL && node_q != NULL && node_p->point_to_count == 1 &&
                               node_q->point_to_count == 1);
    /* The two allocation sites produce distinct heap objects. */
    CG_TEST_ASSERT(runner, node_p->points_to[0] != node_q->points_to[0]);
    const cg_pt_node_t *heap_p = &solution->nodes[node_p->points_to[0]];
    const cg_pt_node_t *heap_q = &solution->nodes[node_q->points_to[0]];
    CG_TEST_ASSERT(runner, heap_p->kind == CG_PT_NODE_OBJECT &&
                               heap_p->object_kind == CG_PT_OBJECT_HEAP &&
                               heap_p->allocation == alloc_one && heap_p->name != NULL &&
                               strcmp(heap_p->name, "malloc") == 0);
    CG_TEST_ASSERT(runner,
                   heap_q->object_kind == CG_PT_OBJECT_HEAP && heap_q->allocation == alloc_two);
    /* Disjoint points-to sets: no may-alias between the two pointers. */
    CG_TEST_ASSERT(runner, !cg_pt_may_alias(solution, var_p, var_q));

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* UNKNOWN expressions yield unknown objects; NULL yields no constraint. */
static int test_unknown_expression_and_null(cg_test_runner_t *runner) {
    pt_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL && var_q != NULL);

    cg_ir_expr_t *unknown_expr = cg_ir_expr_unknown(env.module, span_on_line(3));
    cg_ir_stmt_t *stmt_one = assign(&env, var_ref(&env, var_p, 3), unknown_expr, 3);
    cg_ir_expr_t *null_expr = cg_ir_expr_const_null(env.module, env.ptr_type, span_on_line(4));
    cg_ir_stmt_t *stmt_two = assign(&env, var_ref(&env, var_q, 4), null_expr, 4);
    CG_TEST_ASSERT(runner, unknown_expr != NULL && stmt_one != NULL && null_expr != NULL &&
                               stmt_two != NULL);
    cg_ir_stmt_t *body[2] = {stmt_one, stmt_two};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 3)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    CG_TEST_ASSERT(runner, solution->constraint_count == 1);
    const cg_pt_node_t *node_p = var_node(solution, var_p);
    const cg_pt_node_t *node_q = var_node(solution, var_q);
    CG_TEST_ASSERT(runner, node_p != NULL && node_q != NULL);
    CG_TEST_ASSERT(runner,
                   node_p->point_to_count == 1 &&
                       solution->nodes[node_p->points_to[0]].object_kind == CG_PT_OBJECT_UNKNOWN);
    CG_TEST_ASSERT(runner, node_q->point_to_count == 0 && node_q->points_to == NULL);

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Storing an unclassifiable value puts the unknown into the pointee. */
static int test_unknown_store_value(cg_test_runner_t *runner) {
    pt_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_a != NULL && var_p != NULL);

    cg_ir_stmt_t *stmt_one =
        assign(&env, var_ref(&env, var_p, 3), addr_of(&env, var_ref(&env, var_a, 3), 3), 3);
    cg_ir_stmt_t *stmt_two =
        assign(&env, cg_ir_expr_deref(env.module, var_ref(&env, var_p, 4), span_on_line(4)),
               cg_ir_expr_unknown(env.module, span_on_line(4)), 4);
    CG_TEST_ASSERT(runner, stmt_one != NULL && stmt_two != NULL);
    cg_ir_stmt_t *body[2] = {stmt_one, stmt_two};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 3)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    size_t object_a = object_of(solution, var_a);
    CG_TEST_ASSERT(runner, object_a != CG_PT_NO_INDEX);
    const cg_pt_node_t *node_obj = &solution->nodes[object_a];
    CG_TEST_ASSERT(runner,
                   node_obj->point_to_count == 1 && node_obj->points_to[0] != CG_PT_NO_INDEX &&
                       solution->nodes[node_obj->points_to[0]].object_kind == CG_PT_OBJECT_UNKNOWN);

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Declaration initializers constrain; non-pointer destinations are skipped. */
static int test_decl_initializer_and_params(cg_test_runner_t *runner) {
    pt_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *param = add_param(&env, func, "param", env.ptr_type, 2);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 3);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 3);
    cg_ir_variable_t *var_n = add_local(&env, func, "n", env.int_type, 3);
    CG_TEST_ASSERT(runner, func != NULL && param != NULL && var_a != NULL && var_q != NULL &&
                               var_n != NULL);

    cg_ir_expr_t *init_q = addr_of(&env, var_ref(&env, var_a, 4), 4);
    cg_ir_expr_t *init_n = cg_ir_expr_const_int(env.module, 5, env.int_type, span_on_line(4));
    CG_TEST_ASSERT(runner, init_q != NULL && init_n != NULL &&
                               cg_ir_variable_set_initializer(var_q, init_q) &&
                               cg_ir_variable_set_initializer(var_n, init_n));
    cg_ir_stmt_t *decl_q = cg_ir_stmt_decl(env.module, var_q, span_on_line(4));
    cg_ir_stmt_t *decl_n = cg_ir_stmt_decl(env.module, var_n, span_on_line(5));
    CG_TEST_ASSERT(runner, decl_q != NULL && decl_n != NULL);
    cg_ir_stmt_t *body[2] = {decl_q, decl_n};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 4)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    /* Only the pointer initializer produces a constraint; `n = 5` is skipped. */
    CG_TEST_ASSERT(runner, solution->constraint_count == 1);
    const cg_pt_node_t *node_param = var_node(solution, param);
    const cg_pt_node_t *node_q = var_node(solution, var_q);
    size_t object_a = object_of(solution, var_a);
    CG_TEST_ASSERT(runner, node_param != NULL && node_q != NULL && object_a != CG_PT_NO_INDEX);
    CG_TEST_ASSERT(runner, node_param->point_to_count == 0);
    CG_TEST_ASSERT(runner, points_to_only(node_q, object_a));

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Loops union the points-to sets; flow-insensitivity sees later stores. */
static int test_loop_and_flow_insensitivity(cg_test_runner_t *runner) {
    pt_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_c = add_local(&env, func, "c", env.int_type, 2);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_b = add_local(&env, func, "b", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_x = add_local(&env, func, "x", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_c != NULL && var_a != NULL && var_b != NULL &&
                               var_p != NULL && var_x != NULL);

    cg_ir_stmt_t *loop_one =
        assign(&env, var_ref(&env, var_p, 4), addr_of(&env, var_ref(&env, var_a, 4), 4), 4);
    cg_ir_stmt_t *loop_two =
        assign(&env, var_ref(&env, var_p, 5), addr_of(&env, var_ref(&env, var_b, 5), 5), 5);
    CG_TEST_ASSERT(runner, loop_one != NULL && loop_two != NULL);
    cg_ir_stmt_t *loop_body[2] = {loop_one, loop_two};
    cg_ir_stmt_t *body_block = block_of(&env, loop_body, 2, 4);
    cg_ir_stmt_t *loop =
        cg_ir_stmt_while(env.module, var_ref(&env, var_c, 3), body_block, span_on_line(3));
    /* Textually after the loop, but the load still sees the stores. */
    cg_ir_stmt_t *load_stmt =
        assign(&env, var_ref(&env, var_x, 7),
               cg_ir_expr_deref(env.module, var_ref(&env, var_p, 7), span_on_line(7)), 7);
    cg_ir_stmt_t *store_stmt =
        assign(&env, cg_ir_expr_deref(env.module, var_ref(&env, var_p, 8), span_on_line(8)),
               addr_of(&env, var_ref(&env, var_a, 8), 8), 8);
    CG_TEST_ASSERT(runner, loop != NULL && load_stmt != NULL && store_stmt != NULL);
    cg_ir_stmt_t *body[3] = {loop, load_stmt, store_stmt};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    size_t object_a = object_of(solution, var_a);
    size_t object_b = object_of(solution, var_b);
    const cg_pt_node_t *node_p = var_node(solution, var_p);
    const cg_pt_node_t *node_x = var_node(solution, var_x);
    CG_TEST_ASSERT(runner, object_a != CG_PT_NO_INDEX && object_b != CG_PT_NO_INDEX &&
                               node_p != NULL && node_x != NULL);
    CG_TEST_ASSERT(runner, node_p->point_to_count == 2 && node_points_to(node_p, object_a) &&
                               node_points_to(node_p, object_b));
    CG_TEST_ASSERT(runner, node_points_to(node_x, object_a));

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Casts are transparent; pointer arithmetic results are unknown. */
static int test_cast_and_pointer_arithmetic(cg_test_runner_t *runner) {
    pt_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_a != NULL && var_p != NULL && var_q != NULL);

    cg_ir_stmt_t *stmt_one =
        assign(&env, var_ref(&env, var_p, 3),
               cg_ir_expr_cast(env.module, env.ptr_type, addr_of(&env, var_ref(&env, var_a, 3), 3),
                               span_on_line(3)),
               3);
    cg_ir_expr_t *plus = cg_ir_expr_binary(
        env.module, CG_IR_BINOP_ADD, var_ref(&env, var_p, 4),
        cg_ir_expr_const_int(env.module, 1, env.int_type, span_on_line(4)), span_on_line(4));
    cg_ir_stmt_t *stmt_two = plus != NULL ? assign(&env, var_ref(&env, var_q, 4), plus, 4) : NULL;
    CG_TEST_ASSERT(runner, stmt_one != NULL && stmt_two != NULL);
    cg_ir_stmt_t *body[2] = {stmt_one, stmt_two};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 3)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    size_t object_a = object_of(solution, var_a);
    const cg_pt_node_t *node_p = var_node(solution, var_p);
    const cg_pt_node_t *node_q = var_node(solution, var_q);
    CG_TEST_ASSERT(runner, object_a != CG_PT_NO_INDEX && node_p != NULL && node_q != NULL);
    CG_TEST_ASSERT(runner, points_to_only(node_p, object_a));
    CG_TEST_ASSERT(runner,
                   node_q->point_to_count == 1 &&
                       solution->nodes[node_q->points_to[0]].object_kind == CG_PT_OBJECT_UNKNOWN);

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Pointer-based field/index forms fold into the pointed-to objects. */
static int test_field_and_index_forms(cg_test_runner_t *runner) {
    pt_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_field_t fields[1];
    memset(fields, 0, sizeof(fields));
    fields[0].name = "value";
    fields[0].type = env.ptr_type;
    fields[0].offset_bytes = 0;
    const cg_ir_type_t *struct_type =
        cg_ir_type_composite(env.module, CG_IR_TYPE_STRUCT, fields, 1);
    const cg_ir_type_t *struct_ptr =
        struct_type != NULL ? cg_ir_type_pointer(env.module, struct_type) : NULL;
    CG_TEST_ASSERT(runner, struct_type != NULL && struct_ptr != NULL);

    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_sv = add_local(&env, func, "sv", struct_type, 2);
    cg_ir_variable_t *var_pv = add_local(&env, func, "pv", struct_ptr, 2);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_b = add_local(&env, func, "b", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_x = add_local(&env, func, "x", env.ptr_type, 2);
    cg_ir_variable_t *var_y = add_local(&env, func, "y", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_sv != NULL && var_pv != NULL && var_a != NULL &&
                               var_b != NULL && var_p != NULL && var_x != NULL && var_y != NULL);

    cg_ir_stmt_t *stmt_one =
        assign(&env, var_ref(&env, var_pv, 3), addr_of(&env, var_ref(&env, var_sv, 3), 3), 3);
    cg_ir_stmt_t *stmt_two =
        assign(&env, var_ref(&env, var_p, 4), addr_of(&env, var_ref(&env, var_a, 4), 4), 4);
    cg_ir_stmt_t *stmt_three =
        assign(&env, cg_ir_expr_deref(env.module, var_ref(&env, var_p, 5), span_on_line(5)),
               addr_of(&env, var_ref(&env, var_b, 5), 5), 5);
    /* pv->f = &a;  (the IR field node sits on the dereferenced base) */
    cg_ir_expr_t *pv_deref =
        cg_ir_expr_deref(env.module, var_ref(&env, var_pv, 6), span_on_line(6));
    cg_ir_stmt_t *stmt_four =
        pv_deref != NULL ? assign(&env, cg_ir_expr_field(env.module, pv_deref, 0, span_on_line(6)),
                                  addr_of(&env, var_ref(&env, var_a, 6), 6), 6)
                         : NULL;
    /* x = pv->f; and y = p[0]; */
    cg_ir_expr_t *load_base =
        cg_ir_expr_deref(env.module, var_ref(&env, var_pv, 7), span_on_line(7));
    cg_ir_stmt_t *stmt_five =
        load_base != NULL ? assign(&env, var_ref(&env, var_x, 7),
                                   cg_ir_expr_field(env.module, load_base, 0, span_on_line(7)), 7)
                          : NULL;
    cg_ir_stmt_t *stmt_six =
        assign(&env, var_ref(&env, var_y, 8),
               cg_ir_expr_index(env.module, var_ref(&env, var_p, 8),
                                cg_ir_expr_const_int(env.module, 0, env.int_type, span_on_line(8)),
                                span_on_line(8)),
               8);
    CG_TEST_ASSERT(runner, stmt_one != NULL && stmt_two != NULL && stmt_three != NULL &&
                               stmt_four != NULL && stmt_five != NULL && stmt_six != NULL);
    cg_ir_stmt_t *body[6] = {stmt_one, stmt_two, stmt_three, stmt_four, stmt_five, stmt_six};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 6, 3)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    size_t object_a = object_of(solution, var_a);
    size_t object_b = object_of(solution, var_b);
    size_t object_sv = object_of(solution, var_sv);
    const cg_pt_node_t *node_x = var_node(solution, var_x);
    const cg_pt_node_t *node_y = var_node(solution, var_y);
    CG_TEST_ASSERT(runner, object_a != CG_PT_NO_INDEX && object_b != CG_PT_NO_INDEX &&
                               object_sv != CG_PT_NO_INDEX && node_x != NULL && node_y != NULL);
    /* The field load picks the stored value up through the field slot; the
     * index load stays coarse (array elements fold into the base object). */
    CG_TEST_ASSERT(runner, node_points_to(node_x, object_a));
    CG_TEST_ASSERT(runner, node_points_to(node_y, object_b));
    size_t field_slot = field_node_of(solution, object_sv, 0);
    CG_TEST_ASSERT(runner, field_slot != CG_PT_NO_INDEX);
    CG_TEST_ASSERT(runner, node_points_to(&solution->nodes[field_slot], object_a));
    /* The whole-object slot stays empty: the store went into the field slot. */
    CG_TEST_ASSERT(runner, solution->nodes[object_sv].point_to_count == 0);
    const cg_pt_node_t *field_node = &solution->nodes[field_slot];
    CG_TEST_ASSERT(runner, field_node->name != NULL && strcmp(field_node->name, "value") == 0);

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Stores through unresolvable pointer expressions are ignored. */
static int test_unresolvable_store_target(cg_test_runner_t *runner) {
    pt_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_a != NULL);

    cg_ir_expr_t *call =
        cg_ir_expr_call(env.module, cg_ir_expr_func_ref(env.module, "get", NULL, span_on_line(3)),
                        NULL, 0, span_on_line(3));
    cg_ir_stmt_t *stmt = call != NULL
                             ? assign(&env, cg_ir_expr_deref(env.module, call, span_on_line(3)),
                                      addr_of(&env, var_ref(&env, var_a, 3), 3), 3)
                             : NULL;
    CG_TEST_ASSERT(runner, stmt != NULL);
    cg_ir_stmt_t *body[1] = {stmt};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 1, 3)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    /* No constraint, but `&a` still registers a's stack object. */
    CG_TEST_ASSERT(runner, solution->constraint_count == 0);
    CG_TEST_ASSERT(runner, object_of(solution, var_a) != CG_PT_NO_INDEX);

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* --- Field sensitivity --- */

/* Two fields of one struct stay disjoint: the precision field sensitivity
 * adds over the coarse folding. */
static int test_field_sensitivity_distinct_fields(cg_test_runner_t *runner) {
    pt_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_field_t fields[2];
    memset(fields, 0, sizeof(fields));
    fields[0].name = "f";
    fields[0].type = env.ptr_type;
    fields[1].name = "g";
    fields[1].type = env.ptr_type;
    const cg_ir_type_t *struct_type =
        cg_ir_type_composite(env.module, CG_IR_TYPE_STRUCT, fields, 2);
    const cg_ir_type_t *struct_ptr =
        struct_type != NULL ? cg_ir_type_pointer(env.module, struct_type) : NULL;
    CG_TEST_ASSERT(runner, struct_type != NULL && struct_ptr != NULL);

    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_s = add_local(&env, func, "s", struct_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", struct_ptr, 2);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_b = add_local(&env, func, "b", env.int_type, 2);
    cg_ir_variable_t *var_x = add_local(&env, func, "x", env.ptr_type, 2);
    cg_ir_variable_t *var_y = add_local(&env, func, "y", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_s != NULL && var_p != NULL && var_a != NULL &&
                               var_b != NULL && var_x != NULL && var_y != NULL);

    /* p = &s; p->f = &a; p->g = &b; x = p->f; y = p->g; */
    cg_ir_expr_t *p_deref = cg_ir_expr_deref(env.module, var_ref(&env, var_p, 3), span_on_line(3));
    cg_ir_stmt_t *stmt_one =
        assign(&env, var_ref(&env, var_p, 3), addr_of(&env, var_ref(&env, var_s, 3), 3), 3);
    cg_ir_stmt_t *stmt_two =
        p_deref != NULL ? assign(&env, cg_ir_expr_field(env.module, p_deref, 0, span_on_line(4)),
                                 addr_of(&env, var_ref(&env, var_a, 4), 4), 4)
                        : NULL;
    cg_ir_expr_t *p_deref_g =
        cg_ir_expr_deref(env.module, var_ref(&env, var_p, 5), span_on_line(5));
    cg_ir_stmt_t *stmt_three =
        p_deref_g != NULL
            ? assign(&env, cg_ir_expr_field(env.module, p_deref_g, 1, span_on_line(5)),
                     addr_of(&env, var_ref(&env, var_b, 5), 5), 5)
            : NULL;
    cg_ir_expr_t *p_deref_x =
        cg_ir_expr_deref(env.module, var_ref(&env, var_p, 6), span_on_line(6));
    cg_ir_stmt_t *stmt_four =
        p_deref_x != NULL ? assign(&env, var_ref(&env, var_x, 6),
                                   cg_ir_expr_field(env.module, p_deref_x, 0, span_on_line(6)), 6)
                          : NULL;
    cg_ir_expr_t *p_deref_y =
        cg_ir_expr_deref(env.module, var_ref(&env, var_p, 7), span_on_line(7));
    cg_ir_stmt_t *stmt_five =
        p_deref_y != NULL ? assign(&env, var_ref(&env, var_y, 7),
                                   cg_ir_expr_field(env.module, p_deref_y, 1, span_on_line(7)), 7)
                          : NULL;
    CG_TEST_ASSERT(runner, stmt_one != NULL && stmt_two != NULL && stmt_three != NULL &&
                               stmt_four != NULL && stmt_five != NULL);
    cg_ir_stmt_t *body[5] = {stmt_one, stmt_two, stmt_three, stmt_four, stmt_five};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 5, 3)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    size_t object_s = object_of(solution, var_s);
    size_t object_a = object_of(solution, var_a);
    size_t object_b = object_of(solution, var_b);
    size_t slot_f = field_node_of(solution, object_s, 0);
    size_t slot_g = field_node_of(solution, object_s, 1);
    const cg_pt_node_t *node_x = var_node(solution, var_x);
    const cg_pt_node_t *node_y = var_node(solution, var_y);
    CG_TEST_ASSERT(runner, object_s != CG_PT_NO_INDEX && object_a != CG_PT_NO_INDEX &&
                               object_b != CG_PT_NO_INDEX && slot_f != CG_PT_NO_INDEX &&
                               slot_g != CG_PT_NO_INDEX && node_x != NULL && node_y != NULL);
    /* Each field slot holds exactly its own store; the loads read them back. */
    CG_TEST_ASSERT(runner, points_to_only(&solution->nodes[slot_f], object_a));
    CG_TEST_ASSERT(runner, points_to_only(&solution->nodes[slot_g], object_b));
    CG_TEST_ASSERT(runner, points_to_only(node_x, object_a));
    CG_TEST_ASSERT(runner, points_to_only(node_y, object_b));
    /* Distinct fields: no alias between the loads (coarse folding would
     * report may-alias here). */
    CG_TEST_ASSERT(runner, !cg_pt_may_alias(solution, var_x, var_y));

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Direct struct-variable fields (`s.f`) use the variable's stack object as
 * the fixed field base. */
static int test_direct_struct_field(cg_test_runner_t *runner) {
    pt_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_field_t fields[1];
    memset(fields, 0, sizeof(fields));
    fields[0].name = "f";
    fields[0].type = env.ptr_type;
    const cg_ir_type_t *struct_type =
        cg_ir_type_composite(env.module, CG_IR_TYPE_STRUCT, fields, 1);
    CG_TEST_ASSERT(runner, struct_type != NULL);

    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_s = add_local(&env, func, "s", struct_type, 2);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_x = add_local(&env, func, "x", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_s != NULL && var_a != NULL && var_x != NULL);

    /* s.f = &a; x = s.f;  (the IR field node sits on the variable ref) */
    cg_ir_stmt_t *stmt_one =
        assign(&env, cg_ir_expr_field(env.module, var_ref(&env, var_s, 3), 0, span_on_line(3)),
               addr_of(&env, var_ref(&env, var_a, 3), 3), 3);
    cg_ir_stmt_t *stmt_two =
        assign(&env, var_ref(&env, var_x, 4),
               cg_ir_expr_field(env.module, var_ref(&env, var_s, 4), 0, span_on_line(4)), 4);
    CG_TEST_ASSERT(runner, stmt_one != NULL && stmt_two != NULL);
    cg_ir_stmt_t *body[2] = {stmt_one, stmt_two};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 3)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    size_t object_s = object_of(solution, var_s);
    size_t object_a = object_of(solution, var_a);
    size_t slot = field_node_of(solution, object_s, 0);
    const cg_pt_node_t *node_x = var_node(solution, var_x);
    CG_TEST_ASSERT(runner, object_s != CG_PT_NO_INDEX && object_a != CG_PT_NO_INDEX &&
                               slot != CG_PT_NO_INDEX && node_x != NULL);
    CG_TEST_ASSERT(runner, points_to_only(&solution->nodes[slot], object_a));
    CG_TEST_ASSERT(runner, points_to_only(node_x, object_a));
    /* The fixed base is s's stack object; the slot borrows the field name. */
    const cg_pt_node_t *slot_node = &solution->nodes[slot];
    CG_TEST_ASSERT(runner, slot_node->field_base == object_s && slot_node->field_index == 0 &&
                               slot_node->name != NULL && strcmp(slot_node->name, "f") == 0);

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* `q = &s.f` yields the field slot; storing through q writes the slot and
 * loading `s.f` reads it back. */
static int test_field_address_of(cg_test_runner_t *runner) {
    pt_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_field_t fields[1];
    memset(fields, 0, sizeof(fields));
    fields[0].name = "f";
    fields[0].type = env.ptr_type;
    const cg_ir_type_t *struct_type =
        cg_ir_type_composite(env.module, CG_IR_TYPE_STRUCT, fields, 1);
    CG_TEST_ASSERT(runner, struct_type != NULL);

    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_s = add_local(&env, func, "s", struct_type, 2);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    cg_ir_variable_t *var_x = add_local(&env, func, "x", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_s != NULL && var_a != NULL && var_q != NULL &&
                               var_x != NULL);

    /* q = &s.f; *q = &a; x = s.f; */
    cg_ir_stmt_t *stmt_one = assign(
        &env, var_ref(&env, var_q, 3),
        addr_of(&env, cg_ir_expr_field(env.module, var_ref(&env, var_s, 3), 0, span_on_line(3)), 3),
        3);
    cg_ir_stmt_t *stmt_two =
        assign(&env, cg_ir_expr_deref(env.module, var_ref(&env, var_q, 4), span_on_line(4)),
               addr_of(&env, var_ref(&env, var_a, 4), 4), 4);
    cg_ir_stmt_t *stmt_three =
        assign(&env, var_ref(&env, var_x, 5),
               cg_ir_expr_field(env.module, var_ref(&env, var_s, 5), 0, span_on_line(5)), 5);
    CG_TEST_ASSERT(runner, stmt_one != NULL && stmt_two != NULL && stmt_three != NULL);
    cg_ir_stmt_t *body[3] = {stmt_one, stmt_two, stmt_three};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    size_t object_s = object_of(solution, var_s);
    size_t object_a = object_of(solution, var_a);
    size_t slot = field_node_of(solution, object_s, 0);
    const cg_pt_node_t *node_q = var_node(solution, var_q);
    const cg_pt_node_t *node_x = var_node(solution, var_x);
    CG_TEST_ASSERT(runner, object_s != CG_PT_NO_INDEX && object_a != CG_PT_NO_INDEX &&
                               slot != CG_PT_NO_INDEX && node_q != NULL && node_x != NULL);
    /* q points at the slot itself; the store through q fills it; the load
     * reads it back. */
    CG_TEST_ASSERT(runner, points_to_only(node_q, slot));
    CG_TEST_ASSERT(runner, points_to_only(&solution->nodes[slot], object_a));
    CG_TEST_ASSERT(runner, points_to_only(node_x, object_a));

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Nested field paths (`p->in.f`) fold coarsely into the base object: no
 * field slots are created for them. */
static int test_nested_field_coarse_fallback(cg_test_runner_t *runner) {
    pt_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_field_t inner_fields[1];
    memset(inner_fields, 0, sizeof(inner_fields));
    inner_fields[0].name = "f";
    inner_fields[0].type = env.ptr_type;
    const cg_ir_type_t *inner_type =
        cg_ir_type_composite(env.module, CG_IR_TYPE_STRUCT, inner_fields, 1);
    cg_ir_field_t outer_fields[1];
    memset(outer_fields, 0, sizeof(outer_fields));
    outer_fields[0].name = "in";
    outer_fields[0].type = inner_type;
    const cg_ir_type_t *outer_type =
        inner_type != NULL ? cg_ir_type_composite(env.module, CG_IR_TYPE_STRUCT, outer_fields, 1)
                           : NULL;
    const cg_ir_type_t *outer_ptr =
        outer_type != NULL ? cg_ir_type_pointer(env.module, outer_type) : NULL;
    CG_TEST_ASSERT(runner, inner_type != NULL && outer_type != NULL && outer_ptr != NULL);

    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_o = add_local(&env, func, "o", outer_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", outer_ptr, 2);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_o != NULL && var_p != NULL && var_a != NULL);

    /* p = &o; p->in.f = &a;  (a truly nested field path: the outer field's
     * base is itself a field access, which folds coarsely) */
    cg_ir_stmt_t *stmt_one =
        assign(&env, var_ref(&env, var_p, 3), addr_of(&env, var_ref(&env, var_o, 3), 3), 3);
    cg_ir_expr_t *p_deref = cg_ir_expr_deref(env.module, var_ref(&env, var_p, 4), span_on_line(4));
    cg_ir_expr_t *in_field =
        p_deref != NULL ? cg_ir_expr_field(env.module, p_deref, 0, span_on_line(4)) : NULL;
    cg_ir_expr_t *nested =
        in_field != NULL ? cg_ir_expr_field(env.module, in_field, 0, span_on_line(4)) : NULL;
    cg_ir_stmt_t *stmt_two =
        nested != NULL ? assign(&env, nested, addr_of(&env, var_ref(&env, var_a, 4), 4), 4) : NULL;
    CG_TEST_ASSERT(runner, stmt_one != NULL && stmt_two != NULL);
    cg_ir_stmt_t *body[2] = {stmt_one, stmt_two};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 3)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    size_t object_o = object_of(solution, var_o);
    size_t object_a = object_of(solution, var_a);
    CG_TEST_ASSERT(runner, object_o != CG_PT_NO_INDEX && object_a != CG_PT_NO_INDEX);
    /* The coarse store lands in the whole-object slot; no field slots exist. */
    CG_TEST_ASSERT(runner, node_points_to(&solution->nodes[object_o], object_a));
    CG_TEST_ASSERT(runner, field_node_count(solution) == 0);

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Field operations on a call-result pointer use the shared unknown object
 * as the field base. */
static int test_field_on_unknown_object(cg_test_runner_t *runner) {
    pt_env_t env;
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
    cg_ir_variable_t *var_q = add_local(&env, func, "q", struct_ptr, 2);
    cg_ir_variable_t *var_a = add_local(&env, func, "a", env.int_type, 2);
    cg_ir_variable_t *var_x = add_local(&env, func, "x", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_q != NULL && var_a != NULL && var_x != NULL);

    /* q = helper(); q->f = &a; x = q->f; */
    cg_ir_expr_t *call = cg_ir_expr_call(
        env.module, cg_ir_expr_func_ref(env.module, "helper", NULL, span_on_line(3)), NULL, 0,
        span_on_line(3));
    cg_ir_stmt_t *stmt_one = call != NULL ? assign(&env, var_ref(&env, var_q, 3), call, 3) : NULL;
    cg_ir_expr_t *q_deref = cg_ir_expr_deref(env.module, var_ref(&env, var_q, 4), span_on_line(4));
    cg_ir_stmt_t *stmt_two =
        q_deref != NULL ? assign(&env, cg_ir_expr_field(env.module, q_deref, 0, span_on_line(4)),
                                 addr_of(&env, var_ref(&env, var_a, 4), 4), 4)
                        : NULL;
    cg_ir_expr_t *q_deref_x =
        cg_ir_expr_deref(env.module, var_ref(&env, var_q, 5), span_on_line(5));
    cg_ir_stmt_t *stmt_three =
        q_deref_x != NULL ? assign(&env, var_ref(&env, var_x, 5),
                                   cg_ir_expr_field(env.module, q_deref_x, 0, span_on_line(5)), 5)
                          : NULL;
    CG_TEST_ASSERT(runner, stmt_one != NULL && stmt_two != NULL && stmt_three != NULL);
    cg_ir_stmt_t *body[3] = {stmt_one, stmt_two, stmt_three};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));

    cg_pt_solution_t *solution = cg_pt_solve(env.module, NULL);
    CG_TEST_ASSERT(runner, solution != NULL);
    const cg_pt_node_t *node_q = var_node(solution, var_q);
    CG_TEST_ASSERT(runner, node_q != NULL && node_q->point_to_count == 1);
    size_t unknown = node_q->points_to[0];
    size_t slot = field_node_of(solution, unknown, 0);
    size_t object_a = object_of(solution, var_a);
    const cg_pt_node_t *node_x = var_node(solution, var_x);
    CG_TEST_ASSERT(runner, solution->nodes[unknown].object_kind == CG_PT_OBJECT_UNKNOWN &&
                               slot != CG_PT_NO_INDEX && object_a != CG_PT_NO_INDEX &&
                               node_x != NULL);
    CG_TEST_ASSERT(runner, points_to_only(&solution->nodes[slot], object_a));
    CG_TEST_ASSERT(runner, points_to_only(node_x, object_a));

    cg_pt_solution_free(solution);
    env_free(&env);
    return 0;
}

/* --- Determinism --- */

/* Builds the shared sample module used by the determinism test:
 *
 *   void sample(int *ext) {
 *       int a = 1;
 *       int *p = &a;
 *       int *q;
 *       int *r = helper();
 *       q = p;
 *       *q = &a;
 *   }
 *   void other(void) { int *z = NULL; }
 */
static bool build_sample_module(cg_ir_module_t **out_module) {
    *out_module = NULL;
    cg_ir_module_t *module = cg_ir_module_new();
    if (module == NULL) {
        return false;
    }
    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    const cg_ir_type_t *ptr_type = int_type != NULL ? cg_ir_type_pointer(module, int_type) : NULL;
    const cg_ir_type_t *fn_type =
        int_type != NULL ? cg_ir_type_function(module, int_type, NULL, 0) : NULL;
    bool built_ok = int_type != NULL && ptr_type != NULL && fn_type != NULL;

    cg_ir_function_t *sample =
        built_ok ? cg_ir_function_new(module, "sample", fn_type, span_on_line(1)) : NULL;
    cg_ir_variable_t *param_ext =
        built_ok ? cg_ir_variable_new(module, "ext", ptr_type, span_on_line(2)) : NULL;
    cg_ir_variable_t *var_a =
        built_ok ? cg_ir_variable_new(module, "a", int_type, span_on_line(3)) : NULL;
    cg_ir_variable_t *var_p =
        built_ok ? cg_ir_variable_new(module, "p", ptr_type, span_on_line(4)) : NULL;
    cg_ir_variable_t *var_q =
        built_ok ? cg_ir_variable_new(module, "q", ptr_type, span_on_line(5)) : NULL;
    cg_ir_variable_t *var_r =
        built_ok ? cg_ir_variable_new(module, "r", ptr_type, span_on_line(6)) : NULL;
    built_ok = built_ok && sample != NULL && param_ext != NULL && var_a != NULL && var_p != NULL &&
               var_q != NULL && var_r != NULL;

    cg_ir_expr_t *init_a =
        built_ok ? cg_ir_expr_const_int(module, 1, int_type, span_on_line(3)) : NULL;
    cg_ir_expr_t *init_p =
        built_ok ? cg_ir_expr_addr_of(module, cg_ir_expr_var_ref(module, var_a, span_on_line(4)),
                                      span_on_line(4))
                 : NULL;
    cg_ir_expr_t *init_r =
        built_ok
            ? cg_ir_expr_call(module, cg_ir_expr_func_ref(module, "helper", NULL, span_on_line(6)),
                              NULL, 0, span_on_line(6))
            : NULL;
    built_ok = built_ok && init_a != NULL && init_p != NULL && init_r != NULL;
    if (built_ok) {
        built_ok =
            cg_ir_variable_set_initializer(var_a, init_a) &&
            cg_ir_variable_set_initializer(var_p, init_p) &&
            cg_ir_variable_set_initializer(var_r, init_r) &&
            cg_ir_function_add_param(sample, param_ext) &&
            cg_ir_function_add_local(sample, var_a) && cg_ir_function_add_local(sample, var_p) &&
            cg_ir_function_add_local(sample, var_q) && cg_ir_function_add_local(sample, var_r);
    }

    cg_ir_stmt_t *decl_a = built_ok ? cg_ir_stmt_decl(module, var_a, span_on_line(3)) : NULL;
    cg_ir_stmt_t *decl_p = built_ok ? cg_ir_stmt_decl(module, var_p, span_on_line(4)) : NULL;
    cg_ir_stmt_t *decl_q = built_ok ? cg_ir_stmt_decl(module, var_q, span_on_line(5)) : NULL;
    cg_ir_stmt_t *decl_r = built_ok ? cg_ir_stmt_decl(module, var_r, span_on_line(6)) : NULL;
    cg_ir_stmt_t *assign_q =
        built_ok
            ? cg_ir_stmt_assign(module, cg_ir_expr_var_ref(module, var_q, span_on_line(7)),
                                cg_ir_expr_var_ref(module, var_p, span_on_line(7)), span_on_line(7))
            : NULL;
    cg_ir_stmt_t *store_q =
        built_ok
            ? cg_ir_stmt_assign(
                  module,
                  cg_ir_expr_deref(module, cg_ir_expr_var_ref(module, var_q, span_on_line(8)),
                                   span_on_line(8)),
                  cg_ir_expr_addr_of(module, cg_ir_expr_var_ref(module, var_a, span_on_line(8)),
                                     span_on_line(8)),
                  span_on_line(8))
            : NULL;
    built_ok = built_ok && decl_a != NULL && decl_p != NULL && decl_q != NULL && decl_r != NULL &&
               assign_q != NULL && store_q != NULL;
    if (built_ok) {
        cg_ir_stmt_t *sample_body[6] = {decl_a, decl_p, decl_q, decl_r, assign_q, store_q};
        built_ok = cg_ir_function_set_body(
            sample, cg_ir_stmt_block(module, sample_body, 6, span_on_line(3)));
    }

    cg_ir_function_t *other =
        built_ok ? cg_ir_function_new(module, "other", fn_type, span_on_line(10)) : NULL;
    cg_ir_variable_t *var_z =
        built_ok ? cg_ir_variable_new(module, "z", ptr_type, span_on_line(11)) : NULL;
    cg_ir_stmt_t *null_assign =
        built_ok ? cg_ir_stmt_assign(module, cg_ir_expr_var_ref(module, var_z, span_on_line(12)),
                                     cg_ir_expr_const_null(module, ptr_type, span_on_line(12)),
                                     span_on_line(12))
                 : NULL;
    built_ok = built_ok && other != NULL && var_z != NULL && null_assign != NULL;
    if (built_ok) {
        cg_ir_stmt_t *other_body[1] = {null_assign};
        built_ok = cg_ir_function_add_local(other, var_z) &&
                   cg_ir_function_set_body(
                       other, cg_ir_stmt_block(module, other_body, 1, span_on_line(12)));
    }

    if (!built_ok) {
        cg_ir_module_free(module);
        return false;
    }
    *out_module = module;
    return true;
}

static bool node_matches(const cg_pt_node_t *left, const cg_pt_node_t *right, bool same_module) {
    if (left->kind != right->kind || left->object_kind != right->object_kind ||
        left->point_to_count != right->point_to_count || left->field_base != right->field_base ||
        left->field_index != right->field_index) {
        return false;
    }
    for (size_t idx = 0; idx < left->point_to_count; idx++) {
        if (left->points_to[idx] != right->points_to[idx]) {
            return false;
        }
    }
    if (same_module) {
        if (left->variable != right->variable || left->function != right->function ||
            left->name != right->name) {
            return false;
        }
        return true;
    }
    if ((left->variable == NULL) != (right->variable == NULL)) {
        return false;
    }
    if (left->name == NULL || right->name == NULL) {
        return left->name == right->name;
    }
    return strcmp(left->name, right->name) == 0;
}

static bool solutions_match(const cg_pt_solution_t *left, const cg_pt_solution_t *right,
                            bool same_module) {
    if (left->node_count != right->node_count ||
        left->constraint_count != right->constraint_count) {
        return false;
    }
    for (size_t idx = 0; idx < left->node_count; idx++) {
        if (!node_matches(&left->nodes[idx], &right->nodes[idx], same_module)) {
            return false;
        }
    }
    for (size_t idx = 0; idx < left->constraint_count; idx++) {
        const cg_pt_constraint_t *one = &left->constraints[idx];
        const cg_pt_constraint_t *two = &right->constraints[idx];
        if (one->kind != two->kind || one->value != two->value || one->left != two->left ||
            one->operand != two->operand || one->object != two->object ||
            one->field_index != two->field_index ||
            one->value_field_index != two->value_field_index ||
            one->site.begin.line != two->site.begin.line) {
            return false;
        }
    }
    return true;
}

static int test_determinism(cg_test_runner_t *runner) {
    cg_ir_module_t *module = NULL;
    CG_TEST_ASSERT(runner, build_sample_module(&module));
    cg_pt_solution_t *first = cg_pt_solve(module, NULL);
    CG_TEST_ASSERT(runner, first != NULL);
    /* Same module solved twice: identical results. */
    cg_pt_solution_t *second = cg_pt_solve(module, NULL);
    CG_TEST_ASSERT(runner, second != NULL);
    bool same_module_ok = solutions_match(first, second, true);

    /* Rebuilt equivalent module: identical structure and sets. */
    cg_ir_module_t *rebuilt = NULL;
    bool rebuilt_ok = build_sample_module(&rebuilt);
    cg_pt_solution_t *third = rebuilt_ok ? cg_pt_solve(rebuilt, NULL) : NULL;
    bool rebuilt_match = third != NULL && solutions_match(first, third, false);

    CG_TEST_ASSERT(runner, same_module_ok);
    CG_TEST_ASSERT(runner, rebuilt_match);
    CG_TEST_ASSERT(runner,
                   first->constraint_count > 0 && first->node_count > 0 && first->converged);

    cg_pt_solution_free(third);
    cg_pt_solution_free(second);
    cg_pt_solution_free(first);
    cg_ir_module_free(rebuilt);
    cg_ir_module_free(module);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0};
    CG_TEST_RUN(&runner, test_null_module_and_free_null);
    CG_TEST_RUN(&runner, test_empty_module);
    CG_TEST_RUN(&runner, test_address_of_and_copy_chain);
    CG_TEST_RUN(&runner, test_global_objects);
    CG_TEST_RUN(&runner, test_store_and_load_through_pointer);
    CG_TEST_RUN(&runner, test_unknown_call_result);
    CG_TEST_RUN(&runner, test_allocator_call_heap_objects);
    CG_TEST_RUN(&runner, test_unknown_expression_and_null);
    CG_TEST_RUN(&runner, test_unknown_store_value);
    CG_TEST_RUN(&runner, test_decl_initializer_and_params);
    CG_TEST_RUN(&runner, test_loop_and_flow_insensitivity);
    CG_TEST_RUN(&runner, test_cast_and_pointer_arithmetic);
    CG_TEST_RUN(&runner, test_field_and_index_forms);
    CG_TEST_RUN(&runner, test_unresolvable_store_target);
    CG_TEST_RUN(&runner, test_field_sensitivity_distinct_fields);
    CG_TEST_RUN(&runner, test_direct_struct_field);
    CG_TEST_RUN(&runner, test_field_address_of);
    CG_TEST_RUN(&runner, test_nested_field_coarse_fallback);
    CG_TEST_RUN(&runner, test_field_on_unknown_object);
    CG_TEST_RUN(&runner, test_determinism);

    (void)fprintf(stdout, "unit_pointsto: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}

// NOLINTEND(readability-function-cognitive-complexity)