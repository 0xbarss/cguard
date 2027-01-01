#include "cguard/analysis.h"
#include "cguard/ir.h"
#include "test_harness.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * Context-sensitivity evaluation benchmark.
 *
 * The points-to engine is per-function and context-insensitive: call sites
 * contribute no argument flow, so in the baseline solution a callee's
 * parameter holds no incoming object. This benchmark evaluates 1-call-site
 * context sensitivity prototyped via IR-level function cloning — no library
 * change; the prototype lives here, in the evaluation artifact.
 *
 * A synthetic module has a driver calling the callee `take` from K sites,
 * each passing a distinct value's address. Three views are built and solved
 * with the existing flow-insensitive engine:
 *
 *   baseline — the module as-is: per-function isolation leaves `take`'s
 *              parameter with no incoming object (0 interprocedural facts).
 *   merged   — a context-insensitive interprocedural approximation: one
 *              function whose entry bindings union every actual into the
 *              same parameter (the classic false-positive conflation — the
 *              parameter's set holds all K actuals).
 *   context  — one clone of the callee per call site (the clone driver below
 *              rebuilds the body with a variable map and prepends a single
 *              entry binding): each clone's parameter resolves to exactly
 *              its own actual (K facts, 0 conflation).
 *
 * The run prints the measured comparison (solve wall time, node/constraint
 * counts, interprocedural facts resolved, conflation) and asserts the
 * structural invariants — baseline emptiness, merged conflation, per-clone
 * separation, the driver's sanity bindings, determinism — without asserting
 * wall-clock bounds (those are measured, not gated).
 *
 * Prototype boundaries (documented, not modeled): the clone driver rebuilds
 * every statement and expression kind except switch (goto/label copy their
 * label); entry bindings may reference the caller's variables (the builder
 * keys nodes by variable, module-wide); the technique is demonstrated at
 * module scope — a library-level context-sensitive solver would need
 * call-graph-driven instantiation (deferred pending this measurement).
 *
 * Test bodies are flat, assert-dense sequences by design; the cognitive
 * complexity they carry comes from CG_TEST_ASSERT/CG_TEST_RUN expansions,
 * so the check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

#define BENCH_CONTEXT_COUNT 24
#define BENCH_CONTEXT_REPEATS 16

typedef struct context_env {
    cg_ir_module_t *module;
    const cg_ir_type_t *int_type;
    const cg_ir_type_t *ptr_type;
    const cg_ir_type_t *fn_type;   /* the driver: int(void) */
    const cg_ir_type_t *take_type; /* the callee: int(int *) */
    cg_ir_function_t *driver;
    /* Actual-argument pointers q0..q{K-1} and values v0..v{K-1} (driver). */
    cg_ir_variable_t **pointers;
    cg_ir_variable_t **values;
    cg_ir_function_t *take;
    cg_ir_variable_t *take_param;
    cg_ir_variable_t *take_sink;
} context_env_t;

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

/* Builds the module shared by all three views: the driver (K call sites,
 * each `q{i} = &v{i}; take(q{i});`) and the callee `take` (`sink = p;`).
 * When `merged` is set the driver calls `take_merged` and the callee is
 * built with the K entry bindings instead (the merged view's module). */
