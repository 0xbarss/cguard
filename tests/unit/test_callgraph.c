#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/ir.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/*
 * Call graph tests over hand-built IR modules and their CFGs. The graph
 * contract under test is documented in cguard/analysis.h: one node per
 * module function, direct edges for calls that resolve inside the module,
 * deduplicated external nodes for unresolved names, and unresolved edges
 * for calls through anything other than a plain function reference.
 *
 * Test bodies are flat, assert-dense sequences by design; the cognitive
 * complexity they carry comes from CG_TEST_ASSERT/CG_TEST_RUN expansions,
 * so the check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

typedef struct cg_env {
    cg_ir_module_t *module;
    const cg_ir_type_t *int_type;
    const cg_ir_type_t *fn_type;
} cg_env_t;

static cg_ir_span_t span_on_line(unsigned int line) {
    cg_ir_span_t span;
    memset(&span, 0, sizeof(span));
    span.begin.line = line;
    span.end.line = line;
    span.end.column = 1;
    return span;
}

static bool env_init(cg_env_t *env) {
    memset(env, 0, sizeof(*env));
    env->module = cg_ir_module_new();
    if (env->module == NULL) {
        return false;
    }
    env->int_type = cg_ir_type_integer(env->module, 32, true);
    env->fn_type =
        env->int_type != NULL ? cg_ir_type_function(env->module, env->int_type, NULL, 0) : NULL;
    return env->fn_type != NULL;
}

static void env_free(cg_env_t *env) {
    cg_ir_module_free(env->module);
    env->module = NULL;
}

static cg_ir_function_t *add_function(cg_env_t *env, const char *name, bool has_body) {
    cg_ir_function_t *func = cg_ir_function_new(env->module, name, env->fn_type, span_on_line(1));
    if (func == NULL) {
        return NULL;
    }
    if (has_body) {
        cg_ir_stmt_t *empty[1] = {NULL};
        cg_ir_stmt_t *body = cg_ir_stmt_block(env->module, empty, 0, span_on_line(2));
        if (body == NULL || !cg_ir_function_set_body(func, body)) {
            return NULL;
        }
    }
    return func;
}

static cg_ir_expr_t *func_ref(cg_env_t *env, const char *name, unsigned int line) {
    return cg_ir_expr_func_ref(env->module, name, NULL, span_on_line(line));
}

static cg_ir_stmt_t *call_stmt(cg_env_t *env, cg_ir_expr_t *callee, cg_ir_expr_t *const *args,
                               size_t arg_count, unsigned int line) {
    cg_ir_expr_t *call = cg_ir_expr_call(env->module, callee, args, arg_count, span_on_line(line));
    if (call == NULL) {
        return NULL;
    }
    return cg_ir_stmt_expr(env->module, call, span_on_line(line));
}

static cg_ir_stmt_t *block_of(cg_env_t *env, cg_ir_stmt_t *const *stmts, size_t count,
                              unsigned int line) {
    return cg_ir_stmt_block(env->module, stmts, count, span_on_line(line));
}

static const cg_call_graph_node_t *find_node_by_name(const cg_call_graph_t *graph,
                                                     const char *name) {
    for (size_t idx = 0; idx < graph->node_count; idx++) {
        if (graph->nodes[idx].name != NULL && strcmp(graph->nodes[idx].name, name) == 0) {
            return &graph->nodes[idx];
        }
    }
    return NULL;
}

static int test_null_and_free_null(cg_test_runner_t *runner) {
    CG_TEST_ASSERT(runner, cg_call_graph_build(NULL, NULL, 0) == NULL);
    cg_call_graph_free(NULL);
    return 0;
}

static int test_empty_module(cg_test_runner_t *runner) {
    cg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_call_graph_t *graph = cg_call_graph_build(env.module, NULL, 0);
    CG_TEST_ASSERT(runner, graph != NULL);
    CG_TEST_ASSERT(runner, graph->node_count == 0 && graph->external_count == 0 &&
                               graph->unresolved_call_count == 0);
    cg_call_graph_free(graph);
    env_free(&env);
    return 0;
}

