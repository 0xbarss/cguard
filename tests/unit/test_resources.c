#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/config.h"
#include "cguard/contracts.h"
#include "cguard/ir.h"
#include "cguard/ownership.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Resource modeling tests over hand-built IR modules with per-function CFGs.
 * The contract under test is documented in cguard/ownership.h: recognized
 * allocation calls create resources, the flow engine resolves free/realloc
 * operations into ordered effects, and pointer-resource queries run over
 * points-to sets.
 *
 * Test bodies are flat, assert-dense sequences by design; the cognitive
 * complexity they carry comes from CG_TEST_ASSERT/CG_TEST_RUN expansions,
 * so the check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

/* Tests build at most a handful of functions; a fixed CFG array keeps the
 * environment stack-owned. */
#define RES_ENV_CFG_CAPACITY 4

typedef struct res_env {
    cg_ir_module_t *module;
    const cg_ir_type_t *int_type;
    const cg_ir_type_t *ptr_type;
    const cg_ir_type_t *pptr_type;
    const cg_ir_type_t *fn_type;
    /* One CFG per module function, indexed like the functions. */
    cg_cfg_t *cfgs[RES_ENV_CFG_CAPACITY];
    size_t cfg_count;
} res_env_t;

static cg_ir_span_t span_on_line(unsigned int line) {
    cg_ir_span_t span;
    memset(&span, 0, sizeof(span));
    span.begin.line = line;
    span.end.line = line;
    span.end.column = 1;
    return span;
}

static bool env_init(res_env_t *env) {
    memset(env, 0, sizeof(*env));
    env->module = cg_ir_module_new();
    if (env->module == NULL) {
        return false;
    }
    env->int_type = cg_ir_type_integer(env->module, 32, true);
    env->ptr_type = env->int_type != NULL ? cg_ir_type_pointer(env->module, env->int_type) : NULL;
    env->pptr_type = env->ptr_type != NULL ? cg_ir_type_pointer(env->module, env->ptr_type) : NULL;
    env->fn_type =
        env->int_type != NULL ? cg_ir_type_function(env->module, env->int_type, NULL, 0) : NULL;
    return env->ptr_type != NULL && env->pptr_type != NULL && env->fn_type != NULL;
}