static bool build_context_module(context_env_t *env, bool merged) {
    memset(env, 0, sizeof(*env));
    env->module = cg_ir_module_new();
    if (env->module == NULL) {
        return false;
    }
    env->int_type = cg_ir_type_integer(env->module, 32, true);
    env->ptr_type = env->int_type != NULL ? cg_ir_type_pointer(env->module, env->int_type) : NULL;
    env->fn_type =
        env->int_type != NULL ? cg_ir_type_function(env->module, env->int_type, NULL, 0) : NULL;
    const cg_ir_type_t *take_params[1] = {env->ptr_type};
    env->take_type = env->int_type != NULL && env->ptr_type != NULL
                         ? cg_ir_type_function(env->module, env->int_type, take_params, 1)
                         : NULL;
    bool built_ok = env->ptr_type != NULL && env->fn_type != NULL && env->take_type != NULL;

    const char *callee_name = merged ? "take_merged" : "take";
    env->driver =
        built_ok ? cg_ir_function_new(env->module, "driver", env->fn_type, span_on_line(1)) : NULL;
    env->take = built_ok
                    ? cg_ir_function_new(env->module, callee_name, env->take_type, span_on_line(2))
                    : NULL;
    built_ok = built_ok && env->driver != NULL && env->take != NULL;

    env->pointers = (cg_ir_variable_t **)calloc(BENCH_CONTEXT_COUNT, sizeof(*env->pointers));
    env->values = (cg_ir_variable_t **)calloc(BENCH_CONTEXT_COUNT, sizeof(*env->values));
    built_ok = built_ok && env->pointers != NULL && env->values != NULL;
    for (size_t idx = 0; built_ok && idx < BENCH_CONTEXT_COUNT; idx++) {
        char name[24];
        (void)snprintf(name, sizeof(name), "q%zu", idx);
        env->pointers[idx] = cg_ir_variable_new(env->module, name, env->ptr_type, span_on_line(3));
        (void)snprintf(name, sizeof(name), "v%zu", idx);
        env->values[idx] = cg_ir_variable_new(env->module, name, env->int_type, span_on_line(3));
        built_ok = built_ok && env->pointers[idx] != NULL && env->values[idx] != NULL &&
                   cg_ir_function_add_local(env->driver, env->pointers[idx]) &&
                   cg_ir_function_add_local(env->driver, env->values[idx]);
    }

    env->take_param =
        built_ok ? cg_ir_variable_new(env->module, "p", env->ptr_type, span_on_line(4)) : NULL;
    env->take_sink =
        built_ok ? cg_ir_variable_new(env->module, "sink", env->ptr_type, span_on_line(4)) : NULL;
    built_ok = built_ok && env->take_param != NULL && env->take_sink != NULL;
    if (built_ok && (!cg_ir_function_add_param(env->take, env->take_param) ||
                     !cg_ir_function_add_local(env->take, env->take_sink))) {
        return false;
    }

    /* The driver body: the K call sites. */
    cg_ir_stmt_t **driver_stmts =
        (cg_ir_stmt_t **)calloc((size_t)2 * BENCH_CONTEXT_COUNT, sizeof(*driver_stmts));
    built_ok = built_ok && driver_stmts != NULL;
    size_t driver_count = 0;
    for (size_t idx = 0; built_ok && idx < BENCH_CONTEXT_COUNT; idx++) {
        cg_ir_expr_t *target = cg_ir_expr_var_ref(env->module, env->pointers[idx], span_on_line(5));
        cg_ir_expr_t *value = cg_ir_expr_addr_of(
            env->module, cg_ir_expr_var_ref(env->module, env->values[idx], span_on_line(5)),
            span_on_line(5));
        driver_stmts[driver_count] =
            target != NULL && value != NULL
                ? cg_ir_stmt_assign(env->module, target, value, span_on_line(5))
                : NULL;
        built_ok = built_ok && driver_stmts[driver_count] != NULL;
        driver_count++;

        cg_ir_expr_t *callee =
            cg_ir_expr_func_ref(env->module, callee_name, env->take_type, span_on_line(6));
        cg_ir_expr_t *call_args[1] = {
            env->pointers[idx] != NULL
                ? cg_ir_expr_var_ref(env->module, env->pointers[idx], span_on_line(6))
                : NULL,
        };
        cg_ir_expr_t *call =
            callee != NULL && call_args[0] != NULL
                ? cg_ir_expr_call(env->module, callee, call_args, 1, span_on_line(6))
                : NULL;
        driver_stmts[driver_count] =
            call != NULL ? cg_ir_stmt_expr(env->module, call, span_on_line(6)) : NULL;
        built_ok = built_ok && driver_stmts[driver_count] != NULL;
        driver_count++;
    }
    cg_ir_stmt_t *driver_body =
        built_ok ? cg_ir_stmt_block(env->module, driver_stmts, driver_count, span_on_line(5))
                 : NULL;
    built_ok = built_ok && driver_body != NULL && cg_ir_function_set_body(env->driver, driver_body);
    free((void *)driver_stmts);

    /* The callee body: `sink = p;` — or, in the merged view, the K entry
     * bindings first (the context-insensitive union of every actual). */
    size_t callee_capacity = BENCH_CONTEXT_COUNT + 1;
    cg_ir_stmt_t **callee_stmts = (cg_ir_stmt_t **)calloc(callee_capacity, sizeof(*callee_stmts));
    built_ok = built_ok && callee_stmts != NULL;
    size_t callee_count = 0;
    if (built_ok && merged) {
        for (size_t idx = 0; idx < BENCH_CONTEXT_COUNT; idx++) {
            cg_ir_expr_t *target =
                cg_ir_expr_var_ref(env->module, env->take_param, span_on_line(7));
            cg_ir_expr_t *value =
                env->pointers[idx] != NULL
                    ? cg_ir_expr_var_ref(env->module, env->pointers[idx], span_on_line(7))
                    : NULL;
            callee_stmts[callee_count] =
                target != NULL && value != NULL
                    ? cg_ir_stmt_assign(env->module, target, value, span_on_line(7))
                    : NULL;
            built_ok = built_ok && callee_stmts[callee_count] != NULL;
            callee_count++;
        }
    }
    cg_ir_expr_t *sink_target =
        built_ok ? cg_ir_expr_var_ref(env->module, env->take_sink, span_on_line(8)) : NULL;
    cg_ir_expr_t *sink_value =
        built_ok ? cg_ir_expr_var_ref(env->module, env->take_param, span_on_line(8)) : NULL;
    callee_stmts[callee_count] =
        sink_target != NULL && sink_value != NULL
            ? cg_ir_stmt_assign(env->module, sink_target, sink_value, span_on_line(8))
            : NULL;
    built_ok = built_ok && callee_stmts[callee_count] != NULL;
    callee_count++;
    cg_ir_stmt_t *take_body =
        built_ok ? cg_ir_stmt_block(env->module, callee_stmts, callee_count, span_on_line(7))
                 : NULL;
    built_ok = built_ok && take_body != NULL && cg_ir_function_set_body(env->take, take_body);
    free((void *)callee_stmts);
    return built_ok;
}