/* `void a(void) { b(); } void b(void) { a(); }` — mutual recursion. */
static int test_direct_and_recursive(cg_test_runner_t *runner) {
    cg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func_a = add_function(&env, "a", true);
    cg_ir_function_t *func_b = add_function(&env, "b", true);
    CG_TEST_ASSERT(runner, func_a != NULL && func_b != NULL);

    cg_ir_stmt_t *call_b = call_stmt(&env, func_ref(&env, "b", 3), NULL, 0, 3);
    cg_ir_stmt_t *call_a = call_stmt(&env, func_ref(&env, "a", 3), NULL, 0, 3);
    CG_TEST_ASSERT(runner, call_b != NULL && call_a != NULL);
    cg_ir_stmt_t *body_a[1] = {call_b};
    cg_ir_stmt_t *body_b[1] = {call_a};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func_a, block_of(&env, body_a, 1, 3)) &&
                               cg_ir_function_set_body(func_b, block_of(&env, body_b, 1, 3)));

    cg_cfg_t *cfg_a = cg_cfg_build(func_a);
    cg_cfg_t *cfg_b = cg_cfg_build(func_b);
    const cg_cfg_t *cfg_list[2] = {cfg_a, cfg_b};
    CG_TEST_ASSERT(runner, cfg_a != NULL && cfg_b != NULL);

    cg_call_graph_t *graph = cg_call_graph_build(env.module, cfg_list, 2);
    CG_TEST_ASSERT(runner, graph != NULL);
    CG_TEST_ASSERT(runner, graph->node_count == 2 && graph->external_count == 0 &&
                               graph->unresolved_call_count == 0);
    CG_TEST_ASSERT(runner, graph->nodes[0].function == func_a && graph->nodes[0].is_definition &&
                               graph->nodes[1].function == func_b && graph->nodes[1].is_definition);
    CG_TEST_ASSERT(runner, graph->nodes[0].edge_count == 1 &&
                               graph->nodes[0].edges[0].kind == CG_CALL_GRAPH_EDGE_DIRECT &&
                               graph->nodes[0].edges[0].target == 1 &&
                               graph->nodes[0].edges[0].site.begin.line == 3);
    /* Recursion: b calls back into a (self-targeting the other node). */
    CG_TEST_ASSERT(runner, graph->nodes[1].edge_count == 1 &&
                               graph->nodes[1].edges[0].kind == CG_CALL_GRAPH_EDGE_DIRECT &&
                               graph->nodes[1].edges[0].target == 0);

    cg_call_graph_free(graph);
    cg_cfg_free(cfg_a);
    cg_cfg_free(cfg_b);
    env_free(&env);
    return 0;
}

/* Two calls to the unknown name `puts` share one deduplicated external node. */
static int test_external_dedup(cg_test_runner_t *runner) {
    cg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func_a = add_function(&env, "a", true);
    CG_TEST_ASSERT(runner, func_a != NULL);

    cg_ir_stmt_t *call_one = call_stmt(&env, func_ref(&env, "puts", 3), NULL, 0, 3);
    cg_ir_stmt_t *call_two = call_stmt(&env, func_ref(&env, "puts", 4), NULL, 0, 4);
    CG_TEST_ASSERT(runner, call_one != NULL && call_two != NULL);
    cg_ir_stmt_t *body[2] = {call_one, call_two};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func_a, block_of(&env, body, 2, 3)));

    cg_cfg_t *cfg_a = cg_cfg_build(func_a);
    const cg_cfg_t *cfg_list[1] = {cfg_a};
    CG_TEST_ASSERT(runner, cfg_a != NULL);

    cg_call_graph_t *graph = cg_call_graph_build(env.module, cfg_list, 1);
    CG_TEST_ASSERT(runner, graph != NULL);
    CG_TEST_ASSERT(runner, graph->node_count == 2 && graph->external_count == 1 &&
                               graph->unresolved_call_count == 0);
    const cg_call_graph_node_t *external = find_node_by_name(graph, "puts");
    CG_TEST_ASSERT(runner, external != NULL && external->function == NULL &&
                               !external->is_definition && external->edge_count == 0);
    CG_TEST_ASSERT(runner, graph->nodes[0].edge_count == 2 &&
                               graph->nodes[0].edges[0].kind == CG_CALL_GRAPH_EDGE_EXTERNAL &&
                               graph->nodes[0].edges[0].target == external->index &&
                               graph->nodes[0].edges[1].target == external->index &&
                               graph->nodes[0].edges[1].site.begin.line == 4);

    cg_call_graph_free(graph);
    cg_cfg_free(cfg_a);
    env_free(&env);
    return 0;
}