/* Builds and stores the CFG for `func` (call after the body is set). */
static bool env_add_cfg(res_env_t *env, cg_ir_function_t *func) {
    if (env->cfg_count >= RES_ENV_CFG_CAPACITY) {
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
static const cg_cfg_t *const *env_cfg_view(const res_env_t *env) {
    return (const cg_cfg_t *const *)env->cfgs;
}

static void env_free(res_env_t *env) {
    for (size_t idx = 0; idx < env->cfg_count; idx++) {
        cg_cfg_free(env->cfgs[idx]);
        env->cfgs[idx] = NULL;
    }
    env->cfg_count = 0;
    cg_ir_module_free(env->module);
    env->module = NULL;
}

static cg_ir_function_t *add_function(res_env_t *env, const char *name, bool has_body) {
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

static cg_ir_variable_t *add_local(res_env_t *env, cg_ir_function_t *func, const char *name,
                                   const cg_ir_type_t *type, unsigned int line) {
    cg_ir_variable_t *var = cg_ir_variable_new(env->module, name, type, span_on_line(line));
    if (var == NULL || !cg_ir_function_add_local(func, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_variable_t *add_param(res_env_t *env, cg_ir_function_t *func, const char *name,
                                   const cg_ir_type_t *type, unsigned int line) {
    cg_ir_variable_t *var = cg_ir_variable_new(env->module, name, type, span_on_line(line));
    if (var == NULL || !cg_ir_function_add_param(func, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_expr_t *var_ref(res_env_t *env, const cg_ir_variable_t *var, unsigned int line) {
    return cg_ir_expr_var_ref(env->module, var, span_on_line(line));
}

static cg_ir_expr_t *addr_of(res_env_t *env, cg_ir_expr_t *operand, unsigned int line) {
    return cg_ir_expr_addr_of(env->module, operand, span_on_line(line));
}

static cg_ir_expr_t *deref(res_env_t *env, cg_ir_expr_t *operand, unsigned int line) {
    return cg_ir_expr_deref(env->module, operand, span_on_line(line));
}

static cg_ir_expr_t *int_const(res_env_t *env, int64_t value, unsigned int line) {
    return cg_ir_expr_const_int(env->module, value, env->int_type, span_on_line(line));
}

static cg_ir_expr_t *null_const(res_env_t *env, unsigned int line) {
    return cg_ir_expr_const_null(env->module, env->ptr_type, span_on_line(line));
}

static cg_ir_expr_t *call_fn(res_env_t *env, const char *name, cg_ir_expr_t *const *args,
                             size_t arg_count, unsigned int line) {
    cg_ir_expr_t *callee = cg_ir_expr_func_ref(env->module, name, NULL, span_on_line(line));
    if (callee == NULL) {
        return NULL;
    }
    return cg_ir_expr_call(env->module, callee, args, arg_count, span_on_line(line));
}

/* A one-argument allocation call (the size argument is a placeholder);
 * NULL when the IR builders fail. */
static cg_ir_expr_t *alloc_call(res_env_t *env, const char *name, unsigned int line) {
    cg_ir_expr_t *size = int_const(env, 10, line);
    if (size == NULL) {
        return NULL;
    }
    cg_ir_expr_t *args[1] = {size};
    return call_fn(env, name, args, 1, line);
}

/* `free(arg)` as an expression statement. */
static cg_ir_stmt_t *free_stmt(res_env_t *env, cg_ir_expr_t *arg, unsigned int line) {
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

static cg_ir_stmt_t *assign(res_env_t *env, cg_ir_expr_t *target, cg_ir_expr_t *value,
                            unsigned int line) {
    return cg_ir_stmt_assign(env->module, target, value, span_on_line(line));
}

static cg_ir_stmt_t *block_of(res_env_t *env, cg_ir_stmt_t *const *stmts, size_t count,
                              unsigned int line) {
    return cg_ir_stmt_block(env->module, stmts, count, span_on_line(line));
}

/* Declares and adds a local, optionally with an initializer; returns the
 * statement and reports the variable. */
static cg_ir_stmt_t *decl_stmt(res_env_t *env, cg_ir_function_t *func, const char *name,
                               const cg_ir_type_t *type, cg_ir_expr_t *initializer,
                               cg_ir_variable_t **var_out, unsigned int line) {
    cg_ir_variable_t *var = cg_ir_variable_new(env->module, name, type, span_on_line(line));
    if (var == NULL) {
        return NULL;
    }
    if (initializer != NULL && !cg_ir_variable_set_initializer(var, initializer)) {
        return NULL;
    }
    if (!cg_ir_function_add_local(func, var)) {
        return NULL;
    }
    *var_out = var;
    return cg_ir_stmt_decl(env->module, var, span_on_line(line));
}

static cg_pt_flow_solution_t *env_solve_flow(res_env_t *env) {
    return cg_pt_solve_flow(env->module, env_cfg_view(env), env->cfg_count, NULL);
}

/* The heap object node of a variable's points-to set when it holds exactly
 * one heap object; CG_PT_NO_INDEX otherwise. */
static size_t sole_heap_object(const cg_pt_flow_solution_t *solution, const cg_ir_variable_t *var) {
    const cg_pt_node_t *node = cg_pt_flow_find_variable_node(solution, var);
    if (node == NULL || node->point_to_count != 1) {
        return CG_PT_NO_INDEX;
    }
    const cg_pt_node_t *object = &solution->base.nodes[node->points_to[0]];
    return object->kind == CG_PT_NODE_OBJECT && object->object_kind == CG_PT_OBJECT_HEAP
               ? object->index
               : CG_PT_NO_INDEX;
}

/* --- Tests --- */

static int test_invalid_input(cg_test_runner_t *runner) {
    CG_TEST_ASSERT(runner, cg_resource_solve(NULL, NULL) == NULL);
    cg_resource_solution_free(NULL);
    CG_TEST_ASSERT(runner, cg_resource_at(NULL, 0) == NULL);
    CG_TEST_ASSERT(runner, cg_resource_state(NULL, 0) == CG_RESOURCE_STATE_UNKNOWN);
    CG_TEST_ASSERT(runner, cg_resource_variable_count(NULL, NULL) == 0);
    CG_TEST_ASSERT(runner, cg_resource_variable_at(NULL, NULL, 0) == NULL);

    res_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    CG_TEST_ASSERT(runner, func != NULL && env_add_cfg(&env, func));
    cg_pt_flow_solution_t *solution = env_solve_flow(&env);
    CG_TEST_ASSERT(runner, solution != NULL);
    cg_resource_solution_t *resources = cg_resource_solve(solution, NULL);
    CG_TEST_ASSERT(runner, resources != NULL && resources->converged &&
                               resources->module == env.module && resources->points_to == solution);
    /* Out-of-range identities report absence. */
    CG_TEST_ASSERT(runner, cg_resource_at(resources, 0) == NULL);
    CG_TEST_ASSERT(runner, cg_resource_state(resources, 0) == CG_RESOURCE_STATE_UNKNOWN);
    cg_resource_solution_free(resources);
    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

static int test_primitive_recognition(cg_test_runner_t *runner) {
    res_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_expr_t *args[1] = {int_const(&env, 10, 2)};
    CG_TEST_ASSERT(runner, args[0] != NULL);

    cg_resource_alloc_kind_t kind = CG_RESOURCE_ALLOC_MALLOC;
    cg_ir_expr_t *malloc_call = call_fn(&env, "malloc", args, 1, 3);
    cg_ir_expr_t *calloc_call = call_fn(&env, "calloc", args, 1, 4);
    cg_ir_expr_t *realloc_call = call_fn(&env, "realloc", args, 1, 5);
    cg_ir_expr_t *free_call = call_fn(&env, "free", args, 1, 6);
    cg_ir_expr_t *other_call = call_fn(&env, "produce", args, 1, 7);
    CG_TEST_ASSERT(runner, malloc_call != NULL && calloc_call != NULL && realloc_call != NULL &&
                               free_call != NULL && other_call != NULL);

    CG_TEST_ASSERT(runner, cg_resource_call_alloc_kind(malloc_call, &kind, NULL) &&
                               kind == CG_RESOURCE_ALLOC_MALLOC);
    CG_TEST_ASSERT(runner, cg_resource_call_alloc_kind(calloc_call, &kind, NULL) &&
                               kind == CG_RESOURCE_ALLOC_CALLOC);
    CG_TEST_ASSERT(runner, cg_resource_call_alloc_kind(realloc_call, &kind, NULL) &&
                               kind == CG_RESOURCE_ALLOC_REALLOC);
    CG_TEST_ASSERT(runner, !cg_resource_call_alloc_kind(free_call, &kind, NULL));
    CG_TEST_ASSERT(runner, !cg_resource_call_alloc_kind(other_call, &kind, NULL));
    CG_TEST_ASSERT(runner, cg_resource_call_is_release(free_call, NULL));
    CG_TEST_ASSERT(runner, !cg_resource_call_is_release(malloc_call, NULL));
    CG_TEST_ASSERT(runner, !cg_resource_call_is_release(other_call, NULL));

    /* Invalid input: NULL call, NULL kind, a non-call expression, and a
     * cast-wrapped callee (casts do not resolve). */
    CG_TEST_ASSERT(runner, !cg_resource_call_alloc_kind(NULL, &kind, NULL));
    CG_TEST_ASSERT(runner, !cg_resource_call_alloc_kind(malloc_call, NULL, NULL));
    CG_TEST_ASSERT(runner, !cg_resource_call_is_release(NULL, NULL));
    cg_ir_expr_t *var_only = var_ref(&env, NULL, 8);
    CG_TEST_ASSERT(runner, !cg_resource_call_alloc_kind(var_only, &kind, NULL));
    cg_ir_expr_t *cast_callee = cg_ir_expr_cast(
        env.module, env.ptr_type, cg_ir_expr_func_ref(env.module, "malloc", NULL, span_on_line(9)),
        span_on_line(9));
    cg_ir_expr_t *cast_call =
        cast_callee != NULL ? cg_ir_expr_call(env.module, cast_callee, args, 1, span_on_line(10))
                            : NULL;
    CG_TEST_ASSERT(runner, cast_call != NULL &&
                               !cg_resource_call_alloc_kind(cast_call, &kind, NULL) &&
                               !cg_resource_call_is_release(cast_call, NULL));

    env_free(&env);
    return 0;
}

/* Library models extend the recognized set: the owned-return contracts
 * (strdup, fopen) are allocators of the OTHER kind, the consumed-parameter
 * contract (fclose) is a release primitive, and the borrow-only models
 * (memcpy) stay neither. */
static int test_library_model_recognition(cg_test_runner_t *runner) {
    res_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_expr_t *args[1] = {int_const(&env, 10, 2)};
    CG_TEST_ASSERT(runner, args[0] != NULL);

    cg_resource_alloc_kind_t kind = CG_RESOURCE_ALLOC_MALLOC;
    cg_ir_expr_t *strdup_call = call_fn(&env, "strdup", args, 1, 3);
    cg_ir_expr_t *fopen_call = call_fn(&env, "fopen", args, 1, 4);
    cg_ir_expr_t *fclose_call = call_fn(&env, "fclose", args, 1, 5);
    cg_ir_expr_t *memcpy_call = call_fn(&env, "memcpy", args, 1, 6);
    cg_ir_expr_t *other_call = call_fn(&env, "produce", args, 1, 7);
    CG_TEST_ASSERT(runner, strdup_call != NULL && fopen_call != NULL && fclose_call != NULL &&
                               memcpy_call != NULL && other_call != NULL);

    CG_TEST_ASSERT(runner, cg_resource_call_alloc_kind(strdup_call, &kind, NULL) &&
                               kind == CG_RESOURCE_ALLOC_OTHER);
    CG_TEST_ASSERT(runner, cg_resource_call_alloc_kind(fopen_call, &kind, NULL) &&
                               kind == CG_RESOURCE_ALLOC_OTHER);
    CG_TEST_ASSERT(runner, !cg_resource_call_alloc_kind(fclose_call, &kind, NULL));
    CG_TEST_ASSERT(runner, !cg_resource_call_alloc_kind(memcpy_call, &kind, NULL));
    CG_TEST_ASSERT(runner, !cg_resource_call_alloc_kind(other_call, &kind, NULL));
    CG_TEST_ASSERT(runner, cg_resource_call_is_release(fclose_call, NULL));
    CG_TEST_ASSERT(runner, !cg_resource_call_is_release(strdup_call, NULL));
    CG_TEST_ASSERT(runner, !cg_resource_call_is_release(fopen_call, NULL));
    CG_TEST_ASSERT(runner, !cg_resource_call_is_release(memcpy_call, NULL));
    CG_TEST_ASSERT(runner, !cg_resource_call_is_release(other_call, NULL));

    env_free(&env);
    return 0;
}

/* A user contract registry extends the recognized set exactly like the
 * built-in models: a user owned-return contract is an allocator of the OTHER
 * kind, a user consumed-parameter contract is a release primitive, and a user
 * contract replaces the built-in library model of the same name. (The fixed
 * primitives malloc/calloc/realloc/free keep their dedicated recognition, so
 * the override is pinned on the non-fixed strdup model.) */
static int test_user_registry_recognition(cg_test_runner_t *runner) {
    res_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_expr_t *args[1] = {int_const(&env, 10, 2)};
    CG_TEST_ASSERT(runner, args[0] != NULL);

    cg_config_t *config = cg_config_parse_string("[functions.my_alloc]\n"
                                                 "return = \"owned\"\n"
                                                 "\n"
                                                 "[functions.my_free]\n"
                                                 "parameters = [\n"
                                                 "    { index = 0, behavior = \"consume\" }\n"
                                                 "]\n"
                                                 "\n"
                                                 "[functions.strdup]\n"
                                                 "return = \"borrowed\"\n",
                                                 NULL, NULL);
    CG_TEST_ASSERT(runner, config != NULL);
    cg_contract_registry_t *registry =
        config != NULL ? cg_contract_registry_from_config(config) : NULL;
    CG_TEST_ASSERT(runner, registry != NULL);

    cg_ir_expr_t *my_alloc_call = call_fn(&env, "my_alloc", args, 1, 3);
    cg_ir_expr_t *my_free_call = call_fn(&env, "my_free", args, 1, 4);
    cg_ir_expr_t *strdup_call = call_fn(&env, "strdup", args, 1, 5);
    cg_ir_expr_t *other_call = call_fn(&env, "produce", args, 1, 6);
    CG_TEST_ASSERT(runner, my_alloc_call != NULL && my_free_call != NULL && strdup_call != NULL &&
                               other_call != NULL);

    cg_resource_alloc_kind_t kind = CG_RESOURCE_ALLOC_MALLOC;
    /* The user owned-return contract is an allocator. */
    CG_TEST_ASSERT(runner, cg_resource_call_alloc_kind(my_alloc_call, &kind, registry) &&
                               kind == CG_RESOURCE_ALLOC_OTHER);
    /* The user consumed-parameter contract is a release primitive. */
    CG_TEST_ASSERT(runner, cg_resource_call_is_release(my_free_call, registry));
    CG_TEST_ASSERT(runner, !cg_resource_call_is_release(my_alloc_call, registry));
    /* The user contract replaces the built-in strdup model: strdup (borrowed
     * under the registry) is no longer an allocator. */
    CG_TEST_ASSERT(runner, !cg_resource_call_alloc_kind(strdup_call, &kind, registry));
    /* Without the registry the built-in strdup model still applies. */
    CG_TEST_ASSERT(runner, cg_resource_call_alloc_kind(strdup_call, &kind, NULL) &&
                               kind == CG_RESOURCE_ALLOC_OTHER);
    /* An uncontracted name stays unrecognized. */
    CG_TEST_ASSERT(runner, !cg_resource_call_alloc_kind(other_call, &kind, registry));
    CG_TEST_ASSERT(runner, !cg_resource_call_is_release(other_call, registry));

    cg_contract_registry_free(registry);
    cg_config_free(config);
    env_free(&env);
    return 0;
}

/* `p = malloc(10);` — one MALLOC resource in the initial state. */
static int test_malloc_resource(cg_test_runner_t *runner) {
    res_env_t env;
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

    cg_pt_flow_solution_t *solution = env_solve_flow(&env);
    CG_TEST_ASSERT(runner, solution != NULL);
    cg_resource_solution_t *resources = cg_resource_solve(solution, NULL);
    CG_TEST_ASSERT(runner, resources != NULL && resources->resource_count == 1);
    const cg_resource_t *resource = cg_resource_at(resources, 0);
    CG_TEST_ASSERT(runner, resource != NULL && resource->index == 0 &&
                               resource->alloc_kind == CG_RESOURCE_ALLOC_MALLOC &&
                               resource->state == CG_RESOURCE_STATE_OWNED &&
                               resource->call == alloc && resource->site.begin.line == 3);
    /* The resource's object is the allocation call's heap object. */
    size_t heap = sole_heap_object(solution, var_p);
    CG_TEST_ASSERT(runner, heap != CG_PT_NO_INDEX && resource->object_node == heap &&
                               solution->base.nodes[heap].object_kind == CG_PT_OBJECT_HEAP);
    /* The pointer maps to the resource. */
    CG_TEST_ASSERT(runner, cg_resource_variable_count(resources, var_p) == 1 &&
                               cg_resource_variable_at(resources, var_p, 0) == resource &&
                               cg_resource_variable_at(resources, var_p, 1) == NULL);
    CG_TEST_ASSERT(runner, cg_resource_state(resources, 0) == CG_RESOURCE_STATE_OWNED);

    cg_resource_solution_free(resources);
    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* Two allocation sites produce two distinct resources. */
static int test_distinct_resources(cg_test_runner_t *runner) {
    res_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL && var_q != NULL);

    cg_ir_expr_t *alloc_one = alloc_call(&env, "malloc", 3);
    cg_ir_expr_t *alloc_two = alloc_call(&env, "malloc", 4);
    cg_ir_stmt_t *stmt_one =
        alloc_one != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc_one, 3) : NULL;
    cg_ir_stmt_t *stmt_two =
        alloc_two != NULL ? assign(&env, var_ref(&env, var_q, 4), alloc_two, 4) : NULL;
    cg_ir_stmt_t *body[2] = {stmt_one, stmt_two};
    CG_TEST_ASSERT(runner, stmt_one != NULL && stmt_two != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution = env_solve_flow(&env);
    CG_TEST_ASSERT(runner, solution != NULL);
    cg_resource_solution_t *resources = cg_resource_solve(solution, NULL);
    CG_TEST_ASSERT(runner, resources != NULL && resources->resource_count == 2);
    const cg_resource_t *res_p = cg_resource_variable_at(resources, var_p, 0);
    const cg_resource_t *res_q = cg_resource_variable_at(resources, var_q, 0);
    CG_TEST_ASSERT(runner, res_p != NULL && res_q != NULL && res_p != res_q &&
                               res_p->object_node != res_q->object_node &&
                               cg_resource_variable_count(resources, var_p) == 1 &&
                               cg_resource_variable_count(resources, var_q) == 1);

    cg_resource_solution_free(resources);
    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* `p = calloc(1, 10);` — a CALLOC resource. */
static int test_calloc_resource(cg_test_runner_t *runner) {
    res_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "calloc", 3);
    cg_ir_stmt_t *stmt = alloc != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc, 3) : NULL;
    cg_ir_stmt_t *body[1] = {stmt};
    CG_TEST_ASSERT(runner,
                   stmt != NULL && cg_ir_function_set_body(func, block_of(&env, body, 1, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution = env_solve_flow(&env);
    CG_TEST_ASSERT(runner, solution != NULL);
    cg_resource_solution_t *resources = cg_resource_solve(solution, NULL);
    CG_TEST_ASSERT(runner,
                   resources != NULL && resources->resource_count == 1 &&
                       cg_resource_at(resources, 0)->alloc_kind == CG_RESOURCE_ALLOC_CALLOC &&
                       cg_resource_at(resources, 0)->state == CG_RESOURCE_STATE_OWNED);

    cg_resource_solution_free(resources);
    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* `p = malloc(10); free(p);` — the resource transitions to FREED. */
static int test_free_releases(cg_test_runner_t *runner) {
    res_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 3);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc, 3) : NULL;
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_p, 4), 4);
    cg_ir_stmt_t *body[2] = {stmt_alloc, stmt_free};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_free != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution = env_solve_flow(&env);
    CG_TEST_ASSERT(runner, solution != NULL);
    /* Exactly one effect: the free acts on the allocation's object. */
    CG_TEST_ASSERT(runner, solution->effect_count == 1 &&
                               solution->effects[0].kind == CG_PT_EFFECT_FREE &&
                               solution->effects[0].object == sole_heap_object(solution, var_p) &&
                               solution->effects[0].result_object == CG_PT_NO_INDEX);
    cg_resource_solution_t *resources = cg_resource_solve(solution, NULL);
    CG_TEST_ASSERT(runner, resources != NULL && resources->resource_count == 1 &&
                               cg_resource_state(resources, 0) == CG_RESOURCE_STATE_FREED);

    cg_resource_solution_free(resources);
    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* `p = malloc(10); free(p); p = malloc(20);` — only the first resource is
 * freed: the free acts on the state before the later assignment. */
static int test_free_ordering(cg_test_runner_t *runner) {
    res_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL);

    cg_ir_expr_t *alloc_one = alloc_call(&env, "malloc", 3);
    cg_ir_expr_t *alloc_two = alloc_call(&env, "malloc", 5);
    cg_ir_stmt_t *stmt_alloc_one =
        alloc_one != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc_one, 3) : NULL;
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_p, 4), 4);
    cg_ir_stmt_t *stmt_alloc_two =
        alloc_two != NULL ? assign(&env, var_ref(&env, var_p, 5), alloc_two, 5) : NULL;
    cg_ir_stmt_t *body[3] = {stmt_alloc_one, stmt_free, stmt_alloc_two};
    CG_TEST_ASSERT(runner, stmt_alloc_one != NULL && stmt_free != NULL && stmt_alloc_two != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution = env_solve_flow(&env);
    CG_TEST_ASSERT(runner, solution != NULL);
    CG_TEST_ASSERT(runner,
                   solution->effect_count == 1 && solution->effects[0].kind == CG_PT_EFFECT_FREE);
    cg_resource_solution_t *resources = cg_resource_solve(solution, NULL);
    CG_TEST_ASSERT(runner, resources != NULL && resources->resource_count == 2);
    /* Resource order follows heap-object node order: the first allocation
     * was created first. */
    CG_TEST_ASSERT(runner, cg_resource_state(resources, 0) == CG_RESOURCE_STATE_FREED &&
                               cg_resource_state(resources, 1) == CG_RESOURCE_STATE_OWNED);
    /* The pointer ends on the second (live) resource. */
    const cg_resource_t *res_end = cg_resource_variable_at(resources, var_p, 0);
    CG_TEST_ASSERT(runner, res_end != NULL && res_end->index == 1);

    cg_resource_solution_free(resources);
    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* `p = malloc(10); q = p; free(q);` — the alias releases the resource. */
static int test_alias_release(cg_test_runner_t *runner) {
    res_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL && var_q != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 3);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc, 3) : NULL;
    cg_ir_stmt_t *stmt_copy = assign(&env, var_ref(&env, var_q, 4), var_ref(&env, var_p, 4), 4);
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_q, 5), 5);
    cg_ir_stmt_t *body[3] = {stmt_alloc, stmt_copy, stmt_free};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_copy != NULL && stmt_free != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution = env_solve_flow(&env);
    CG_TEST_ASSERT(runner, solution != NULL);
    cg_resource_solution_t *resources = cg_resource_solve(solution, NULL);
    CG_TEST_ASSERT(runner, resources != NULL && resources->resource_count == 1 &&
                               cg_resource_state(resources, 0) == CG_RESOURCE_STATE_FREED);
    /* Both the original and the alias map to the released resource. */
    CG_TEST_ASSERT(runner, cg_resource_variable_count(resources, var_p) == 1 &&
                               cg_resource_variable_at(resources, var_p, 0) ==
                                   cg_resource_variable_at(resources, var_q, 0));

    cg_resource_solution_free(resources);
    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* `p = malloc(10); free(NULL);` — a NULL release is a valid no-op. */
static int test_free_null_noop(cg_test_runner_t *runner) {
    res_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 3);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc, 3) : NULL;
    cg_ir_stmt_t *stmt_free = free_stmt(&env, null_const(&env, 4), 4);
    cg_ir_stmt_t *body[2] = {stmt_alloc, stmt_free};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_free != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution = env_solve_flow(&env);
    CG_TEST_ASSERT(runner, solution != NULL);
    CG_TEST_ASSERT(runner, solution->effect_count == 0);
    cg_resource_solution_t *resources = cg_resource_solve(solution, NULL);
    CG_TEST_ASSERT(runner, resources != NULL && resources->resource_count == 1 &&
                               cg_resource_state(resources, 0) == CG_RESOURCE_STATE_OWNED);

    cg_resource_solution_free(resources);
    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* `int x; p = malloc(10); free(&x);` — releasing a non-allocation changes
 * no resource state (the effect still names the stack object). */
static int test_free_non_resource(cg_test_runner_t *runner) {
    res_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_x = NULL;
    cg_ir_variable_t *var_p = NULL;
    cg_ir_stmt_t *stmt_x = decl_stmt(&env, func, "x", env.int_type, NULL, &var_x, 2);
    CG_TEST_ASSERT(runner, stmt_x != NULL && var_x != NULL);
    var_p = add_local(&env, func, "p", env.ptr_type, 3);
    CG_TEST_ASSERT(runner, var_p != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 4);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 4), alloc, 4) : NULL;
    cg_ir_stmt_t *stmt_free = free_stmt(&env, addr_of(&env, var_ref(&env, var_x, 5), 5), 5);
    cg_ir_stmt_t *body[3] = {stmt_x, stmt_alloc, stmt_free};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_free != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution = env_solve_flow(&env);
    CG_TEST_ASSERT(runner, solution != NULL);
    /* The free names the stack object of x — not a resource. */
    CG_TEST_ASSERT(runner,
                   solution->effect_count == 1 && solution->effects[0].kind == CG_PT_EFFECT_FREE);
    cg_resource_solution_t *resources = cg_resource_solve(solution, NULL);
    CG_TEST_ASSERT(runner, resources != NULL && resources->resource_count == 1 &&
                               cg_resource_state(resources, 0) == CG_RESOURCE_STATE_OWNED &&
                               cg_resource_variable_count(resources, var_p) == 1);

    cg_resource_solution_free(resources);
    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* `void f(char *p) { free(p); }` + a malloc elsewhere — a release of a
 * value the analysis does not resolve transitions nothing (the parameters
 * start empty under no interprocedural flow). */
static int test_unknown_release(cg_test_runner_t *runner) {
    res_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func_f = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_param(&env, func_f, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func_f != NULL && var_p != NULL);
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_p, 3), 3);
    cg_ir_stmt_t *body_f[1] = {stmt_free};
    CG_TEST_ASSERT(runner, stmt_free != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func_f, block_of(&env, body_f, 1, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func_f));

    cg_ir_function_t *func_g = add_function(&env, "g", true);
    cg_ir_variable_t *var_q = add_local(&env, func_g, "q", env.ptr_type, 5);
    CG_TEST_ASSERT(runner, func_g != NULL && var_q != NULL);
    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 6);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_q, 6), alloc, 6) : NULL;
    cg_ir_stmt_t *body_g[1] = {stmt_alloc};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func_g, block_of(&env, body_g, 1, 6)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func_g));

    cg_pt_flow_solution_t *solution = env_solve_flow(&env);
    CG_TEST_ASSERT(runner, solution != NULL);
    /* The unresolved release produces no effect at all. */
    CG_TEST_ASSERT(runner, solution->effect_count == 0);
    cg_resource_solution_t *resources = cg_resource_solve(solution, NULL);
    CG_TEST_ASSERT(runner, resources != NULL && resources->resource_count == 1 &&
                               cg_resource_state(resources, 0) == CG_RESOURCE_STATE_OWNED &&
                               cg_resource_variable_count(resources, var_p) == 0 &&
                               cg_resource_variable_count(resources, var_q) == 1);

    cg_resource_solution_free(resources);
    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* `p = malloc(10); p = realloc(p, 20);` — the old resource moves to the
 * new allocation; the pointer ends on the new one. */