static void context_env_free(context_env_t *env) {
    free((void *)env->pointers);
    free((void *)env->values);
    cg_ir_module_free(env->module);
    memset(env, 0, sizeof(*env));
}

/* --- The clone driver ---
 *
 * Rebuilds a function under a new name with a variable map: fresh variables
 * for every parameter and local, a rebuilt statement/expression tree, and
 * one entry binding per parameter whose actual is provided (`p = actual`
 * before the cloned body). The actuals may belong to another function — the
 * builder keys nodes by variable, module-wide, which is what makes the
 * entry binding an interprocedural fact. Switch statements are not rebuilt
 * (a documented prototype boundary); every other kind is.
 */

typedef struct clone_map {
    const cg_ir_variable_t *const *source;
    cg_ir_variable_t **copies;
    size_t count;
} clone_map_t;

static cg_ir_variable_t *clone_lookup(const clone_map_t *map, const cg_ir_variable_t *var) {
    for (size_t idx = 0; idx < map->count; idx++) {
        if (map->source[idx] == var) {
            return map->copies[idx];
        }
    }
    return NULL;
}

static cg_ir_expr_t *clone_expr(cg_ir_module_t *module, const clone_map_t *map,
                                const cg_ir_expr_t *expr) {
    if (expr == NULL) {
        return NULL;
    }
    switch (expr->kind) {
    case CG_IR_EXPR_UNKNOWN:
        return cg_ir_expr_unknown(module, expr->span);
    case CG_IR_EXPR_CONST_INT:
        return cg_ir_expr_const_int(module, expr->as.const_int, expr->type, expr->span);
    case CG_IR_EXPR_CONST_FLOAT:
        return cg_ir_expr_const_float(module, expr->as.const_float, expr->type, expr->span);
    case CG_IR_EXPR_CONST_STRING:
        return cg_ir_expr_const_string(module, expr->as.const_string, expr->type, expr->span);
    case CG_IR_EXPR_CONST_NULL:
        return cg_ir_expr_const_null(module, expr->type, expr->span);
    case CG_IR_EXPR_VAR_REF: {
        cg_ir_variable_t *copy = expr->as.var != NULL ? clone_lookup(map, expr->as.var) : NULL;
        return copy != NULL ? cg_ir_expr_var_ref(module, copy, expr->span) : NULL;
    }
    case CG_IR_EXPR_ADDR_OF: {
        cg_ir_expr_t *operand = clone_expr(module, map, expr->as.operand);
        return operand != NULL ? cg_ir_expr_addr_of(module, operand, expr->span) : NULL;
    }
    case CG_IR_EXPR_DEREF: {
        cg_ir_expr_t *operand = clone_expr(module, map, expr->as.operand);
        return operand != NULL ? cg_ir_expr_deref(module, operand, expr->span) : NULL;
    }
    case CG_IR_EXPR_FIELD: {
        cg_ir_expr_t *base = clone_expr(module, map, expr->as.field.base);
        return base != NULL ? cg_ir_expr_field(module, base, expr->as.field.field_index, expr->span)
                            : NULL;
    }
    case CG_IR_EXPR_INDEX: {
        cg_ir_expr_t *base = clone_expr(module, map, expr->as.index.base);
        cg_ir_expr_t *index = clone_expr(module, map, expr->as.index.index);
        return base != NULL && index != NULL ? cg_ir_expr_index(module, base, index, expr->span)
                                             : NULL;
    }
    case CG_IR_EXPR_CAST: {
        cg_ir_expr_t *operand = clone_expr(module, map, expr->as.cast.operand);
        return operand != NULL ? cg_ir_expr_cast(module, expr->as.cast.target, operand, expr->span)
                               : NULL;
    }
    case CG_IR_EXPR_BINARY: {
        cg_ir_expr_t *lhs = clone_expr(module, map, expr->as.binary.lhs);
        cg_ir_expr_t *rhs = clone_expr(module, map, expr->as.binary.rhs);
        return lhs != NULL && rhs != NULL
                   ? cg_ir_expr_binary(module, expr->as.binary.op, lhs, rhs, expr->span)
                   : NULL;
    }
    case CG_IR_EXPR_UNARY: {
        cg_ir_expr_t *operand = clone_expr(module, map, expr->as.unary.operand);
        return operand != NULL ? cg_ir_expr_unary(module, expr->as.unary.op, operand, expr->span)
                               : NULL;
    }
    case CG_IR_EXPR_CALL: {
        cg_ir_expr_t *callee = clone_expr(module, map, expr->as.call.callee);
        cg_ir_expr_t **args = (cg_ir_expr_t **)calloc(expr->as.call.arg_count, sizeof(*args));
        bool succeeded = callee != NULL && (args != NULL || expr->as.call.arg_count == 0);
        for (size_t idx = 0; succeeded && idx < expr->as.call.arg_count; idx++) {
            args[idx] = clone_expr(module, map, expr->as.call.args[idx]);
            succeeded = args[idx] != NULL;
        }
        /* The builder copies the argument pointers; the array is ours. */
        cg_ir_expr_t *call =
            succeeded ? cg_ir_expr_call(module, callee, args, expr->as.call.arg_count, expr->span)
                      : NULL;
        free((void *)args);
        return call;
    }
    case CG_IR_EXPR_FUNC_REF:
        return cg_ir_expr_func_ref(module, expr->as.func_ref.func_name, expr->type, expr->span);
    }
    return NULL;
}