/* A call through a local (function-pointer stand-in) stays unresolved. */
static int test_indirect_call(cg_test_runner_t *runner) {
    cg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func_a = add_function(&env, "a", true);
    cg_ir_variable_t *pointer_var =
        cg_ir_variable_new(env.module, "callback", env.int_type, span_on_line(2));
    CG_TEST_ASSERT(runner, func_a != NULL && pointer_var != NULL &&
                               cg_ir_function_add_local(func_a, pointer_var));

    cg_ir_expr_t *callee = cg_ir_expr_deref(
        env.module, cg_ir_expr_var_ref(env.module, pointer_var, span_on_line(3)), span_on_line(3));
    cg_ir_stmt_t *indirect_call = call_stmt(&env, callee, NULL, 0, 3);
    CG_TEST_ASSERT(runner, indirect_call != NULL);
    cg_ir_stmt_t *body[1] = {indirect_call};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func_a, block_of(&env, body, 1, 3)));

    cg_cfg_t *cfg_a = cg_cfg_build(func_a);
    const cg_cfg_t *cfg_list[1] = {cfg_a};
    CG_TEST_ASSERT(runner, cfg_a != NULL);

    cg_call_graph_t *graph = cg_call_graph_build(env.module, cfg_list, 1);
    CG_TEST_ASSERT(runner, graph != NULL);
    CG_TEST_ASSERT(runner, graph->node_count == 1 && graph->external_count == 0 &&
                               graph->unresolved_call_count == 1);
    CG_TEST_ASSERT(runner, graph->nodes[0].edge_count == 1 &&
                               graph->nodes[0].edges[0].kind == CG_CALL_GRAPH_EDGE_UNRESOLVED &&
                               graph->nodes[0].edges[0].target == CG_CALL_GRAPH_NO_NODE);

    cg_call_graph_free(graph);
    cg_cfg_free(cfg_a);
    env_free(&env);
    return 0;
}