static int test_realloc_replaces(cg_test_runner_t *runner) {
    res_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 3);
    /* The realloc call takes the pointer as its first argument. */
    cg_ir_expr_t *realloc_arg = var_ref(&env, var_p, 4);
    cg_ir_expr_t *size = int_const(&env, 20, 4);
    cg_ir_expr_t *realloc_args[2] = {realloc_arg, size};
    CG_TEST_ASSERT(runner, size != NULL && realloc_arg != NULL);
    cg_ir_expr_t *realloc_call = call_fn(&env, "realloc", realloc_args, 2, 4);

    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc, 3) : NULL;
    cg_ir_stmt_t *stmt_realloc =
        realloc_call != NULL ? assign(&env, var_ref(&env, var_p, 4), realloc_call, 4) : NULL;
    cg_ir_stmt_t *body[2] = {stmt_alloc, stmt_realloc};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_realloc != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 2, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution = env_solve_flow(&env);
    CG_TEST_ASSERT(runner, solution != NULL);
    /* One replacement effect: the old object acts as replaced, and the
     * effect names the new allocation. */
    CG_TEST_ASSERT(runner, solution->effect_count == 1 &&
                               solution->effects[0].kind == CG_PT_EFFECT_REPLACE &&
                               solution->effects[0].result_object != CG_PT_NO_INDEX);
    cg_resource_solution_t *resources = cg_resource_solve(solution, NULL);
    CG_TEST_ASSERT(runner, resources != NULL && resources->resource_count == 2);
    CG_TEST_ASSERT(runner,
                   cg_resource_at(resources, 0)->alloc_kind == CG_RESOURCE_ALLOC_MALLOC &&
                       cg_resource_state(resources, 0) == CG_RESOURCE_STATE_MOVED &&
                       cg_resource_at(resources, 1)->alloc_kind == CG_RESOURCE_ALLOC_REALLOC &&
                       cg_resource_state(resources, 1) == CG_RESOURCE_STATE_OWNED);
    /* The pointer ends on the new resource. */
    const cg_resource_t *res_end = cg_resource_variable_at(resources, var_p, 0);
    CG_TEST_ASSERT(runner,
                   res_end != NULL && res_end->index == 1 &&
                       solution->effects[0].result_object == res_end->object_node &&
                       solution->effects[0].object == cg_resource_at(resources, 0)->object_node);

    cg_resource_solution_free(resources);
    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* `p = malloc(10); p = realloc(p, 20); free(p);` — the free acts on the
 * new allocation (the assignment replaced the pointer's value). */
static int test_realloc_then_free(cg_test_runner_t *runner) {
    res_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 3);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc, 3) : NULL;
    cg_ir_expr_t *realloc_arg = var_ref(&env, var_p, 4);
    cg_ir_expr_t *size = int_const(&env, 20, 4);
    cg_ir_expr_t *realloc_args[2] = {realloc_arg, size};
    cg_ir_expr_t *realloc_call =
        size != NULL && realloc_arg != NULL ? call_fn(&env, "realloc", realloc_args, 2, 4) : NULL;
    cg_ir_stmt_t *stmt_realloc =
        realloc_call != NULL ? assign(&env, var_ref(&env, var_p, 4), realloc_call, 4) : NULL;
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_p, 5), 5);
    cg_ir_stmt_t *body[3] = {stmt_alloc, stmt_realloc, stmt_free};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_realloc != NULL && stmt_free != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution = env_solve_flow(&env);
    CG_TEST_ASSERT(runner, solution != NULL);
    cg_resource_solution_t *resources = cg_resource_solve(solution, NULL);
    CG_TEST_ASSERT(runner, resources != NULL && resources->resource_count == 2 &&
                               cg_resource_state(resources, 0) == CG_RESOURCE_STATE_MOVED &&
                               cg_resource_state(resources, 1) == CG_RESOURCE_STATE_FREED);

    cg_resource_solution_free(resources);
    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* `p = malloc(10); q = p; r = malloc(20);` — the pointer-resource mapping
 * follows the points-to sets: p and q share the first resource, r has its
 * own; a variable outside the module maps to none. */