static cg_ir_stmt_t *clone_stmt(cg_ir_module_t *module, const clone_map_t *map,
                                const cg_ir_stmt_t *stmt) {
    if (stmt == NULL) {
        return NULL;
    }
    switch (stmt->kind) {
    case CG_IR_STMT_EMPTY:
        return cg_ir_stmt_empty(module, stmt->span);
    case CG_IR_STMT_BLOCK: {
        cg_ir_stmt_t **stmts = (cg_ir_stmt_t **)calloc(stmt->as.block.count, sizeof(*stmts));
        bool succeeded = stmts != NULL;
        for (size_t idx = 0; succeeded && idx < stmt->as.block.count; idx++) {
            stmts[idx] = clone_stmt(module, map, stmt->as.block.stmts[idx]);
            succeeded = stmts[idx] != NULL;
        }
        cg_ir_stmt_t *block =
            succeeded ? cg_ir_stmt_block(module, stmts, stmt->as.block.count, stmt->span) : NULL;
        free((void *)stmts);
        return block;
    }
    case CG_IR_STMT_DECL: {
        cg_ir_variable_t *copy =
            stmt->as.decl.variable != NULL ? clone_lookup(map, stmt->as.decl.variable) : NULL;
        return copy != NULL ? cg_ir_stmt_decl(module, copy, stmt->span) : NULL;
    }
    case CG_IR_STMT_ASSIGN: {
        cg_ir_expr_t *target = clone_expr(module, map, stmt->as.assign.target);
        cg_ir_expr_t *value = clone_expr(module, map, stmt->as.assign.value);
        return target != NULL && value != NULL
                   ? cg_ir_stmt_assign(module, target, value, stmt->span)
                   : NULL;
    }
    case CG_IR_STMT_EXPR: {
        cg_ir_expr_t *expr = clone_expr(module, map, stmt->as.expr_stmt.expr);
        return expr != NULL ? cg_ir_stmt_expr(module, expr, stmt->span) : NULL;
    }
    case CG_IR_STMT_RETURN: {
        cg_ir_expr_t *value = clone_expr(module, map, stmt->as.ret.value);
        if (stmt->as.ret.value == NULL) {
            return cg_ir_stmt_return(module, NULL, stmt->span);
        }
        return value != NULL ? cg_ir_stmt_return(module, value, stmt->span) : NULL;
    }
    case CG_IR_STMT_IF: {
        cg_ir_expr_t *cond = clone_expr(module, map, stmt->as.if_stmt.cond);
        cg_ir_stmt_t *then_branch = clone_stmt(module, map, stmt->as.if_stmt.then_branch);
        cg_ir_stmt_t *else_branch = stmt->as.if_stmt.else_branch != NULL
                                        ? clone_stmt(module, map, stmt->as.if_stmt.else_branch)
                                        : NULL;
        if (stmt->as.if_stmt.else_branch != NULL && else_branch == NULL) {
            return NULL;
        }
        return cond != NULL && then_branch != NULL
                   ? cg_ir_stmt_if(module, cond, then_branch, else_branch, stmt->span)
                   : NULL;
    }
    case CG_IR_STMT_WHILE: {
        cg_ir_expr_t *cond = clone_expr(module, map, stmt->as.while_stmt.cond);
        cg_ir_stmt_t *body = clone_stmt(module, map, stmt->as.while_stmt.body);
        return cond != NULL && body != NULL ? cg_ir_stmt_while(module, cond, body, stmt->span)
                                            : NULL;
    }
    case CG_IR_STMT_FOR: {
        cg_ir_stmt_t *init = clone_stmt(module, map, stmt->as.for_stmt.init);
        cg_ir_expr_t *cond = clone_expr(module, map, stmt->as.for_stmt.cond);
        cg_ir_stmt_t *step = clone_stmt(module, map, stmt->as.for_stmt.step);
        cg_ir_stmt_t *body = clone_stmt(module, map, stmt->as.for_stmt.body);
        if ((stmt->as.for_stmt.init != NULL && init == NULL) ||
            (stmt->as.for_stmt.step != NULL && step == NULL)) {
            return NULL;
        }
        return cond != NULL && body != NULL
                   ? cg_ir_stmt_for(module, init, cond, step, body, stmt->span)
                   : NULL;
    }
    case CG_IR_STMT_BREAK:
        return cg_ir_stmt_break(module, stmt->span);
    case CG_IR_STMT_CONTINUE:
        return cg_ir_stmt_continue(module, stmt->span);
    case CG_IR_STMT_GOTO:
        return cg_ir_stmt_goto(module, stmt->as.goto_stmt.label, stmt->span);
    case CG_IR_STMT_LABEL:
        return cg_ir_stmt_label(module, stmt->as.label_stmt.label, stmt->span);
    case CG_IR_STMT_UNKNOWN:
        return cg_ir_stmt_unknown(module, stmt->span);
    case CG_IR_STMT_SWITCH:
        /* Documented prototype boundary: switch statements are not rebuilt. */
        return NULL;
    }
    return NULL;
}

