#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/config.h"
#include "cguard/contract_validation.h"
#include "cguard/contracts.h"
#include "cguard/ir.h"
#include "cguard/ownership.h"
#include "cguard/summaries.h"
#include "test_harness.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Contract-validation tests: user contracts cross-checked against the
 * behavior inferred from function bodies (the contract under test is
 * documented in cguard/contract_validation.h). Each test builds a hand-built
 * IR module with per-function CFGs, solves the analysis chain to get the
 * inferred summaries, loads a user-contract registry from a configuration
 * document, and validates. The checks pin the positive-contradiction kinds
 * (a borrowed parameter the body releases, a borrowed return the body returns
 * owned, a parameter index the function does not have), the no-conflict and
 * external-skip cases, the declaration arity-only path, the explanation
 * rendering, determinism, and invalid input.
 *
 * Test bodies are flat, assert-dense sequences by design; the cognitive
 * complexity they carry comes from CG_TEST_ASSERT/CG_TEST_RUN expansions,
 * so the check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

#define VAL_ENV_CFG_CAPACITY 8

typedef struct val_env {
    cg_ir_module_t *module;
    const cg_ir_type_t *int_type;
    const cg_ir_type_t *ptr_type;
    const cg_ir_type_t *fn_type;
    cg_cfg_t *cfgs[VAL_ENV_CFG_CAPACITY];
    size_t cfg_count;
    cg_pt_flow_solution_t *points_to;
    cg_resource_solution_t *resources;
    cg_sum_solution_t *summaries;
} val_env_t;

static cg_ir_span_t span_on_line(unsigned int line) {
    cg_ir_span_t span;
    memset(&span, 0, sizeof(span));
    span.begin.line = line;
    span.end.line = line;
    span.end.column = 1;
    return span;
}