static int test_variable_mapping(cg_test_runner_t *runner) {
    res_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    cg_ir_variable_t *var_q = add_local(&env, func, "q", env.ptr_type, 2);
    cg_ir_variable_t *var_r = add_local(&env, func, "r", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_p != NULL && var_q != NULL && var_r != NULL);

    cg_ir_expr_t *alloc_one = alloc_call(&env, "malloc", 3);
    cg_ir_expr_t *alloc_two = alloc_call(&env, "malloc", 5);
    cg_ir_stmt_t *stmt_one =
        alloc_one != NULL ? assign(&env, var_ref(&env, var_p, 3), alloc_one, 3) : NULL;
    cg_ir_stmt_t *stmt_two = alloc_one != NULL
                                 ? assign(&env, var_ref(&env, var_q, 4), var_ref(&env, var_p, 4), 4)
                                 : NULL;
    cg_ir_stmt_t *stmt_three =
        alloc_two != NULL ? assign(&env, var_ref(&env, var_r, 5), alloc_two, 5) : NULL;
    cg_ir_stmt_t *body[3] = {stmt_one, stmt_two, stmt_three};
    CG_TEST_ASSERT(runner, stmt_one != NULL && stmt_two != NULL && stmt_three != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 3, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution = env_solve_flow(&env);
    CG_TEST_ASSERT(runner, solution != NULL);
    cg_resource_solution_t *resources = cg_resource_solve(solution, NULL);
    CG_TEST_ASSERT(runner, resources != NULL && resources->resource_count == 2);
    CG_TEST_ASSERT(runner, cg_resource_variable_count(resources, var_p) == 1 &&
                               cg_resource_variable_count(resources, var_q) == 1 &&
                               cg_resource_variable_count(resources, var_r) == 1);
    CG_TEST_ASSERT(runner, cg_resource_variable_at(resources, var_p, 0) ==
                                   cg_resource_variable_at(resources, var_q, 0) &&
                               cg_resource_variable_at(resources, var_p, 0) !=
                                   cg_resource_variable_at(resources, var_r, 0));
    /* A variable the module never analyzes maps to no resource. */
    cg_ir_variable_t *foreign =
        cg_ir_variable_new(env.module, "foreign", env.ptr_type, span_on_line(9));
    CG_TEST_ASSERT(runner, foreign != NULL && cg_resource_variable_count(resources, foreign) == 0 &&
                               cg_resource_variable_at(resources, foreign, 0) == NULL);

    cg_resource_solution_free(resources);
    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* `char **pp = &box; char *p = malloc(10); *pp = p; char *q = *pp;` — the
 * resource flows through the store and the load back out. */
static int test_load_flow(cg_test_runner_t *runner) {
    res_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_box = NULL;
    cg_ir_variable_t *var_pp = NULL;
    cg_ir_variable_t *var_p = NULL;
    cg_ir_variable_t *var_q = NULL;
    cg_ir_stmt_t *stmt_box = decl_stmt(&env, func, "box", env.ptr_type, NULL, &var_box, 2);
    cg_ir_expr_t *addr_box = var_box != NULL ? addr_of(&env, var_ref(&env, var_box, 3), 3) : NULL;
    cg_ir_stmt_t *stmt_pp =
        addr_box != NULL ? decl_stmt(&env, func, "pp", env.pptr_type, addr_box, &var_pp, 3) : NULL;
    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 4);
    cg_ir_stmt_t *stmt_p =
        alloc != NULL ? decl_stmt(&env, func, "p", env.ptr_type, alloc, &var_p, 4) : NULL;
    cg_ir_expr_t *store_target = var_pp != NULL ? deref(&env, var_ref(&env, var_pp, 5), 5) : NULL;
    cg_ir_stmt_t *stmt_store = store_target != NULL && var_p != NULL
                                   ? assign(&env, store_target, var_ref(&env, var_p, 5), 5)
                                   : NULL;
    cg_ir_expr_t *load = var_pp != NULL ? deref(&env, var_ref(&env, var_pp, 6), 6) : NULL;
    cg_ir_stmt_t *stmt_q =
        load != NULL ? decl_stmt(&env, func, "q", env.ptr_type, load, &var_q, 6) : NULL;
    cg_ir_stmt_t *body[5] = {stmt_box, stmt_pp, stmt_p, stmt_store, stmt_q};
    CG_TEST_ASSERT(runner, stmt_box != NULL && stmt_pp != NULL && stmt_p != NULL &&
                               stmt_store != NULL && stmt_q != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 5, 2)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution = env_solve_flow(&env);
    CG_TEST_ASSERT(runner, solution != NULL);
    cg_resource_solution_t *resources = cg_resource_solve(solution, NULL);
    CG_TEST_ASSERT(runner, resources != NULL && resources->resource_count == 1 &&
                               cg_resource_variable_count(resources, var_p) == 1 &&
                               cg_resource_variable_count(resources, var_q) == 1 &&
                               cg_resource_variable_at(resources, var_p, 0) ==
                                   cg_resource_variable_at(resources, var_q, 0) &&
                               cg_resource_state(resources, 0) == CG_RESOURCE_STATE_OWNED);

    cg_resource_solution_free(resources);
    cg_pt_flow_solution_free(solution);
    env_free(&env);
    return 0;
}

/* `while (c) { p = malloc(10); free(p); }` — the loop-body resource is
 * released on the path that runs the body (may semantics over merged
 * paths). */
static int test_loop_may_free(cg_test_runner_t *runner) {
    res_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func = add_function(&env, "f", true);
    cg_ir_variable_t *var_c = add_local(&env, func, "c", env.int_type, 2);
    cg_ir_variable_t *var_p = add_local(&env, func, "p", env.ptr_type, 2);
    CG_TEST_ASSERT(runner, func != NULL && var_c != NULL && var_p != NULL);

    cg_ir_expr_t *alloc = alloc_call(&env, "malloc", 4);
    cg_ir_stmt_t *stmt_alloc =
        alloc != NULL ? assign(&env, var_ref(&env, var_p, 4), alloc, 4) : NULL;
    cg_ir_stmt_t *stmt_free = free_stmt(&env, var_ref(&env, var_p, 5), 5);
    cg_ir_stmt_t *loop_body[2] = {stmt_alloc, stmt_free};
    CG_TEST_ASSERT(runner, stmt_alloc != NULL && stmt_free != NULL);
    cg_ir_stmt_t *while_stmt =
        var_c != NULL ? cg_ir_stmt_while(env.module, var_ref(&env, var_c, 3),
                                         block_of(&env, loop_body, 2, 4), span_on_line(3))
                      : NULL;
    cg_ir_stmt_t *body[1] = {while_stmt};
    CG_TEST_ASSERT(runner, while_stmt != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func, block_of(&env, body, 1, 3)));
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));

    cg_pt_flow_solution_t *solution = env_solve_flow(&env);
    CG_TEST_ASSERT(runner, solution != NULL);
    cg_resource_solution_t *resources = cg_resource_solve(solution, NULL);
    CG_TEST_ASSERT(runner, resources != NULL && resources->resource_count == 1 &&
                               cg_resource_state(resources, 0) == CG_RESOURCE_STATE_FREED);

    cg_resource_solution_free(resources);
    cg_pt_flow_solution_free(solution);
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
    cg_ir_expr_t *realloc_call =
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
    stmts[1] = realloc_call != NULL
                   ? cg_ir_stmt_assign(module, cg_ir_expr_var_ref(module, var_p, span_on_line(4)),
                                       realloc_call, span_on_line(4))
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