/* Clones `original` under `name`: fresh variables for every parameter and
 * local (in a map), the rebuilt body, and one entry binding per parameter
 * whose actual is provided. Returns NULL when a builder fails or the body
 * carries an uncloneable kind. */
static cg_ir_function_t *clone_function(cg_ir_module_t *module, const cg_ir_function_t *original,
                                        const char *name,
                                        const cg_ir_variable_t *const *entry_actuals) {
    if (original == NULL) {
        return NULL;
    }
    cg_ir_function_t *clone = cg_ir_function_new(module, name, original->type, original->span);
    if (clone == NULL) {
        return NULL;
    }
    size_t total = original->param_count + original->local_count;
    const cg_ir_variable_t **source = (const cg_ir_variable_t **)calloc(total, sizeof(*source));
    cg_ir_variable_t **copies = (cg_ir_variable_t **)calloc(total, sizeof(*copies));
    bool succeeded = source != NULL && copies != NULL;
    size_t count = 0;
    for (size_t idx = 0; succeeded && idx < original->param_count; idx++) {
        const cg_ir_variable_t *param = original->params[idx];
        cg_ir_variable_t *copy =
            param != NULL ? cg_ir_variable_new(module, param->name, param->type, param->span)
                          : NULL;
        succeeded = param != NULL && copy != NULL && cg_ir_function_add_param(clone, copy);
        source[count] = param;
        copies[count] = copy;
        count++;
    }
    for (size_t idx = 0; succeeded && idx < original->local_count; idx++) {
        const cg_ir_variable_t *local = original->locals[idx];
        cg_ir_variable_t *copy =
            local != NULL ? cg_ir_variable_new(module, local->name, local->type, local->span)
                          : NULL;
        succeeded = local != NULL && copy != NULL && cg_ir_function_add_local(clone, copy);
        source[count] = local;
        copies[count] = copy;
        count++;
    }
    clone_map_t map = {source, copies, count};

    /* The entry bindings (one per parameter with an actual), then the
     * cloned body. */
    size_t binding_capacity = original->param_count + 1;
    cg_ir_stmt_t **head = (cg_ir_stmt_t **)calloc(binding_capacity, sizeof(*head));
    succeeded = succeeded && head != NULL;
    size_t head_count = 0;
    for (size_t idx = 0; succeeded && idx < original->param_count; idx++) {
        const cg_ir_variable_t *actual = entry_actuals != NULL ? entry_actuals[idx] : NULL;
        if (actual == NULL) {
            continue;
        }
        cg_ir_expr_t *target =
            copies[idx] != NULL ? cg_ir_expr_var_ref(module, copies[idx], original->span) : NULL;
        cg_ir_expr_t *value = cg_ir_expr_var_ref(module, actual, original->span);
        head[head_count] = target != NULL && value != NULL
                               ? cg_ir_stmt_assign(module, target, value, original->span)
                               : NULL;
        succeeded = head[head_count] != NULL;
        head_count++;
    }
    cg_ir_stmt_t *body = original->body != NULL ? clone_stmt(module, &map, original->body) : NULL;
    succeeded = succeeded && body != NULL;
    if (succeeded && original->body != NULL && original->body->kind == CG_IR_STMT_BLOCK) {
        /* Splice the entry bindings into the cloned block's head. */
        cg_ir_stmt_t **merged_stmts = (cg_ir_stmt_t **)calloc(
            head_count + original->body->as.block.count, sizeof(*merged_stmts));
        succeeded = merged_stmts != NULL;
        size_t merged_count = 0;
        for (size_t idx = 0; succeeded && idx < head_count; idx++) {
            merged_stmts[merged_count++] = head[idx];
        }
        for (size_t idx = 0; succeeded && idx < original->body->as.block.count; idx++) {
            merged_stmts[merged_count++] = body->as.block.stmts[idx];
        }
        cg_ir_stmt_t *merged =
            succeeded ? cg_ir_stmt_block(module, merged_stmts, merged_count, original->span) : NULL;
        free((void *)merged_stmts);
        succeeded = merged != NULL;
        body = merged;
    } else if (succeeded) {
        head[head_count] = body;
        body = cg_ir_stmt_block(module, head, head_count + 1, original->span);
        head = NULL; /* The block took ownership of the array's contents. */
        succeeded = body != NULL;
    }
    free((void *)head);
    if (succeeded) {
        succeeded = cg_ir_function_set_body(clone, body);
    }
    free((void *)source);
    free((void *)copies);
    if (!succeeded) {
        return NULL;
    }
    return clone;
}