static bool env_init(val_env_t *env) {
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

static bool env_add_cfg(val_env_t *env, cg_ir_function_t *func) {
    if (env->cfg_count >= VAL_ENV_CFG_CAPACITY) {
        return false;
    }
    cg_cfg_t *cfg = cg_cfg_build(func);
    if (cfg == NULL) {
        return false;
    }
    env->cfgs[env->cfg_count++] = cfg;
    return true;
}

static const cg_cfg_t *const *env_cfg_view(const val_env_t *env) {
    return (const cg_cfg_t *const *)env->cfgs;
}

static void env_free(val_env_t *env) {
    cg_sum_solution_free(env->summaries);
    env->summaries = NULL;
    cg_resource_solution_free(env->resources);
    env->resources = NULL;
    cg_pt_flow_solution_free(env->points_to);
    env->points_to = NULL;
    for (size_t idx = 0; idx < env->cfg_count; idx++) {
        cg_cfg_free(env->cfgs[idx]);
        env->cfgs[idx] = NULL;
    }
    env->cfg_count = 0;
    cg_ir_module_free(env->module);
    env->module = NULL;
}

/* Builds the analysis chain (flow points-to, resources, summaries). The
 * ownership inference is not needed by validation, so it is skipped. */
static bool env_solve(val_env_t *env) {
    env->points_to = cg_pt_solve_flow(env->module, env_cfg_view(env), env->cfg_count, NULL);
    if (env->points_to == NULL) {
        return false;
    }
    env->resources = cg_resource_solve(env->points_to, NULL);
    if (env->resources == NULL) {
        return false;
    }
    env->summaries =
        cg_sum_solve(env->module, env_cfg_view(env), env->cfg_count, env->resources, NULL);
    return env->summaries != NULL;
}

static cg_ir_function_t *add_function(val_env_t *env, const char *name, bool has_body) {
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

static cg_ir_variable_t *add_param(val_env_t *env, cg_ir_function_t *func, const char *name,
                                   unsigned int line) {
    cg_ir_variable_t *var =
        cg_ir_variable_new(env->module, name, env->ptr_type, span_on_line(line));
    if (var == NULL || !cg_ir_function_add_param(func, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_variable_t *add_local(val_env_t *env, cg_ir_function_t *func, const char *name,
                                   unsigned int line) {
    cg_ir_variable_t *var =
        cg_ir_variable_new(env->module, name, env->ptr_type, span_on_line(line));
    if (var == NULL || !cg_ir_function_add_local(func, var)) {
        return NULL;
    }
    return var;
}

static cg_ir_expr_t *var_ref(val_env_t *env, const cg_ir_variable_t *var, unsigned int line) {
    return cg_ir_expr_var_ref(env->module, var, span_on_line(line));
}

static cg_ir_expr_t *int_const(val_env_t *env, int64_t value, unsigned int line) {
    return cg_ir_expr_const_int(env->module, value, env->int_type, span_on_line(line));
}

static cg_ir_expr_t *call_fn(val_env_t *env, const char *name, cg_ir_expr_t *const *args,
                             size_t arg_count, unsigned int line) {
    cg_ir_expr_t *callee = cg_ir_expr_func_ref(env->module, name, NULL, span_on_line(line));
    if (callee == NULL) {
        return NULL;
    }
    return cg_ir_expr_call(env->module, callee, args, arg_count, span_on_line(line));
}

/* `free(arg);` as a statement. */
static cg_ir_stmt_t *free_stmt(val_env_t *env, cg_ir_expr_t *arg, unsigned int line) {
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

/* `return value;` as a statement. */
static cg_ir_stmt_t *return_stmt(val_env_t *env, cg_ir_expr_t *value, unsigned int line) {
    return cg_ir_stmt_return(env->module, value, span_on_line(line));
}

static cg_ir_stmt_t *block_of(val_env_t *env, cg_ir_stmt_t *const *stmts, size_t count,
                              unsigned int line) {
    return cg_ir_stmt_block(env->module, stmts, count, span_on_line(line));
}

/* Sets the function body from a statement list and stores its CFG. */
static bool finish_function(val_env_t *env, cg_ir_function_t *func, cg_ir_stmt_t *const *stmts,
                            size_t count, unsigned int line) {
    cg_ir_stmt_t *body = block_of(env, stmts, count, line);
    if (body == NULL || !cg_ir_function_set_body(func, body) || !env_add_cfg(env, func)) {
        return false;
    }
    return true;
}

/* Builds a registry from a configuration document; the document is freed
 * before the registry is returned (the registry owns its copies). */
static cg_contract_registry_t *registry_from_text(const char *text) {
    cg_config_t *config = cg_config_parse_string(text, NULL, NULL);
    if (config == NULL) {
        return NULL;
    }
    cg_contract_registry_t *registry = cg_contract_registry_from_config(config);
    cg_config_free(config);
    return registry;
}

/* --- Invalid input --- */

static int test_invalid_input(cg_test_runner_t *runner) {
    CG_TEST_ASSERT(runner, cg_contract_validate(NULL, NULL, NULL) == NULL);
    val_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    cg_contract_registry_t *registry = registry_from_text("[functions.f]\nreturn = \"owned\"\n");
    CG_TEST_ASSERT(runner, registry != NULL);
    /* A module with no functions still solves; summaries is non-NULL. */
    CG_TEST_ASSERT(runner, env_solve(&env));
    CG_TEST_ASSERT(runner, cg_contract_validate(NULL, env.summaries, registry) == NULL);
    cg_contract_validation_t *validation = cg_contract_validate(env.module, NULL, registry);
    CG_TEST_ASSERT(runner, validation == NULL);
    cg_contract_registry_free(registry);
    env_free(&env);
    return 0;
}

/* --- No registry / empty registry --- */

static int test_no_registry(cg_test_runner_t *runner) {
    val_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    cg_ir_function_t *func = add_function(&env, "consumer", true);
    cg_ir_variable_t *param = add_param(&env, func, "p", 2);
    cg_ir_stmt_t *stmts[1] = {free_stmt(&env, var_ref(&env, param, 3), 3)};
    CG_TEST_ASSERT(runner, finish_function(&env, func, stmts, 1, 4));
    CG_TEST_ASSERT(runner, env_solve(&env));
    cg_contract_validation_t *validation = cg_contract_validate(env.module, env.summaries, NULL);
    CG_TEST_ASSERT(runner, validation != NULL);
    CG_TEST_ASSERT(runner, validation->conflict_count == 0);
    cg_contract_validation_free(validation);
    env_free(&env);
    return 0;
}

/* --- Parameter release conflict --- */

static int test_param_release_conflict(cg_test_runner_t *runner) {
    val_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* consumer(void *p) { free(p); } — the body releases the parameter. */
    cg_ir_function_t *func = add_function(&env, "consumer", true);
    cg_ir_variable_t *param = add_param(&env, func, "p", 2);
    cg_ir_stmt_t *stmts[1] = {free_stmt(&env, var_ref(&env, param, 3), 3)};
    CG_TEST_ASSERT(runner, finish_function(&env, func, stmts, 1, 4));
    CG_TEST_ASSERT(runner, env_solve(&env));
    /* The summary must record the release for the conflict to fire. */
    CG_TEST_ASSERT(runner, cg_sum_param_releases(env.summaries, 0, 0));
    /* A contract declaring the parameter borrowed contradicts the body. */
    cg_contract_registry_t *registry = registry_from_text(
        "[functions.consumer]\nparameters = [\n{ index = 0, behavior = \"borrow\" }\n]\n");
    CG_TEST_ASSERT(runner, registry != NULL);
    CG_TEST_ASSERT(runner, registry->count == 1);
    cg_contract_validation_t *validation =
        cg_contract_validate(env.module, env.summaries, registry);
    CG_TEST_ASSERT(runner, validation != NULL);
    CG_TEST_ASSERT(runner, validation->conflict_count == 1);
    CG_TEST_ASSERT(runner, validation->conflicts[0].kind == CG_CONTRACT_CONFLICT_PARAM_RELEASE);
    CG_TEST_ASSERT(runner, validation->conflicts[0].function == 0);
    CG_TEST_ASSERT(runner, validation->conflicts[0].param == 0);
    cg_contract_validation_free(validation);
    cg_contract_registry_free(registry);
    env_free(&env);
    return 0;
}

/* --- No conflict when the contract matches the body --- */

static int test_no_conflict_when_consistent(cg_test_runner_t *runner) {
    val_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    cg_ir_function_t *func = add_function(&env, "consumer", true);
    cg_ir_variable_t *param = add_param(&env, func, "p", 2);
    cg_ir_stmt_t *stmts[1] = {free_stmt(&env, var_ref(&env, param, 3), 3)};
    CG_TEST_ASSERT(runner, finish_function(&env, func, stmts, 1, 4));
    CG_TEST_ASSERT(runner, env_solve(&env));
    /* A contract declaring the parameter consumed matches the body. */
    cg_contract_registry_t *registry = registry_from_text(
        "[functions.consumer]\nparameters = [\n{ index = 0, behavior = \"consume\" }\n]\n");
    CG_TEST_ASSERT(runner, registry != NULL);
    cg_contract_validation_t *validation =
        cg_contract_validate(env.module, env.summaries, registry);
    CG_TEST_ASSERT(runner, validation != NULL);
    CG_TEST_ASSERT(runner, validation->conflict_count == 0);
    cg_contract_validation_free(validation);
    cg_contract_registry_free(registry);
    env_free(&env);
    return 0;
}

/* --- Return owned conflict --- */

static int test_return_owned_conflict(cg_test_runner_t *runner) {
    val_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* make(void): r = malloc(10); return r; — the body returns owned. */
    cg_ir_function_t *func = add_function(&env, "make", true);
    cg_ir_variable_t *result = add_local(&env, func, "r", 2);
    cg_ir_expr_t *size = int_const(&env, 10, 3);
    cg_ir_expr_t *args[1] = {size};
    cg_ir_expr_t *malloc_call = call_fn(&env, "malloc", args, 1, 3);
    cg_ir_stmt_t *assign = NULL;
    if (result != NULL && malloc_call != NULL) {
        assign =
            cg_ir_stmt_assign(env.module, var_ref(&env, result, 4), malloc_call, span_on_line(4));
    }
    cg_ir_stmt_t *stmts[2] = {assign, return_stmt(&env, var_ref(&env, result, 5), 5)};
    CG_TEST_ASSERT(runner, result != NULL && malloc_call != NULL && assign != NULL);
    CG_TEST_ASSERT(runner, finish_function(&env, func, stmts, 2, 6));
    CG_TEST_ASSERT(runner, env_solve(&env));
    CG_TEST_ASSERT(runner, cg_sum_returns_owned(env.summaries, 0));
    /* A contract declaring a borrowed return contradicts the body. */
    cg_contract_registry_t *registry =
        registry_from_text("[functions.make]\nreturn = \"borrowed\"\n");
    CG_TEST_ASSERT(runner, registry != NULL);
    cg_contract_validation_t *validation =
        cg_contract_validate(env.module, env.summaries, registry);
    CG_TEST_ASSERT(runner, validation != NULL);
    CG_TEST_ASSERT(runner, validation->conflict_count == 1);
    CG_TEST_ASSERT(runner, validation->conflicts[0].kind == CG_CONTRACT_CONFLICT_RETURN_OWNED);
    CG_TEST_ASSERT(runner, validation->conflicts[0].param == CG_CONTRACT_NO_PARAM);
    cg_contract_validation_free(validation);
    cg_contract_registry_free(registry);
    env_free(&env);
    return 0;
}

/* --- Parameter index conflict --- */

static int test_param_index_conflict(cg_test_runner_t *runner) {
    val_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* one_param(void *a) { free(a); } — a single parameter. */
    cg_ir_function_t *func = add_function(&env, "one_param", true);
    cg_ir_variable_t *param = add_param(&env, func, "a", 2);
    cg_ir_stmt_t *stmts[1] = {free_stmt(&env, var_ref(&env, param, 3), 3)};
    CG_TEST_ASSERT(runner, finish_function(&env, func, stmts, 1, 4));
    CG_TEST_ASSERT(runner, env_solve(&env));
    /* A contract declaring parameter index 1 (the function has one). */
    cg_contract_registry_t *registry = registry_from_text(
        "[functions.one_param]\nparameters = [\n{ index = 1, behavior = \"consume\" }\n]\n");
    CG_TEST_ASSERT(runner, registry != NULL);
    cg_contract_validation_t *validation =
        cg_contract_validate(env.module, env.summaries, registry);
    CG_TEST_ASSERT(runner, validation != NULL);
    CG_TEST_ASSERT(runner, validation->conflict_count == 1);
    CG_TEST_ASSERT(runner, validation->conflicts[0].kind == CG_CONTRACT_CONFLICT_PARAM_INDEX);
    CG_TEST_ASSERT(runner, validation->conflicts[0].param == 1);
    cg_contract_validation_free(validation);
    cg_contract_registry_free(registry);
    env_free(&env);
    return 0;
}

/* --- External contract (no module function) produces nothing --- */

static int test_external_contract_no_conflict(cg_test_runner_t *runner) {
    val_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    cg_ir_function_t *func = add_function(&env, "consumer", true);
    cg_ir_variable_t *param = add_param(&env, func, "p", 2);
    cg_ir_stmt_t *stmts[1] = {free_stmt(&env, var_ref(&env, param, 3), 3)};
    CG_TEST_ASSERT(runner, finish_function(&env, func, stmts, 1, 4));
    CG_TEST_ASSERT(runner, env_solve(&env));
    /* A contract for a name the module does not define. */
    cg_contract_registry_t *registry =
        registry_from_text("[functions.external_thing]\nreturn = \"borrowed\"\nparameters = [\n{ "
                           "index = 5, behavior = \"consume\" }\n]\n");
    CG_TEST_ASSERT(runner, registry != NULL);
    cg_contract_validation_t *validation =
        cg_contract_validate(env.module, env.summaries, registry);
    CG_TEST_ASSERT(runner, validation != NULL);
    CG_TEST_ASSERT(runner, validation->conflict_count == 0);
    cg_contract_validation_free(validation);
    cg_contract_registry_free(registry);
    env_free(&env);
    return 0;
}

/* --- Declaration: arity check applies, body checks do not --- */

static int test_declaration_arity_only(cg_test_runner_t *runner) {
    val_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    /* A declaration without a body: void consumer(void *p); */
    cg_ir_function_t *func = add_function(&env, "consumer", false);
    add_param(&env, func, "p", 2);
    /* A declaration still needs a CFG slot; build an empty CFG over it. */
    CG_TEST_ASSERT(runner, env_add_cfg(&env, func));
    CG_TEST_ASSERT(runner, env_solve(&env));
    /* An out-of-range index conflicts even without a body. */
    cg_contract_registry_t *bad = registry_from_text(
        "[functions.consumer]\nparameters = [\n{ index = 3, behavior = \"consume\" }\n]\n");
    CG_TEST_ASSERT(runner, bad != NULL);
    cg_contract_validation_t *validation = cg_contract_validate(env.module, env.summaries, bad);
    CG_TEST_ASSERT(runner, validation != NULL);
    CG_TEST_ASSERT(runner, validation->conflict_count == 1);
    CG_TEST_ASSERT(runner, validation->conflicts[0].kind == CG_CONTRACT_CONFLICT_PARAM_INDEX);
    cg_contract_validation_free(validation);
    cg_contract_registry_free(bad);
    /* A valid index does not conflict (no body to contradict). */
    cg_contract_registry_t *good = registry_from_text(
        "[functions.consumer]\nparameters = [\n{ index = 0, behavior = \"consume\" }\n]\n");
    CG_TEST_ASSERT(runner, good != NULL);
    validation = cg_contract_validate(env.module, env.summaries, good);
    CG_TEST_ASSERT(runner, validation != NULL);
    CG_TEST_ASSERT(runner, validation->conflict_count == 0);
    cg_contract_validation_free(validation);
    cg_contract_registry_free(good);
    env_free(&env);
    return 0;
}

/* --- Explanation rendering --- */

static int test_explain(cg_test_runner_t *runner) {
    val_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    cg_ir_function_t *func = add_function(&env, "consumer", true);
    cg_ir_variable_t *param = add_param(&env, func, "buffer", 2);
    cg_ir_stmt_t *stmts[1] = {free_stmt(&env, var_ref(&env, param, 3), 3)};
    CG_TEST_ASSERT(runner, finish_function(&env, func, stmts, 1, 4));
    CG_TEST_ASSERT(runner, env_solve(&env));
    cg_contract_registry_t *registry = registry_from_text(
        "[functions.consumer]\nparameters = [\n{ index = 0, behavior = \"borrow\" }\n]\n");
    CG_TEST_ASSERT(runner, registry != NULL);
    cg_contract_validation_t *validation =
        cg_contract_validate(env.module, env.summaries, registry);
    CG_TEST_ASSERT(runner, validation != NULL);
    CG_TEST_ASSERT(runner, validation->conflict_count == 1);
    char *text = cg_contract_conflict_explain(validation, 0);
    CG_TEST_ASSERT(runner, text != NULL);
    CG_TEST_ASSERT_STR_CONTAINS(runner, text, "CGRD-CONTRACT-PARAM-RELEASE");
    CG_TEST_ASSERT_STR_CONTAINS(runner, text, "consumer");
    CG_TEST_ASSERT_STR_CONTAINS(runner, text, "buffer");
    CG_TEST_ASSERT_STR_CONTAINS(runner, text, "Suggested correction:");
    free(text);
    CG_TEST_ASSERT(runner, cg_contract_conflict_explain(validation, 1) == NULL);
    CG_TEST_ASSERT(runner, cg_contract_conflict_explain(NULL, 0) == NULL);
    cg_contract_validation_free(validation);
    cg_contract_registry_free(registry);
    env_free(&env);
    return 0;
}

/* --- Conflict identifiers --- */

static int test_conflict_ids(cg_test_runner_t *runner) {
    CG_TEST_ASSERT(runner, strcmp(cg_contract_conflict_id(CG_CONTRACT_CONFLICT_PARAM_RELEASE),
                                  "CGRD-CONTRACT-PARAM-RELEASE") == 0);
    CG_TEST_ASSERT(runner, strcmp(cg_contract_conflict_id(CG_CONTRACT_CONFLICT_RETURN_OWNED),
                                  "CGRD-CONTRACT-RETURN-OWNED") == 0);
    CG_TEST_ASSERT(runner, strcmp(cg_contract_conflict_id(CG_CONTRACT_CONFLICT_PARAM_INDEX),
                                  "CGRD-CONTRACT-PARAM-INDEX") == 0);
    /* An out-of-range kind value answers NULL: the test exists to exercise
     * the API contract for values outside the enumeration's range, so the
     * out-of-range cast is intentional. */
    int invalid_kind = 99;
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
    CG_TEST_ASSERT(runner,
                   cg_contract_conflict_id((cg_contract_conflict_kind_t)invalid_kind) == NULL);
    return 0;
}

/* --- Determinism: two validations produce identical conflicts --- */

static int test_determinism(cg_test_runner_t *runner) {
    val_env_t env;
    if (!env_init(&env)) {
        return 1;
    }
    cg_ir_function_t *func = add_function(&env, "consumer", true);
    cg_ir_variable_t *param = add_param(&env, func, "p", 2);
    cg_ir_stmt_t *stmts[1] = {free_stmt(&env, var_ref(&env, param, 3), 3)};
    CG_TEST_ASSERT(runner, finish_function(&env, func, stmts, 1, 4));
    CG_TEST_ASSERT(runner, env_solve(&env));
    cg_contract_registry_t *registry = registry_from_text(
        "[functions.consumer]\nparameters = [\n{ index = 0, behavior = \"borrow\" }\n]\n");
    CG_TEST_ASSERT(runner, registry != NULL);
    cg_contract_validation_t *first = cg_contract_validate(env.module, env.summaries, registry);
    cg_contract_validation_t *second = cg_contract_validate(env.module, env.summaries, registry);
    CG_TEST_ASSERT(runner, first != NULL && second != NULL);
    CG_TEST_ASSERT(runner, first->conflict_count == second->conflict_count);
    CG_TEST_ASSERT(runner, first->conflict_count == 1);
    CG_TEST_ASSERT(runner, first->conflicts[0].kind == second->conflicts[0].kind);
    CG_TEST_ASSERT(runner, first->conflicts[0].function == second->conflicts[0].function);
    CG_TEST_ASSERT(runner, first->conflicts[0].param == second->conflicts[0].param);
    cg_contract_validation_free(first);
    cg_contract_validation_free(second);
    cg_contract_registry_free(registry);
    env_free(&env);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};
    CG_TEST_RUN(&runner, test_invalid_input);
    CG_TEST_RUN(&runner, test_no_registry);
    CG_TEST_RUN(&runner, test_param_release_conflict);
    CG_TEST_RUN(&runner, test_no_conflict_when_consistent);
    CG_TEST_RUN(&runner, test_return_owned_conflict);
    CG_TEST_RUN(&runner, test_param_index_conflict);
    CG_TEST_RUN(&runner, test_external_contract_no_conflict);
    CG_TEST_RUN(&runner, test_declaration_arity_only);
    CG_TEST_RUN(&runner, test_explain);
    CG_TEST_RUN(&runner, test_conflict_ids);
    CG_TEST_RUN(&runner, test_determinism);
    printf("contract_validation: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}
// NOLINTEND(readability-function-cognitive-complexity)