/* Repeated runs over equivalent modules produce identical resources and
 * effects. */
static int test_determinism(cg_test_runner_t *runner) {
    cg_ir_module_t *module_one = NULL;
    cg_cfg_t *cfg_one = NULL;
    cg_ir_module_t *module_two = NULL;
    cg_cfg_t *cfg_two = NULL;
    CG_TEST_ASSERT(runner, build_determinism_module(&module_one, &cfg_one));
    CG_TEST_ASSERT(runner, build_determinism_module(&module_two, &cfg_two));
    const cg_cfg_t *cfgs_one[1] = {cfg_one};
    const cg_cfg_t *cfgs_two[1] = {cfg_two};
    cg_pt_flow_solution_t *first = cg_pt_solve_flow(module_one, cfgs_one, 1, NULL);
    cg_pt_flow_solution_t *second = cg_pt_solve_flow(module_two, cfgs_two, 1, NULL);
    CG_TEST_ASSERT(runner, first != NULL && second != NULL && first->effect_count == 2);

    cg_resource_solution_t *resources_one = cg_resource_solve(first, NULL);
    cg_resource_solution_t *resources_two = cg_resource_solve(second, NULL);
    bool same = resources_one != NULL && resources_two != NULL &&
                resources_one->resource_count == resources_two->resource_count &&
                resources_one->resource_count == 2;
    for (size_t idx = 0; same && idx < resources_one->resource_count; idx++) {
        same =
            resources_one->resources[idx].state == resources_two->resources[idx].state &&
            resources_one->resources[idx].alloc_kind == resources_two->resources[idx].alloc_kind &&
            resources_one->resources[idx].object_node == resources_two->resources[idx].object_node;
    }
    /* Effects: kind, object, and result identity match across runs. */
    same = same && first->effect_count == second->effect_count;
    for (size_t idx = 0; same && idx < first->effect_count; idx++) {
        same = first->effects[idx].kind == second->effects[idx].kind &&
               first->effects[idx].object == second->effects[idx].object &&
               first->effects[idx].result_object == second->effects[idx].result_object &&
               first->effects[idx].site.begin.line == second->effects[idx].site.begin.line;
    }
    CG_TEST_ASSERT(runner, same);
    CG_TEST_ASSERT(runner, cg_resource_state(resources_one, 0) == CG_RESOURCE_STATE_MOVED &&
                               cg_resource_state(resources_one, 1) == CG_RESOURCE_STATE_FREED);

    cg_resource_solution_free(resources_two);
    cg_resource_solution_free(resources_one);
    cg_pt_flow_solution_free(second);
    cg_pt_flow_solution_free(first);
    cg_cfg_free(cfg_two);
    cg_ir_module_free(module_two);
    cg_cfg_free(cfg_one);
    cg_ir_module_free(module_one);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0};
    CG_TEST_RUN(&runner, test_invalid_input);
    CG_TEST_RUN(&runner, test_primitive_recognition);
    CG_TEST_RUN(&runner, test_library_model_recognition);
    CG_TEST_RUN(&runner, test_user_registry_recognition);
    CG_TEST_RUN(&runner, test_malloc_resource);
    CG_TEST_RUN(&runner, test_distinct_resources);
    CG_TEST_RUN(&runner, test_calloc_resource);
    CG_TEST_RUN(&runner, test_free_releases);
    CG_TEST_RUN(&runner, test_free_ordering);
    CG_TEST_RUN(&runner, test_alias_release);
    CG_TEST_RUN(&runner, test_free_null_noop);
    CG_TEST_RUN(&runner, test_free_non_resource);
    CG_TEST_RUN(&runner, test_unknown_release);
    CG_TEST_RUN(&runner, test_realloc_replaces);
    CG_TEST_RUN(&runner, test_realloc_then_free);
    CG_TEST_RUN(&runner, test_variable_mapping);
    CG_TEST_RUN(&runner, test_load_flow);
    CG_TEST_RUN(&runner, test_loop_may_free);
    CG_TEST_RUN(&runner, test_determinism);

    (void)fprintf(stdout, "unit_resource: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}

// NOLINTEND(readability-function-cognitive-complexity)