/* --- Query helpers --- */

static const cg_pt_node_t *variable_node(const cg_pt_solution_t *solution,
                                         const cg_ir_variable_t *var) {
    return cg_pt_find_variable_node(solution, var);
}

/* True when the object node at `object` stands for `var` (the STACK object
 * of `&var`). */
static bool object_is_variable(const cg_pt_solution_t *solution, size_t object,
                               const cg_ir_variable_t *var) {
    if (object >= solution->node_count) {
        return false;
    }
    const cg_pt_node_t *node = &solution->nodes[object];
    return node->kind == CG_PT_NODE_OBJECT && node->variable == var;
}

/* The number of distinct objects a variable's node points to (SIZE_MAX when
 * the solution holds no node for the variable). */
static size_t object_count(const cg_pt_solution_t *solution, const cg_ir_variable_t *var) {
    const cg_pt_node_t *node = variable_node(solution, var);
    return node != NULL ? node->point_to_count : SIZE_MAX;
}

/* Averages one solve over BENCH_CONTEXT_REPEATS runs (the measured value,
 * not gated). */
static double solve_average(context_env_t *env) {
    double total = 0.0;
    for (size_t run = 0; run < BENCH_CONTEXT_REPEATS; run++) {
        double start = bench_now_seconds();
        cg_pt_solution_t *solution = cg_pt_solve(env->module, NULL);
        total += bench_now_seconds() - start;
        cg_pt_solution_free(solution);
    }
    return total / (double)BENCH_CONTEXT_REPEATS;
}