/* Nested calls in arguments and conditions are all discovered. */
static int test_nested_calls(cg_test_runner_t *runner) {
    cg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func_a = add_function(&env, "a", true);
    add_function(&env, "b", true);
    add_function(&env, "c", true);
    CG_TEST_ASSERT(runner, func_a != NULL);

    /* b(c()); */
    cg_ir_expr_t *inner_callee = func_ref(&env, "c", 3);
    cg_ir_expr_t *inner_call = cg_ir_expr_call(env.module, inner_callee, NULL, 0, span_on_line(3));
    cg_ir_expr_t *outer_args[1] = {inner_call};
    cg_ir_stmt_t *nested = call_stmt(&env, func_ref(&env, "b", 3), outer_args, 1, 3);
    /* if (c()) { ... } — the condition call counts as a call site of a. */
    cg_ir_expr_t *cond_call =
        cg_ir_expr_call(env.module, func_ref(&env, "c", 4), NULL, 0, span_on_line(4));
    cg_ir_stmt_t *empty_branch[1] = {NULL};
    cg_ir_stmt_t *cond_stmt = cg_ir_stmt_if(
        env.module, cond_call, block_of(&env, empty_branch, 0, 5), NULL, span_on_line(4));
    CG_TEST_ASSERT(runner, nested != NULL && cond_call != NULL && cond_stmt != NULL);
    cg_ir_stmt_t *body[2] = {nested, cond_stmt};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func_a, block_of(&env, body, 2, 3)));

    cg_cfg_t *cfg_a = cg_cfg_build(func_a);
    const cg_cfg_t *cfg_list[1] = {cfg_a};
    CG_TEST_ASSERT(runner, cfg_a != NULL);

    cg_call_graph_t *graph = cg_call_graph_build(env.module, cfg_list, 1);
    CG_TEST_ASSERT(runner, graph != NULL);
    CG_TEST_ASSERT(runner, graph->node_count == 3 && graph->nodes[0].edge_count == 3);
    size_t direct_count = 0;
    size_t c_edges = 0;
    for (size_t idx = 0; idx < graph->nodes[0].edge_count; idx++) {
        const cg_call_graph_edge_t *edge = &graph->nodes[0].edges[idx];
        if (edge->kind == CG_CALL_GRAPH_EDGE_DIRECT) {
            direct_count++;
            if (edge->target == 2) {
                c_edges++;
            }
        }
    }
    CG_TEST_ASSERT(runner, direct_count == 3 && c_edges == 2);

    cg_call_graph_free(graph);
    cg_cfg_free(cfg_a);
    env_free(&env);
    return 0;
}

/* Calls to a module declaration resolve directly but carry no body. */
static int test_declaration_target(cg_test_runner_t *runner) {
    cg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func_a = add_function(&env, "a", true);
    cg_ir_function_t *decl = add_function(&env, "helper", false);
    CG_TEST_ASSERT(runner, func_a != NULL && decl != NULL && !decl->is_definition);

    cg_ir_stmt_t *call = call_stmt(&env, func_ref(&env, "helper", 3), NULL, 0, 3);
    CG_TEST_ASSERT(runner, call != NULL);
    cg_ir_stmt_t *body[1] = {call};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func_a, block_of(&env, body, 1, 3)));

    cg_cfg_t *cfg_a = cg_cfg_build(func_a);
    /* The declaration has no CFG: a NULL entry in the list. */
    const cg_cfg_t *cfg_list[2] = {cfg_a, NULL};
    CG_TEST_ASSERT(runner, cfg_a != NULL);

    cg_call_graph_t *graph = cg_call_graph_build(env.module, cfg_list, 2);
    CG_TEST_ASSERT(runner, graph != NULL);
    CG_TEST_ASSERT(runner, graph->node_count == 2 && graph->external_count == 0);
    CG_TEST_ASSERT(runner, graph->nodes[1].function == decl && !graph->nodes[1].is_definition &&
                               graph->nodes[1].edge_count == 0);
    CG_TEST_ASSERT(runner, graph->nodes[0].edge_count == 1 &&
                               graph->nodes[0].edges[0].kind == CG_CALL_GRAPH_EDGE_DIRECT &&
                               graph->nodes[0].edges[0].target == 1);

    cg_call_graph_free(graph);
    cg_cfg_free(cfg_a);
    env_free(&env);
    return 0;
}