static int test_bench_context_workload(cg_test_runner_t *runner) {
    /* --- The baseline view: the module as-is. --- */
    context_env_t base;
    CG_TEST_ASSERT(runner, build_context_module(&base, false));
    double base_seconds = solve_average(&base);
    cg_pt_solution_t *baseline = cg_pt_solve(base.module, NULL);
    CG_TEST_ASSERT(runner, baseline != NULL && baseline->converged);
    /* Per-function isolation: the callee's parameter holds no incoming
     * object — 0 interprocedural facts resolved. */
    CG_TEST_ASSERT(runner, object_count(baseline, base.take_param) == 0);
    /* Sanity: every driver pointer resolves to exactly its own value's
     * stack object. */
    for (size_t idx = 0; idx < BENCH_CONTEXT_COUNT; idx++) {
        const cg_pt_node_t *node = variable_node(baseline, base.pointers[idx]);
        CG_TEST_ASSERT(runner,
                       node != NULL && node->point_to_count == 1 &&
                           object_is_variable(baseline, node->points_to[0], base.values[idx]));
    }

    /* --- The merged view: the context-insensitive interprocedural union. --- */
    context_env_t merged;
    CG_TEST_ASSERT(runner, build_context_module(&merged, true));
    double merged_seconds = solve_average(&merged);
    cg_pt_solution_t *merged_solution = cg_pt_solve(merged.module, NULL);
    CG_TEST_ASSERT(runner, merged_solution != NULL && merged_solution->converged);
    /* The merged parameter's set holds every actual — the conflation a
     * context-insensitive interprocedural view produces. */
    const cg_pt_node_t *merged_param = variable_node(merged_solution, merged.take_param);
    CG_TEST_ASSERT(runner,
                   merged_param != NULL && merged_param->point_to_count == BENCH_CONTEXT_COUNT);
    for (size_t idx = 0; idx < BENCH_CONTEXT_COUNT; idx++) {
        bool found = false;
        for (size_t item = 0; item < merged_param->point_to_count; item++) {
            found = found || object_is_variable(merged_solution, merged_param->points_to[item],
                                                merged.values[idx]);
        }
        CG_TEST_ASSERT(runner, found);
    }

    /* --- The context view: one clone per call site. --- */
    context_env_t context;
    CG_TEST_ASSERT(runner, build_context_module(&context, false));
    cg_ir_function_t *clones[BENCH_CONTEXT_COUNT] = {0};
    bool cloned = true;
    for (size_t idx = 0; cloned && idx < BENCH_CONTEXT_COUNT; idx++) {
        char name[24];
        (void)snprintf(name, sizeof(name), "take_cs%zu", idx);
        /* The double qualifier change (T** -> const T* const *) needs an
         * explicit conversion in C. */
        clones[idx] = clone_function(context.module, context.take, name,
                                     (const cg_ir_variable_t *const *)&context.pointers[idx]);
        cloned = clones[idx] != NULL;
    }
    CG_TEST_ASSERT(runner, cloned);
    double context_seconds = solve_average(&context);
    cg_pt_solution_t *context_solution = cg_pt_solve(context.module, NULL);
    CG_TEST_ASSERT(runner, context_solution != NULL && context_solution->converged);
    /* Separation: every clone's parameter resolves to exactly its own
     * actual's object — K facts, 0 conflation. */
    for (size_t idx = 0; idx < BENCH_CONTEXT_COUNT; idx++) {
        const cg_ir_variable_t *param = clones[idx]->params[0];
        const cg_pt_node_t *param_node = variable_node(context_solution, param);
        const cg_pt_node_t *actual_node = variable_node(context_solution, context.pointers[idx]);
        CG_TEST_ASSERT(runner, param_node != NULL && param_node->point_to_count == 1 &&
                                   actual_node != NULL && actual_node->point_to_count == 1 &&
                                   object_is_variable(context_solution, param_node->points_to[0],
                                                      context.values[idx]) &&
                                   param_node->points_to[0] == actual_node->points_to[0]);
        /* The cloned body ran: the sink mirrors the parameter. */
        const cg_pt_node_t *sink = variable_node(context_solution, clones[idx]->locals[0]);
        CG_TEST_ASSERT(runner, sink != NULL && sink->point_to_count == 1 &&
                                   sink->points_to[0] == param_node->points_to[0]);
    }

    /* Determinism: a second solve of the context module reproduces every
     * clone's parameter set. */
    cg_pt_solution_t *context_again = cg_pt_solve(context.module, NULL);
    CG_TEST_ASSERT(runner, context_again != NULL);
    bool deterministic = context_again->node_count == context_solution->node_count &&
                         context_again->constraint_count == context_solution->constraint_count;
    for (size_t idx = 0; deterministic && idx < BENCH_CONTEXT_COUNT; idx++) {
        const cg_pt_node_t *first = variable_node(context_solution, clones[idx]->params[0]);
        const cg_pt_node_t *second = variable_node(context_again, clones[idx]->params[0]);
        deterministic = first != NULL && second != NULL &&
                        first->point_to_count == second->point_to_count &&
                        first->points_to[0] == second->points_to[0];
    }
    CG_TEST_ASSERT(runner, deterministic);

    /* The measured comparison (printed, not gated). */
    (void)fprintf(stdout,
                  "bench_context: sites=%zu baseline nodes=%zu constraints=%zu avg_us=%.0f\n",
                  (size_t)BENCH_CONTEXT_COUNT, baseline->node_count, baseline->constraint_count,
                  base_seconds * 1e6);
    (void)fprintf(stdout,
                  "bench_context: merged nodes=%zu constraints=%zu avg_us=%.0f facts=%zu "
                  "conflated=%zu\n",
                  merged_solution->node_count, merged_solution->constraint_count,
                  merged_seconds * 1e6, merged_param->point_to_count, (size_t)BENCH_CONTEXT_COUNT);
    (void)fprintf(stdout,
                  "bench_context: context clones=%zu nodes=%zu constraints=%zu avg_us=%.0f "
                  "facts=%zu conflated=0\n",
                  (size_t)BENCH_CONTEXT_COUNT, context_solution->node_count,
                  context_solution->constraint_count, context_seconds * 1e6,
                  (size_t)BENCH_CONTEXT_COUNT);

    cg_pt_solution_free(context_again);
    cg_pt_solution_free(context_solution);
    cg_pt_solution_free(merged_solution);
    cg_pt_solution_free(baseline);
    context_env_free(&context);
    context_env_free(&merged);
    context_env_free(&base);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0};
    CG_TEST_RUN(&runner, test_bench_context_workload);

    (void)fprintf(stdout, "bench_context: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}

// NOLINTEND(readability-function-cognitive-complexity)