/* Declaration initializers and unknown statements are handled explicitly. */
static int test_initializer_and_unknown(cg_test_runner_t *runner) {
    cg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_ir_function_t *func_a = add_function(&env, "a", true);
    add_function(&env, "b", true);
    CG_TEST_ASSERT(runner, func_a != NULL);

    cg_ir_expr_t *init_call =
        cg_ir_expr_call(env.module, func_ref(&env, "b", 3), NULL, 0, span_on_line(3));
    cg_ir_variable_t *initialized =
        cg_ir_variable_new(env.module, "value", env.int_type, span_on_line(3));
    CG_TEST_ASSERT(runner, init_call != NULL && initialized != NULL &&
                               cg_ir_variable_set_initializer(initialized, init_call) &&
                               cg_ir_function_add_local(func_a, initialized));
    cg_ir_stmt_t *decl_stmt = cg_ir_stmt_decl(env.module, initialized, span_on_line(3));
    cg_ir_stmt_t *unknown_stmt = cg_ir_stmt_unknown(env.module, span_on_line(4));
    CG_TEST_ASSERT(runner, decl_stmt != NULL && unknown_stmt != NULL);
    cg_ir_stmt_t *body[2] = {decl_stmt, unknown_stmt};
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(func_a, block_of(&env, body, 2, 3)));

    cg_cfg_t *cfg_a = cg_cfg_build(func_a);
    const cg_cfg_t *cfg_list[1] = {cfg_a};
    CG_TEST_ASSERT(runner, cfg_a != NULL);

    cg_call_graph_t *graph = cg_call_graph_build(env.module, cfg_list, 1);
    CG_TEST_ASSERT(runner, graph != NULL);
    /* The initializer call is visible; calls hidden in UNKNOWN are not. */
    CG_TEST_ASSERT(runner, graph->nodes[0].edge_count == 1 &&
                               graph->nodes[0].edges[0].kind == CG_CALL_GRAPH_EDGE_DIRECT &&
                               graph->nodes[0].edges[0].target == 1);

    cg_call_graph_free(graph);
    cg_cfg_free(cfg_a);
    env_free(&env);
    return 0;
}

static int test_invalid_cfg_ownership(cg_test_runner_t *runner) {
    cg_env_t env;
    CG_TEST_ASSERT(runner, env_init(&env));
    cg_env_t foreign;
    CG_TEST_ASSERT(runner, env_init(&foreign));
    cg_ir_function_t *func_a = add_function(&env, "a", true);
    cg_ir_function_t *func_x = add_function(&foreign, "x", true);
    CG_TEST_ASSERT(runner, func_a != NULL && func_x != NULL);

    cg_cfg_t *foreign_cfg = cg_cfg_build(func_x);
    CG_TEST_ASSERT(runner, foreign_cfg != NULL);
    /* A CFG from another module does not belong here. */
    const cg_cfg_t *foreign_list[1] = {foreign_cfg};
    CG_TEST_ASSERT(runner, cg_call_graph_build(env.module, foreign_list, 1) == NULL);

    /* The same CFG twice for one function is rejected. */
    cg_cfg_t *cfg_a = cg_cfg_build(func_a);
    const cg_cfg_t *duplicate_list[2] = {cfg_a, cfg_a};
    CG_TEST_ASSERT(runner, cfg_a != NULL);
    CG_TEST_ASSERT(runner, cg_call_graph_build(env.module, duplicate_list, 2) == NULL);

    cg_call_graph_free(NULL);
    cg_cfg_free(foreign_cfg);
    cg_cfg_free(cfg_a);
    env_free(&env);
    env_free(&foreign);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0};
    CG_TEST_RUN(&runner, test_null_and_free_null);
    CG_TEST_RUN(&runner, test_empty_module);
    CG_TEST_RUN(&runner, test_direct_and_recursive);
    CG_TEST_RUN(&runner, test_external_dedup);
    CG_TEST_RUN(&runner, test_indirect_call);
    CG_TEST_RUN(&runner, test_nested_calls);
    CG_TEST_RUN(&runner, test_declaration_target);
    CG_TEST_RUN(&runner, test_initializer_and_unknown);
    CG_TEST_RUN(&runner, test_invalid_cfg_ownership);

    (void)fprintf(stdout, "unit_callgraph: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}

// NOLINTEND(readability-function-cognitive-complexity)