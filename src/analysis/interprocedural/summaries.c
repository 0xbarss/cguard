#include "cguard/summaries.h"

#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/ir.h"
#include "cguard/ownership.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Interprocedural function summaries (see cguard/summaries.h).
 *
 * Each function body is analyzed with a may-hold walk over its CFG: a
 * per-variable set of abstract value sources — the incoming values of the
 * parameters, the resources the body allocates, and the owned returns of the
 * functions the body calls. The walk records what the body does to those
 * sources: a release operation on a variable that may hold a parameter's
 * incoming value marks the parameter released; a dereference of such a
 * variable marks it read; an allocation whose object flows to a return marks
 * the return owned; a call site passing such a variable to a consuming callee
 * records both the forwarding (the caller's parameter is released through the
 * call) and the consumption linkage (the call releases the resource the
 * argument may reference).
 *
 * The state lives in a fixed bitset (one row of source bits per variable,
 * row-aligned so merges are byte-wise ORs); assignments kill the target row,
 * the entry block seeds the parameters with their incoming values, and block
 * entries merge predecessors with OR. The generic worklist solver drives the
 * analysis to its least fixed point — the lattice is finite and the transfer
 * monotone, so the result is unique and deterministic.
 *
 * Functions are processed callee-first in a topological order over the direct
 * call edges, so forwarding and transitive owned returns propagate through
 * chains of calls; functions participating in call cycles keep their
 * body-local summaries (cycle iteration is a separate fixed-point concern,
 * and a body-local summary can understate consumption, never invent it).
 *
 * Recorded facts deduplicate on their anchor expression (the operation or
 * the call site); the statement walk mirrors the other CFG-walking layers
 * (structural statements contribute only their condition; bodies, loop steps,
 * and cases live in separate blocks); every loop iterates in deterministic
 * order, so a solve's summaries are identical across runs.
 */

/* --- Source index layout (per analyzed function) ---
 * [0, param_count)                       incoming values of the parameters
 * [param_count, param_count + resources) resources allocated in this body
 * [param_count + resources, width)       owned returns of the module functions
 */

typedef enum cg_sum_fact_kind {
    /* The body reads the incoming value of `param` (anchor: the use). */
    CG_SUM_FACT_READ = 0,
    /* A release operation in the body acts on the incoming value of `param`. */
    CG_SUM_FACT_RELEASED,
    /* The value is forwarded to a call site of a consuming callee. */
    CG_SUM_FACT_FORWARDED,
    /* A call site may release `resource` through the callee's argument. */
    CG_SUM_FACT_CALL_RELEASE,
    /* A return statement returns an owned resource (direct allocation) or a
     * callee's owned return (propagated). */
    CG_SUM_FACT_RETURN,
} cg_sum_fact_kind_t;

typedef struct cg_sum_fact {
    cg_sum_fact_kind_t kind;
    /* READ/RELEASED/FORWARDED: the parameter index. */
    size_t param;
    /* CALL_RELEASE: the resource and the callee's argument index. RETURN:
     * the resource for direct allocations, CG_SUM_NO_RESOURCE for propagated
     * returns. */
    size_t resource;
    size_t argument;
    /* FORWARDED/CALL_RELEASE: the consuming callee; RETURN (propagated): the
     * callee whose owned return propagates. CG_SUM_NO_FUNCTION otherwise. */
    size_t callee;
    /* CALL_RELEASE: the caller block and statement index of the call site. */
    size_t block;
    size_t stmt;
    /* Anchor expression the fact was recorded at (deduplication key part). */
    const cg_ir_expr_t *expr;
    cg_ir_span_t site;
} cg_sum_fact_t;

/* The per-function analysis context. */
typedef struct cg_sum_analysis {
    const cg_sum_solution_t *solution;
    const cg_resource_solution_t *resources;
    const cg_cfg_t *cfg;
    size_t function;
    /* Variable slots: the function's parameters then its locals (IR order). */
    const cg_ir_variable_t **vars;
    size_t var_count;
    size_t param_count;
    /* Source-index layout. */
    size_t width;
    size_t row_bytes;
    size_t state_bytes;
    /* The call site currently being recorded (block and statement index
     * within the analyzed function). */
    size_t block;
    size_t stmt;
    /* Recorded facts. */
    cg_sum_fact_t *facts;
    size_t fact_count;
    size_t fact_capacity;
    bool oom;
} cg_sum_analysis_t;

/* --- Bitset helpers (row-aligned: row `slot` owns bytes
 * [slot * row_bytes, (slot + 1) * row_bytes), bit `source` within the row) --- */

static bool cg_sum_row_get(const unsigned char *state, size_t slot, size_t source,
                           size_t row_bytes) {
    return (state[(slot * row_bytes) + (source / 8)] & (size_t)(1U << (source % 8))) != 0;
}

static void cg_sum_row_set(unsigned char *state, size_t slot, size_t source, size_t row_bytes) {
    state[(slot * row_bytes) + (source / 8)] |= (unsigned char)(1U << (source % 8));
}

static void cg_sum_row_clear(unsigned char *state, size_t slot, size_t row_bytes) {
    memset(state + (slot * row_bytes), 0, row_bytes);
}

/* --- Fact recording --- */

static bool cg_sum_fact_equal(const cg_sum_fact_t *left, const cg_sum_fact_t *right) {
    return left->kind == right->kind && left->param == right->param &&
           left->resource == right->resource && left->argument == right->argument &&
           left->callee == right->callee && left->expr == right->expr;
}

static bool cg_sum_record_fact(cg_sum_analysis_t *analysis, const cg_sum_fact_t *fact) {
    for (size_t idx = 0; idx < analysis->fact_count; idx++) {
        if (cg_sum_fact_equal(&analysis->facts[idx], fact)) {
            return true;
        }
    }
    if (analysis->fact_count == analysis->fact_capacity) {
        size_t capacity = analysis->fact_capacity == 0 ? 16 : analysis->fact_capacity * 2;
        cg_sum_fact_t *grown = (cg_sum_fact_t *)realloc(analysis->facts, capacity * sizeof(*grown));
        if (grown == NULL) {
            analysis->oom = true;
            return false;
        }
        analysis->facts = grown;
        analysis->fact_capacity = capacity;
    }
    analysis->facts[analysis->fact_count++] = *fact;
    return true;
}

/* --- Variable slots and module resolution --- */

/* The slot of `var` among the function's parameters and locals, or SIZE_MAX
 * when the function does not declare it. */
static size_t cg_sum_find_slot(const cg_sum_analysis_t *analysis, const cg_ir_variable_t *var) {
    if (var == NULL) {
        return SIZE_MAX;
    }
    for (size_t idx = 0; idx < analysis->var_count; idx++) {
        if (analysis->vars[idx] == var) {
            return idx;
        }
    }
    return SIZE_MAX;
}

/* The module function index whose name matches the plain function reference
 * `callee`, or CG_SUM_NO_FUNCTION (casts and function pointers do not
 * resolve; unknown names are external). */
static size_t cg_sum_resolve_callee(const cg_sum_solution_t *solution, const cg_ir_expr_t *callee) {
    if (callee == NULL || callee->kind != CG_IR_EXPR_FUNC_REF) {
        return CG_SUM_NO_FUNCTION;
    }
    const char *name = callee->as.func_ref.func_name;
    if (name == NULL) {
        return CG_SUM_NO_FUNCTION;
    }
    size_t count = cg_ir_module_function_count(solution->module);
    for (size_t idx = 0; idx < count; idx++) {
        const cg_ir_function_t *func = cg_ir_module_function_at(solution->module, idx);
        if (func != NULL && func->name != NULL && strcmp(func->name, name) == 0) {
            return idx;
        }
    }
    return CG_SUM_NO_FUNCTION;
}

/* The resource whose allocation call is `call`, or CG_SUM_NO_RESOURCE
 * (an allocator call outside value position has no heap object, hence no
 * resource). */
static size_t cg_sum_resource_of_call(const cg_sum_analysis_t *analysis, const cg_ir_expr_t *call) {
    for (size_t idx = 0; idx < analysis->resources->resource_count; idx++) {
        const cg_resource_t *resource = cg_resource_at(analysis->resources, idx);
        if (resource != NULL && resource->call == call) {
            return idx;
        }
    }
    return CG_SUM_NO_RESOURCE;
}

/* --- Source enumeration ---
 *
 * The sources a value expression may hold, without recording anything: a
 * variable's current row, a modeled allocation's resource, or a callee's
 * owned return. Every other expression holds no tracked source.
 */
typedef bool (*cg_sum_visit_fn)(size_t source, void *user);

/*
 * Visits the sources of `call`. A modeled allocation contributes its
 * resource; `allow_unnamed` extends the return analysis, where an allocation
 * call outside the value position (a direct `return malloc(...)`, which the
 * points-to engine does not turn into a resource) still contributes an owned
 * return — the sentinel CG_SUM_NO_RESOURCE marks it (the callers that consume
 * resources ignore the sentinel: without a resource identity there is nothing
 * to link or release).
 */
static bool cg_sum_visit_call_source(const cg_sum_analysis_t *analysis, const cg_ir_expr_t *call,
                                     cg_sum_visit_fn visit, void *user, bool allow_unnamed) {
    cg_resource_alloc_kind_t kind;
    if (cg_resource_call_alloc_kind(call, &kind)) {
        size_t resource = cg_sum_resource_of_call(analysis, call);
        if (resource != CG_SUM_NO_RESOURCE) {
            return visit(analysis->param_count + resource, user);
        }
        return allow_unnamed ? visit(CG_SUM_NO_RESOURCE, user) : true;
    }
    size_t callee = cg_sum_resolve_callee(analysis->solution, call->as.call.callee);
    if (callee != CG_SUM_NO_FUNCTION && analysis->solution->summaries[callee].returns_owned) {
        return visit(analysis->param_count + analysis->resources->resource_count + callee, user);
    }
    return true;
}

static bool cg_sum_visit_expr(const cg_sum_analysis_t *analysis, const unsigned char *state,
                              const cg_ir_expr_t *expr, cg_sum_visit_fn visit, void *user,
                              bool allow_unnamed) {
    if (expr == NULL) {
        return true;
    }
    switch (expr->kind) {
    case CG_IR_EXPR_VAR_REF: {
        size_t slot = cg_sum_find_slot(analysis, expr->as.var);
        if (slot == SIZE_MAX) {
            return true;
        }
        for (size_t source = 0; source < analysis->width; source++) {
            if (cg_sum_row_get(state, slot, source, analysis->row_bytes) && !visit(source, user)) {
                return false;
            }
        }
        return true;
    }
    case CG_IR_EXPR_CAST:
        return cg_sum_visit_expr(analysis, state, expr->as.cast.operand, visit, user,
                                 allow_unnamed);
    case CG_IR_EXPR_UNARY:
        return cg_sum_visit_expr(analysis, state, expr->as.unary.operand, visit, user,
                                 allow_unnamed);
    case CG_IR_EXPR_CALL:
        return cg_sum_visit_call_source(analysis, expr, visit, user, allow_unnamed);
    default:
        return true;
    }
}

/* --- Call-site recording --- */

/* The recording context of one call site: the analyzed function's state plus
 * the call's program location and (for consuming-callee calls) the argument
 * position being examined. */
typedef struct cg_sum_call_context {
    cg_sum_analysis_t *analysis;
    const unsigned char *state;
    const cg_ir_expr_t *call;
    size_t callee;
    size_t argument;
} cg_sum_call_context_t;

/* A forwarded source: the caller's parameter is released through the call. */
static bool cg_sum_visit_forwarded(size_t source, void *user) {
    cg_sum_call_context_t *ctx = (cg_sum_call_context_t *)user;
    cg_sum_analysis_t *analysis = ctx->analysis;
    if (source >= analysis->param_count) {
        return true;
    }
    cg_sum_fact_t fact;
    memset(&fact, 0, sizeof(fact));
    fact.kind = CG_SUM_FACT_FORWARDED;
    fact.param = source;
    fact.callee = ctx->callee;
    fact.expr = ctx->call;
    fact.site = ctx->call->span;
    return cg_sum_record_fact(analysis, &fact);
}

/* A consumed resource: the call site may release the resource the argument
 * may reference. */
static bool cg_sum_visit_consumed(size_t source, void *user) {
    cg_sum_call_context_t *ctx = (cg_sum_call_context_t *)user;
    cg_sum_analysis_t *analysis = ctx->analysis;
    if (source < analysis->param_count ||
        source >= analysis->param_count + analysis->resources->resource_count) {
        return true;
    }
    cg_sum_fact_t fact;
    memset(&fact, 0, sizeof(fact));
    fact.kind = CG_SUM_FACT_CALL_RELEASE;
    fact.resource = source - analysis->param_count;
    fact.argument = ctx->argument;
    fact.callee = ctx->callee;
    fact.block = analysis->block;
    fact.stmt = analysis->stmt;
    fact.expr = ctx->call;
    fact.site = ctx->call->span;
    return cg_sum_record_fact(analysis, &fact);
}

/* A released incoming value: the release operation acts on the parameter's
 * incoming value. */
static bool cg_sum_visit_released(size_t source, void *user) {
    cg_sum_call_context_t *ctx = (cg_sum_call_context_t *)user;
    cg_sum_analysis_t *analysis = ctx->analysis;
    if (source >= analysis->param_count) {
        return true;
    }
    cg_sum_fact_t fact;
    memset(&fact, 0, sizeof(fact));
    fact.kind = CG_SUM_FACT_RELEASED;
    fact.param = source;
    fact.expr = ctx->call;
    fact.site = ctx->call->span;
    return cg_sum_record_fact(analysis, &fact);
}

/* Records the facts of `call`: the release facts of a modeled release
 * operation on the incoming values, and the forwarding/consumption facts of a
 * call site passing incoming values or own resources to a consuming callee. */
static bool cg_sum_record_call_site(cg_sum_analysis_t *analysis, const unsigned char *state,
                                    const cg_ir_expr_t *call) {
    cg_resource_alloc_kind_t alloc_kind;
    if (cg_resource_call_is_release(call)) {
        if (call->as.call.arg_count >= 1 && call->as.call.args[0] != NULL) {
            cg_sum_call_context_t ctx = {analysis, state, call, CG_SUM_NO_FUNCTION, 0};
            return cg_sum_visit_expr(analysis, state, call->as.call.args[0], cg_sum_visit_released,
                                     &ctx, false);
        }
        return true;
    }
    if (cg_resource_call_alloc_kind(call, &alloc_kind)) {
        return true;
    }
    size_t callee = cg_sum_resolve_callee(analysis->solution, call->as.call.callee);
    if (callee == CG_SUM_NO_FUNCTION) {
        return true;
    }
    const cg_sum_function_summary_t *summary = &analysis->solution->summaries[callee];
    if (summary->param_releases == NULL) {
        /* The callee's summary carries no parameters yet (not analyzed, or a
         * self-call / call cycle whose in-cycle facts are not final). */
        return true;
    }
    size_t limit = summary->param_count < call->as.call.arg_count ? summary->param_count
                                                                  : call->as.call.arg_count;
    for (size_t arg_idx = 0; arg_idx < limit; arg_idx++) {
        if (!summary->param_releases[arg_idx]) {
            continue;
        }
        cg_sum_call_context_t ctx = {analysis, state, call, callee, arg_idx};
        if (!cg_sum_visit_expr(analysis, state, call->as.call.args[arg_idx], cg_sum_visit_forwarded,
                               &ctx, false)) {
            return false;
        }
        if (!cg_sum_visit_expr(analysis, state, call->as.call.args[arg_idx], cg_sum_visit_consumed,
                               &ctx, false)) {
            return false;
        }
    }
    return true;
}

/* --- Read recording --- */

/* Descends the pointer-shaped containers of a dereference expression to the
 * variable it references; NULL when the base is not a plain variable
 * reference. */
static const cg_ir_variable_t *cg_sum_base_variable(const cg_ir_expr_t *expr) {
    while (expr != NULL) {
        switch (expr->kind) {
        case CG_IR_EXPR_VAR_REF:
            return expr->as.var;
        case CG_IR_EXPR_DEREF:
            expr = expr->as.operand;
            break;
        case CG_IR_EXPR_CAST:
            expr = expr->as.cast.operand;
            break;
        case CG_IR_EXPR_UNARY:
            expr = expr->as.unary.operand;
            break;
        case CG_IR_EXPR_ADDR_OF:
            expr = expr->as.operand;
            break;
        case CG_IR_EXPR_FIELD:
            expr = expr->as.field.base;
            break;
        case CG_IR_EXPR_INDEX:
            expr = expr->as.index.base;
            break;
        default:
            return NULL;
        }
    }
    return NULL;
}

/* Records the read facts of a dereference-shaped use: every parameter whose
 * incoming value the used variable may hold. */
static bool cg_sum_record_read(cg_sum_analysis_t *analysis, const unsigned char *state,
                               const cg_ir_expr_t *expr) {
    const cg_ir_variable_t *var = cg_sum_base_variable(expr);
    if (var == NULL) {
        return true;
    }
    size_t slot = cg_sum_find_slot(analysis, var);
    if (slot == SIZE_MAX) {
        return true;
    }
    for (size_t param = 0; param < analysis->param_count; param++) {
        if (!cg_sum_row_get(state, slot, param, analysis->row_bytes)) {
            continue;
        }
        cg_sum_fact_t fact;
        memset(&fact, 0, sizeof(fact));
        fact.kind = CG_SUM_FACT_READ;
        fact.param = param;
        fact.expr = expr;
        fact.site = expr->span;
        if (!cg_sum_record_fact(analysis, &fact)) {
            return false;
        }
    }
    return true;
}

/* --- Recording walk --- */

static void cg_sum_walk_expr(cg_sum_analysis_t *analysis, const unsigned char *state,
                             const cg_ir_expr_t *expr);

/* Walks a call expression: records the call-site facts, then descends into
 * the callee and the arguments (nested calls and uses inside arguments are
 * call sites and uses of their own). */
static void cg_sum_walk_call(cg_sum_analysis_t *analysis, const unsigned char *state,
                             const cg_ir_expr_t *expr) {
    (void)cg_sum_record_call_site(analysis, state, expr);
    cg_sum_walk_expr(analysis, state, expr->as.call.callee);
    for (size_t arg_idx = 0; arg_idx < expr->as.call.arg_count; arg_idx++) {
        cg_sum_walk_expr(analysis, state, expr->as.call.args[arg_idx]);
    }
}

static void cg_sum_walk_expr(cg_sum_analysis_t *analysis, const unsigned char *state,
                             const cg_ir_expr_t *expr) {
    if (expr == NULL) {
        return;
    }
    switch (expr->kind) {
    case CG_IR_EXPR_DEREF:
    case CG_IR_EXPR_FIELD:
    case CG_IR_EXPR_INDEX:
        (void)cg_sum_record_read(analysis, state, expr);
        if (expr->kind == CG_IR_EXPR_DEREF) {
            cg_sum_walk_expr(analysis, state, expr->as.operand);
        } else if (expr->kind == CG_IR_EXPR_FIELD) {
            cg_sum_walk_expr(analysis, state, expr->as.field.base);
        } else {
            cg_sum_walk_expr(analysis, state, expr->as.index.base);
            cg_sum_walk_expr(analysis, state, expr->as.index.index);
        }
        return;
    case CG_IR_EXPR_CALL:
        cg_sum_walk_call(analysis, state, expr);
        return;
    case CG_IR_EXPR_ADDR_OF:
        cg_sum_walk_expr(analysis, state, expr->as.operand);
        return;
    case CG_IR_EXPR_CAST:
        cg_sum_walk_expr(analysis, state, expr->as.cast.operand);
        return;
    case CG_IR_EXPR_UNARY:
        cg_sum_walk_expr(analysis, state, expr->as.unary.operand);
        return;
    case CG_IR_EXPR_BINARY:
        cg_sum_walk_expr(analysis, state, expr->as.binary.lhs);
        cg_sum_walk_expr(analysis, state, expr->as.binary.rhs);
        return;
    default:
        /* Leaves: constants, variable/function references, unknown
         * expressions — no call site or use inside. */
        return;
    }
}

/* --- Row assignment --- */

/* Kills the target row and sets it from the assigned value: a variable copy
 * (the value's row), a modeled allocation's resource, a callee's owned
 * return, or no tracked source for anything else. */
static void cg_sum_set_row_from_expr(cg_sum_analysis_t *analysis, unsigned char *state, size_t slot,
                                     const cg_ir_expr_t *expr) {
    if (expr == NULL) {
        cg_sum_row_clear(state, slot, analysis->row_bytes);
        return;
    }
    switch (expr->kind) {
    case CG_IR_EXPR_VAR_REF: {
        size_t source_slot = cg_sum_find_slot(analysis, expr->as.var);
        if (source_slot == SIZE_MAX) {
            cg_sum_row_clear(state, slot, analysis->row_bytes);
            return;
        }
        if (source_slot == slot) {
            /* Self-assignment: the row is unchanged (the kill preserves it). */
            return;
        }
        memcpy(state + (slot * analysis->row_bytes), state + (source_slot * analysis->row_bytes),
               analysis->row_bytes);
        return;
    }
    case CG_IR_EXPR_CAST:
        cg_sum_set_row_from_expr(analysis, state, slot, expr->as.cast.operand);
        return;
    case CG_IR_EXPR_UNARY:
        cg_sum_set_row_from_expr(analysis, state, slot, expr->as.unary.operand);
        return;
    case CG_IR_EXPR_CALL: {
        cg_sum_row_clear(state, slot, analysis->row_bytes);
        cg_resource_alloc_kind_t kind;
        if (cg_resource_call_alloc_kind(expr, &kind)) {
            size_t resource = cg_sum_resource_of_call(analysis, expr);
            if (resource != CG_SUM_NO_RESOURCE) {
                cg_sum_row_set(state, slot, analysis->param_count + resource, analysis->row_bytes);
            }
            return;
        }
        size_t callee = cg_sum_resolve_callee(analysis->solution, expr->as.call.callee);
        if (callee != CG_SUM_NO_FUNCTION && analysis->solution->summaries[callee].returns_owned) {
            cg_sum_row_set(state, slot,
                           analysis->param_count + analysis->resources->resource_count + callee,
                           analysis->row_bytes);
        }
        return;
    }
    default:
        /* Unclassified values (arbitrary calls, dereference loads, binary
         * operations) hold no tracked source. */
        cg_sum_row_clear(state, slot, analysis->row_bytes);
        return;
    }
}

/* --- Return-source recording --- */

typedef struct cg_sum_return_context {
    cg_sum_analysis_t *analysis;
    const cg_ir_expr_t *expr;
} cg_sum_return_context_t;

static bool cg_sum_visit_return_source(size_t source, void *user) {
    cg_sum_return_context_t *ctx = (cg_sum_return_context_t *)user;
    cg_sum_analysis_t *analysis = ctx->analysis;
    cg_sum_fact_t fact;
    memset(&fact, 0, sizeof(fact));
    fact.kind = CG_SUM_FACT_RETURN;
    fact.expr = ctx->expr;
    fact.site = ctx->expr->span;
    if (source < analysis->param_count) {
        /* A borrowed return: not modeled. */
        return true;
    }
    if (source == CG_SUM_NO_RESOURCE) {
        /* A direct `return malloc(...)` without a resource identity (the
         * points-to engine models value-position allocations only): the
         * return is owned, but no resource flows out to suppress. */
        fact.resource = CG_SUM_NO_RESOURCE;
        fact.callee = CG_SUM_NO_FUNCTION;
        return cg_sum_record_fact(analysis, &fact);
    }
    if (source < analysis->param_count + analysis->resources->resource_count) {
        fact.resource = source - analysis->param_count;
        fact.callee = CG_SUM_NO_FUNCTION;
    } else {
        fact.resource = CG_SUM_NO_RESOURCE;
        fact.callee = source - analysis->param_count - analysis->resources->resource_count;
    }
    return cg_sum_record_fact(analysis, &fact);
}

/* --- Statement walk --- */

/* Walks one block statement. Structural statements contribute only their
 * condition: bodies, loop steps, and case statements live in separate blocks
 * (the CFG layer places them; a for statement's init and step are ordinary
 * statements of their own blocks). A nested block statement is walked
 * defensively so a misplaced statement cannot drop a fact. */
static void cg_sum_walk_stmt(cg_sum_analysis_t *analysis, unsigned char *state, size_t stmt_index,
                             const cg_ir_stmt_t *stmt) {
    (void)stmt_index;
    if (stmt == NULL) {
        return;
    }
    switch (stmt->kind) {
    case CG_IR_STMT_DECL: {
        const cg_ir_variable_t *var = stmt->as.decl.variable;
        const cg_ir_expr_t *initializer = var != NULL ? var->initializer : NULL;
        cg_sum_walk_expr(analysis, state, initializer);
        size_t slot = cg_sum_find_slot(analysis, var);
        if (slot != SIZE_MAX) {
            cg_sum_set_row_from_expr(analysis, state, slot, initializer);
        }
        return;
    }
    case CG_IR_STMT_ASSIGN: {
        cg_sum_walk_expr(analysis, state, stmt->as.assign.target);
        cg_sum_walk_expr(analysis, state, stmt->as.assign.value);
        /* Only a plain-variable target binds a new value; a store through a
         * pointer is an out-parameter effect, not a row assignment. */
        if (stmt->as.assign.target != NULL && stmt->as.assign.target->kind == CG_IR_EXPR_VAR_REF) {
            size_t slot = cg_sum_find_slot(analysis, stmt->as.assign.target->as.var);
            if (slot != SIZE_MAX) {
                cg_sum_set_row_from_expr(analysis, state, slot, stmt->as.assign.value);
            }
        }
        return;
    }
    case CG_IR_STMT_EXPR:
        cg_sum_walk_expr(analysis, state, stmt->as.expr_stmt.expr);
        return;
    case CG_IR_STMT_RETURN: {
        const cg_ir_expr_t *value = stmt->as.ret.value;
        cg_sum_walk_expr(analysis, state, value);
        if (value != NULL) {
            cg_sum_return_context_t ctx = {analysis, value};
            (void)cg_sum_visit_expr(analysis, state, value, cg_sum_visit_return_source, &ctx, true);
        }
        return;
    }
    case CG_IR_STMT_IF:
        cg_sum_walk_expr(analysis, state, stmt->as.if_stmt.cond);
        return;
    case CG_IR_STMT_WHILE:
        cg_sum_walk_expr(analysis, state, stmt->as.while_stmt.cond);
        return;
    case CG_IR_STMT_FOR:
        cg_sum_walk_expr(analysis, state, stmt->as.for_stmt.cond);
        return;
    case CG_IR_STMT_SWITCH: {
        cg_sum_walk_expr(analysis, state, stmt->as.switch_stmt.cond);
        const cg_ir_case_t *cases = stmt->as.switch_stmt.cases;
        for (size_t case_idx = 0; case_idx < stmt->as.switch_stmt.case_count; case_idx++) {
            for (size_t value_idx = 0; value_idx < cases[case_idx].value_count; value_idx++) {
                cg_sum_walk_expr(analysis, state, cases[case_idx].values[value_idx]);
            }
        }
        return;
    }
    case CG_IR_STMT_BLOCK:
        for (size_t idx = 0; idx < stmt->as.block.count; idx++) {
            cg_sum_walk_stmt(analysis, state, stmt_index, stmt->as.block.stmts[idx]);
        }
        return;
    default:
        /* Empty, jumps, break/continue, and UNKNOWN statements carry no
         * visible operation at this layer. */
        return;
    }
}

/* --- Block transfer --- */

static void cg_sum_seed_entry(cg_sum_analysis_t *analysis, unsigned char *state) {
    for (size_t param = 0; param < analysis->param_count; param++) {
        /* Parameters occupy the first slots (IR order) and incoming value
         * `param` is source index `param`. */
        cg_sum_row_set(state, param, param, analysis->row_bytes);
    }
}

static void cg_sum_transfer(const void *in_state, void *out_state, const cg_cfg_block_t *block,
                            void *user) {
    cg_sum_analysis_t *analysis = (cg_sum_analysis_t *)user;
    unsigned char *state = (unsigned char *)out_state;
    memcpy(state, in_state, analysis->state_bytes);
    if (block->is_entry) {
        cg_sum_seed_entry(analysis, state);
    }
    analysis->block = block->index;
    for (size_t stmt = 0; stmt < block->stmt_count; stmt++) {
        analysis->stmt = stmt;
        cg_sum_walk_stmt(analysis, state, stmt, block->stmts[stmt]);
    }
}

static bool cg_sum_init_state(void *state, void *user) {
    cg_sum_analysis_t *analysis = (cg_sum_analysis_t *)user;
    memset(state, 0, analysis->state_bytes);
    return true;
}

static bool cg_sum_merge_state(void *dst_state, const void *src_state, void *user) {
    cg_sum_analysis_t *analysis = (cg_sum_analysis_t *)user;
    const unsigned char *source = (const unsigned char *)src_state;
    unsigned char *dest = (unsigned char *)dst_state;
    bool changed = false;
    for (size_t idx = 0; idx < analysis->state_bytes; idx++) {
        unsigned char merged = (unsigned char)(dest[idx] | source[idx]);
        changed = changed || merged != dest[idx];
        dest[idx] = merged;
    }
    return changed;
}

/* --- Call-edge discovery (for the processing order) --- */

typedef void (*cg_sum_call_sink_fn)(size_t callee, void *user);

static void cg_sum_sink_calls_expr(const cg_sum_solution_t *solution, const cg_ir_expr_t *expr,
                                   cg_sum_call_sink_fn sink, void *user) {
    if (expr == NULL) {
        return;
    }
    switch (expr->kind) {
    case CG_IR_EXPR_CALL: {
        size_t callee = cg_sum_resolve_callee(solution, expr->as.call.callee);
        if (callee != CG_SUM_NO_FUNCTION) {
            sink(callee, user);
        }
        cg_sum_sink_calls_expr(solution, expr->as.call.callee, sink, user);
        for (size_t arg_idx = 0; arg_idx < expr->as.call.arg_count; arg_idx++) {
            cg_sum_sink_calls_expr(solution, expr->as.call.args[arg_idx], sink, user);
        }
        return;
    }
    case CG_IR_EXPR_ADDR_OF:
    case CG_IR_EXPR_DEREF:
        cg_sum_sink_calls_expr(solution, expr->as.operand, sink, user);
        return;
    case CG_IR_EXPR_CAST:
        cg_sum_sink_calls_expr(solution, expr->as.cast.operand, sink, user);
        return;
    case CG_IR_EXPR_UNARY:
        cg_sum_sink_calls_expr(solution, expr->as.unary.operand, sink, user);
        return;
    case CG_IR_EXPR_FIELD:
        cg_sum_sink_calls_expr(solution, expr->as.field.base, sink, user);
        return;
    case CG_IR_EXPR_INDEX:
        cg_sum_sink_calls_expr(solution, expr->as.index.base, sink, user);
        cg_sum_sink_calls_expr(solution, expr->as.index.index, sink, user);
        return;
    case CG_IR_EXPR_BINARY:
        cg_sum_sink_calls_expr(solution, expr->as.binary.lhs, sink, user);
        cg_sum_sink_calls_expr(solution, expr->as.binary.rhs, sink, user);
        return;
    default:
        return;
    }
}

static void cg_sum_sink_calls_stmt(const cg_sum_solution_t *solution, const cg_ir_stmt_t *stmt,
                                   cg_sum_call_sink_fn sink, void *user) {
    if (stmt == NULL) {
        return;
    }
    switch (stmt->kind) {
    case CG_IR_STMT_DECL:
        if (stmt->as.decl.variable != NULL) {
            cg_sum_sink_calls_expr(solution, stmt->as.decl.variable->initializer, sink, user);
        }
        return;
    case CG_IR_STMT_ASSIGN:
        cg_sum_sink_calls_expr(solution, stmt->as.assign.target, sink, user);
        cg_sum_sink_calls_expr(solution, stmt->as.assign.value, sink, user);
        return;
    case CG_IR_STMT_EXPR:
        cg_sum_sink_calls_expr(solution, stmt->as.expr_stmt.expr, sink, user);
        return;
    case CG_IR_STMT_RETURN:
        cg_sum_sink_calls_expr(solution, stmt->as.ret.value, sink, user);
        return;
    case CG_IR_STMT_IF:
        cg_sum_sink_calls_expr(solution, stmt->as.if_stmt.cond, sink, user);
        return;
    case CG_IR_STMT_WHILE:
        cg_sum_sink_calls_expr(solution, stmt->as.while_stmt.cond, sink, user);
        return;
    case CG_IR_STMT_FOR:
        cg_sum_sink_calls_expr(solution, stmt->as.for_stmt.cond, sink, user);
        return;
    case CG_IR_STMT_SWITCH: {
        cg_sum_sink_calls_expr(solution, stmt->as.switch_stmt.cond, sink, user);
        const cg_ir_case_t *cases = stmt->as.switch_stmt.cases;
        for (size_t case_idx = 0; case_idx < stmt->as.switch_stmt.case_count; case_idx++) {
            for (size_t value_idx = 0; value_idx < cases[case_idx].value_count; value_idx++) {
                cg_sum_sink_calls_expr(solution, cases[case_idx].values[value_idx], sink, user);
            }
        }
        return;
    }
    case CG_IR_STMT_BLOCK:
        for (size_t idx = 0; idx < stmt->as.block.count; idx++) {
            cg_sum_sink_calls_stmt(solution, stmt->as.block.stmts[idx], sink, user);
        }
        return;
    default:
        return;
    }
}

/* --- Processing order: callees first (topological over call edges) --- */

typedef struct cg_sum_order {
    size_t *order;
    size_t order_count;
} cg_sum_order_t;

typedef struct cg_sum_edge_context {
    const cg_sum_solution_t *solution;
    size_t caller;
    size_t *callers;
    size_t *callees;
    size_t edge_count;
    size_t edge_capacity;
    bool oom;
} cg_sum_edge_context_t;

static void cg_sum_collect_callee(size_t callee, void *user) {
    cg_sum_edge_context_t *ctx = (cg_sum_edge_context_t *)user;
    for (size_t idx = 0; idx < ctx->edge_count; idx++) {
        if (ctx->callers[idx] == ctx->caller && ctx->callees[idx] == callee) {
            return;
        }
    }
    if (ctx->edge_count == ctx->edge_capacity) {
        size_t capacity = ctx->edge_capacity == 0 ? 16 : ctx->edge_capacity * 2;
        size_t *grown_callers = (size_t *)realloc(ctx->callers, capacity * sizeof(*grown_callers));
        size_t *grown_callees = (size_t *)realloc(ctx->callees, capacity * sizeof(*grown_callees));
        if (grown_callers == NULL || grown_callees == NULL) {
            ctx->callers = grown_callers != NULL ? grown_callers : ctx->callers;
            ctx->callees = grown_callees != NULL ? grown_callees : ctx->callees;
            ctx->oom = true;
            return;
        }
        ctx->callers = grown_callers;
        ctx->callees = grown_callees;
        ctx->edge_capacity = capacity;
    }
    ctx->callers[ctx->edge_count] = ctx->caller;
    ctx->callees[ctx->edge_count] = callee;
    ctx->edge_count++;
}

/* Kahn topological order over the call edges with callees first (the reverse
 * of caller->callee order): a function is processed once every function it
 * calls has been processed. Functions left in a call cycle keep their place
 * at the end (module order): their in-cycle callees are not yet final, and
 * their summaries stay body-local. */
/* Builds the caller CSR per callee (the callers of each function, for the
 * Kahn decrement): `offsets` holds function_count + 1 entries, `items` the
 * callers in edge order. On failure the allocated parts stay NULL (the
 * caller frees whatever was filled in). */
static bool cg_sum_build_caller_csr(size_t function_count, const cg_sum_edge_context_t *edges,
                                    size_t **offsets_out, size_t **items_out) {
    size_t *offsets = (size_t *)calloc(function_count + 1, sizeof(*offsets));
    if (offsets == NULL) {
        return false;
    }
    for (size_t idx = 0; idx < edges->edge_count; idx++) {
        offsets[edges->callees[idx] + 1]++;
    }
    for (size_t idx = 0; idx < function_count; idx++) {
        offsets[idx + 1] += offsets[idx];
    }
    size_t *items = (size_t *)calloc(edges->edge_count > 0 ? edges->edge_count : 1, sizeof(size_t));
    if (items == NULL) {
        free(offsets);
        return false;
    }
    size_t *cursor = (size_t *)malloc((function_count + 1) * sizeof(*cursor));
    if (cursor == NULL) {
        free(offsets);
        free(items);
        return false;
    }
    memcpy(cursor, offsets, (function_count + 1) * sizeof(*cursor));
    for (size_t idx = 0; idx < edges->edge_count; idx++) {
        items[cursor[edges->callees[idx]]++] = edges->callers[idx];
    }
    free(cursor);
    *offsets_out = offsets;
    *items_out = items;
    return true;
}

static bool cg_sum_compute_order(const cg_sum_solution_t *solution,
                                 const cg_sum_edge_context_t *edges, cg_sum_order_t *order) {
    size_t function_count = solution->summary_count;
    order->order = (size_t *)calloc(function_count > 0 ? function_count : 1, sizeof(size_t));
    if (order->order == NULL) {
        return false;
    }
    size_t *in_degree = (size_t *)calloc(function_count > 0 ? function_count : 1, sizeof(size_t));
    bool *placed = (bool *)calloc(function_count > 0 ? function_count : 1, sizeof(bool));
    size_t *queue = (size_t *)calloc(function_count > 0 ? function_count : 1, sizeof(size_t));
    size_t *caller_offsets = NULL;
    size_t *caller_items = NULL;
    if (in_degree == NULL || placed == NULL || queue == NULL) {
        free(in_degree);
        free(placed);
        free(queue);
        return false;
    }
    /* in_degree[x] = the number of distinct callees of x. */
    for (size_t idx = 0; idx < edges->edge_count; idx++) {
        in_degree[edges->callers[idx]]++;
    }
    bool csr_ok = cg_sum_build_caller_csr(function_count, edges, &caller_offsets, &caller_items);
    if (!csr_ok) {
        free(in_degree);
        free(placed);
        free(queue);
        return false;
    }

    size_t head = 0;
    size_t tail = 0;
    for (size_t idx = 0; idx < function_count; idx++) {
        if (in_degree[idx] == 0) {
            queue[tail++] = idx;
        }
    }
    while (head < tail) {
        size_t current = queue[head++];
        order->order[order->order_count++] = current;
        placed[current] = true;
        for (size_t idx = caller_offsets[current];
             idx < caller_offsets[current + 1] && idx < edges->edge_count; idx++) {
            size_t caller = caller_items[idx];
            if (placed[caller]) {
                continue;
            }
            in_degree[caller]--;
            if (in_degree[caller] == 0) {
                queue[tail++] = caller;
            }
        }
    }
    /* Cycle members and their dependents: module order, summaries partial. */
    for (size_t idx = 0; idx < function_count; idx++) {
        if (!placed[idx]) {
            order->order[order->order_count++] = idx;
        }
    }
    free(in_degree);
    free(placed);
    free(queue);
    free(caller_offsets);
    free(caller_items);
    return true;
}

/* --- Per-function analysis --- */

static void cg_sum_analysis_free_vars(cg_sum_analysis_t *analysis) {
    free((void *)analysis->vars);
    analysis->vars = NULL;
}

/* Runs one function's may-hold analysis and records its facts. */
static bool cg_sum_analyze(cg_sum_analysis_t *analysis) {
    const cg_ir_function_t *func =
        cg_ir_module_function_at(analysis->solution->module, analysis->function);
    analysis->param_count = func != NULL ? func->param_count : 0;
    size_t var_count = func != NULL ? func->param_count + func->local_count : 0;
    analysis->var_count = var_count;
    if (var_count > 0) {
        analysis->vars = (const cg_ir_variable_t **)calloc(var_count, sizeof(*analysis->vars));
        if (analysis->vars == NULL) {
            analysis->oom = true;
            return false;
        }
        for (size_t idx = 0; idx < func->param_count; idx++) {
            analysis->vars[idx] = func->params[idx];
        }
        for (size_t idx = 0; idx < func->local_count; idx++) {
            analysis->vars[func->param_count + idx] = func->locals[idx];
        }
    }
    analysis->width = analysis->param_count + analysis->resources->resource_count +
                      analysis->solution->summary_count;
    analysis->row_bytes = (analysis->width + 7) / 8;
    analysis->state_bytes = var_count > 0 ? var_count * analysis->row_bytes : 0;
    if (analysis->state_bytes == 0) {
        /* A function without variables still analyzes its returns and calls;
         * one unused byte keeps the solver's contract. */
        analysis->state_bytes = 1;
    }
    if (analysis->cfg == NULL) {
        return true;
    }
    cg_df_analysis_t framework;
    memset(&framework, 0, sizeof(framework));
    framework.direction = CG_DF_FORWARD;
    framework.state_size = analysis->state_bytes;
    framework.init = cg_sum_init_state;
    framework.transfer = cg_sum_transfer;
    framework.merge = cg_sum_merge_state;
    framework.user = analysis;
    cg_df_solution_t *solved = cg_df_solve(analysis->cfg, &framework);
    if (solved == NULL) {
        analysis->oom = true;
        return false;
    }
    /* The facts are recorded during the transfers; the per-block states are
     * not queried after the solve. */
    cg_df_solution_free(solved);
    return !analysis->oom;
}

/* --- Summary building --- */

/* Maps a parameter evidence fact to its evidence kind. */
static cg_sum_evidence_kind_t cg_sum_evidence_kind_of(const cg_sum_fact_t *fact) {
    if (fact->kind == CG_SUM_FACT_RELEASED) {
        return CG_SUM_EVIDENCE_RELEASED;
    }
    if (fact->kind == CG_SUM_FACT_FORWARDED) {
        return CG_SUM_EVIDENCE_FORWARDED;
    }
    return CG_SUM_EVIDENCE_READ;
}

/* Fills the per-parameter flags and the evidence CSR (two passes over the
 * facts: count, then fill in recording order through a cursor copy). */
static bool cg_sum_fill_param_evidence(cg_sum_analysis_t *analysis,
                                       cg_sum_function_summary_t *summary) {
    if (analysis->param_count > 0) {
        summary->param_reads = (bool *)calloc(analysis->param_count, sizeof(*summary->param_reads));
        summary->param_releases =
            (bool *)calloc(analysis->param_count, sizeof(*summary->param_releases));
        summary->evidence_offsets =
            (size_t *)calloc(analysis->param_count + 1, sizeof(*summary->evidence_offsets));
        if (summary->param_reads == NULL || summary->param_releases == NULL ||
            summary->evidence_offsets == NULL) {
            return false;
        }
    }
    for (size_t idx = 0; idx < analysis->fact_count; idx++) {
        const cg_sum_fact_t *fact = &analysis->facts[idx];
        if (fact->kind == CG_SUM_FACT_READ) {
            summary->param_reads[fact->param] = true;
            summary->evidence_offsets[fact->param + 1]++;
        } else if (fact->kind == CG_SUM_FACT_RELEASED || fact->kind == CG_SUM_FACT_FORWARDED) {
            summary->param_releases[fact->param] = true;
            summary->evidence_offsets[fact->param + 1]++;
        }
    }
    /* Prefix pass: the offsets become the CSR layout (parameter `param` owns
     * [offsets[param], offsets[param + 1])). */
    size_t evidence_total = 0;
    for (size_t param = 0; param < analysis->param_count; param++) {
        evidence_total += summary->evidence_offsets[param + 1];
        summary->evidence_offsets[param + 1] += summary->evidence_offsets[param];
    }
    if (evidence_total > 0) {
        summary->evidence = (cg_sum_evidence_t *)calloc(evidence_total, sizeof(*summary->evidence));
        if (summary->evidence == NULL) {
            return false;
        }
    }
    /* A function without parameters carries no parameter evidence. */
    if (summary->evidence_offsets == NULL) {
        return true;
    }
    size_t *cursor = (size_t *)malloc((analysis->param_count + 1) * sizeof(*cursor));
    if (cursor == NULL) {
        return false;
    }
    memcpy(cursor, summary->evidence_offsets, (analysis->param_count + 1) * sizeof(*cursor));
    for (size_t idx = 0; idx < analysis->fact_count; idx++) {
        const cg_sum_fact_t *fact = &analysis->facts[idx];
        if (fact->kind != CG_SUM_FACT_READ && fact->kind != CG_SUM_FACT_RELEASED &&
            fact->kind != CG_SUM_FACT_FORWARDED) {
            continue;
        }
        size_t slot = cursor[fact->param]++;
        summary->evidence[slot].kind = cg_sum_evidence_kind_of(fact);
        summary->evidence[slot].site = fact->site;
        summary->evidence[slot].callee = fact->callee;
        summary->evidence[slot].anchor = fact->expr;
    }
    free(cursor);
    return true;
}

/* Fills the return-ownership and call-site consumption linkage entries. */
static bool cg_sum_fill_return_facts(cg_sum_analysis_t *analysis,
                                     cg_sum_function_summary_t *summary) {
    size_t return_count = 0;
    size_t release_count = 0;
    for (size_t idx = 0; idx < analysis->fact_count; idx++) {
        if (analysis->facts[idx].kind == CG_SUM_FACT_RETURN) {
            return_count++;
        } else if (analysis->facts[idx].kind == CG_SUM_FACT_CALL_RELEASE) {
            release_count++;
        }
    }
    if (return_count > 0) {
        summary->returns = (cg_sum_return_t *)calloc(return_count, sizeof(*summary->returns));
        if (summary->returns == NULL) {
            return false;
        }
    }
    if (release_count > 0) {
        summary->releases = (cg_sum_release_t *)calloc(release_count, sizeof(*summary->releases));
        if (summary->releases == NULL) {
            return false;
        }
    }
    size_t return_cursor = 0;
    size_t release_cursor = 0;
    for (size_t idx = 0; idx < analysis->fact_count; idx++) {
        const cg_sum_fact_t *fact = &analysis->facts[idx];
        if (fact->kind == CG_SUM_FACT_RETURN) {
            cg_sum_return_t *entry = &summary->returns[return_cursor++];
            /* A propagated return names its callee; a direct return names
             * its resource (or neither, for an allocation the points-to
             * engine did not turn into a resource). */
            entry->via_callee = fact->callee != CG_SUM_NO_FUNCTION;
            entry->resource = fact->resource;
            entry->callee = fact->callee;
            entry->site = fact->site;
        } else if (fact->kind == CG_SUM_FACT_CALL_RELEASE) {
            cg_sum_release_t *entry = &summary->releases[release_cursor++];
            entry->callee = fact->callee;
            entry->argument = fact->argument;
            entry->resource = fact->resource;
            entry->block = fact->block;
            entry->stmt = fact->stmt;
            entry->site = fact->site;
        }
    }
    summary->returns_owned = return_count > 0;
    summary->return_count = return_count;
    summary->release_count = release_count;
    return true;
}

/* Fills the escaped-resource list: the direct named-allocation return
 * evidence, deduplicated and sorted by resource index (deterministic). The
 * capacity is the number of candidate evidence entries, counted here so the
 * insertion bound stays local. */
static bool cg_sum_fill_escaped(cg_sum_analysis_t *analysis, cg_sum_function_summary_t *summary) {
    size_t capacity = 0;
    for (size_t idx = 0; idx < analysis->fact_count; idx++) {
        const cg_sum_fact_t *fact = &analysis->facts[idx];
        if (fact->kind == CG_SUM_FACT_RETURN && fact->resource != CG_SUM_NO_RESOURCE) {
            capacity++;
        }
    }
    size_t *escaped = (size_t *)calloc(capacity > 0 ? capacity : 1, sizeof(size_t));
    if (escaped == NULL) {
        return false;
    }
    size_t escaped_count = 0;
    for (size_t idx = 0; idx < analysis->fact_count; idx++) {
        const cg_sum_fact_t *fact = &analysis->facts[idx];
        if (fact->kind != CG_SUM_FACT_RETURN || fact->resource == CG_SUM_NO_RESOURCE) {
            continue;
        }
        bool known = false;
        for (size_t esc = 0; esc < escaped_count; esc++) {
            if (escaped[esc] == fact->resource) {
                known = true;
                break;
            }
        }
        if (known) {
            continue;
        }
        /* Insert in ascending resource order. */
        size_t position = escaped_count;
        while (position > 0 && escaped[position - 1] > fact->resource) {
            escaped[position] = escaped[position - 1];
            position--;
        }
        escaped[position] = fact->resource;
        escaped_count++;
    }
    summary->escaped = escaped;
    summary->escaped_count = escaped_count;
    return true;
}

static bool cg_sum_build_summary(cg_sum_solution_t *solution, cg_sum_analysis_t *analysis) {
    cg_sum_function_summary_t *summary = &solution->summaries[analysis->function];
    summary->function = analysis->function;
    summary->param_count = analysis->param_count;
    return cg_sum_fill_param_evidence(analysis, summary) &&
           cg_sum_fill_return_facts(analysis, summary) && cg_sum_fill_escaped(analysis, summary);
}

/* --- Public API --- */

/* True when every non-NULL CFG belongs to the function at the same index
 * and no function appears twice. */
static bool cg_sum_validate_cfgs(const cg_ir_module_t *module, const cg_cfg_t *const *cfgs,
                                 size_t cfg_count) {
    for (size_t idx = 0; idx < cfg_count; idx++) {
        const cg_cfg_t *cfg = cfgs[idx];
        if (cfg == NULL) {
            continue;
        }
        const cg_ir_function_t *func = cg_ir_module_function_at(module, idx);
        if (func == NULL || cfg->function != func) {
            return false;
        }
        for (size_t other = 0; other < idx; other++) {
            if (cfgs[other] != NULL && cfgs[other]->function == func) {
                return false;
            }
        }
    }
    return true;
}

/* Collects the distinct caller->callee call edges (the processing order's
 * input) into `edges`. Returns false on allocation failure. */
static bool cg_sum_collect_edges(const cg_sum_solution_t *solution, const cg_cfg_t *const *cfgs,
                                 size_t cfg_count, cg_sum_edge_context_t *edges) {
    for (size_t idx = 0; idx < cfg_count && !edges->oom; idx++) {
        edges->caller = idx;
        const cg_cfg_t *cfg = cfgs[idx];
        if (cfg == NULL) {
            continue;
        }
        for (size_t block = 0; block < cfg->block_count && !edges->oom; block++) {
            for (size_t stmt = 0; stmt < cfg->blocks[block].stmt_count && !edges->oom; stmt++) {
                cg_sum_sink_calls_stmt(solution, cfg->blocks[block].stmts[stmt],
                                       cg_sum_collect_callee, edges);
            }
        }
    }
    return !edges->oom;
}

cg_sum_solution_t *cg_sum_solve(const cg_ir_module_t *module, const cg_cfg_t *const *cfgs,
                                size_t cfg_count, const cg_resource_solution_t *resources) {
    if (module == NULL || resources == NULL || (cfgs == NULL && cfg_count > 0)) {
        return NULL;
    }
    size_t function_count = cg_ir_module_function_count(module);
    if (cfg_count != function_count) {
        return NULL;
    }
    cg_sum_solution_t *solution = (cg_sum_solution_t *)calloc(1, sizeof(*solution));
    if (solution == NULL) {
        return NULL;
    }
    solution->module = module;
    solution->resources = resources;
    solution->cfgs = cfgs;
    solution->cfg_count = cfg_count;
    solution->summary_count = cfg_count;
    if (cfg_count > 0) {
        solution->summaries =
            (cg_sum_function_summary_t *)calloc(cfg_count, sizeof(*solution->summaries));
        if (solution->summaries == NULL) {
            cg_sum_solution_free(solution);
            return NULL;
        }
    }
    /* CFG contract: every non-NULL CFG belongs to the function at the same
     * index, and no function appears twice. */
    if (!cg_sum_validate_cfgs(module, cfgs, cfg_count)) {
        cg_sum_solution_free(solution);
        return NULL;
    }

    /* Call edges for the processing order. */
    cg_sum_edge_context_t edges;
    memset(&edges, 0, sizeof(edges));
    edges.solution = solution;
    bool oom = !cg_sum_collect_edges(solution, cfgs, cfg_count, &edges);
    cg_sum_order_t order;
    memset(&order, 0, sizeof(order));
    bool ordered = !oom && cg_sum_compute_order(solution, &edges, &order);
    free(edges.callers);
    free(edges.callees);

    if (ordered) {
        for (size_t idx = 0; idx < order.order_count && !oom; idx++) {
            size_t function = order.order[idx];
            cg_sum_analysis_t analysis;
            memset(&analysis, 0, sizeof(analysis));
            analysis.solution = solution;
            analysis.resources = resources;
            analysis.cfg = cfgs[function];
            analysis.function = function;
            bool analyzed = cg_sum_analyze(&analysis) && !analysis.oom &&
                            cg_sum_build_summary(solution, &analysis);
            free(analysis.facts);
            cg_sum_analysis_free_vars(&analysis);
            oom = oom || analysis.oom || !analyzed;
        }
    }
    free(order.order);
    if (oom) {
        cg_sum_solution_free(solution);
        return NULL;
    }
    solution->converged = true;
    return solution;
}

void cg_sum_solution_free(cg_sum_solution_t *solution) {
    if (solution == NULL) {
        return;
    }
    if (solution->summaries != NULL) {
        for (size_t idx = 0; idx < solution->summary_count; idx++) {
            cg_sum_function_summary_t *summary = &solution->summaries[idx];
            free(summary->param_reads);
            free(summary->param_releases);
            free(summary->evidence);
            free(summary->evidence_offsets);
            free(summary->returns);
            free(summary->releases);
            free(summary->escaped);
        }
        free(solution->summaries);
    }
    free(solution);
}

/* --- Queries --- */

const cg_sum_function_summary_t *cg_sum_at(const cg_sum_solution_t *solution, size_t function) {
    if (solution == NULL || solution->summaries == NULL || function >= solution->summary_count) {
        return NULL;
    }
    return &solution->summaries[function];
}

bool cg_sum_param_releases(const cg_sum_solution_t *solution, size_t function, size_t param) {
    const cg_sum_function_summary_t *summary = cg_sum_at(solution, function);
    if (summary == NULL || summary->param_releases == NULL || param >= summary->param_count) {
        return false;
    }
    return summary->param_releases[param];
}

bool cg_sum_param_reads(const cg_sum_solution_t *solution, size_t function, size_t param) {
    const cg_sum_function_summary_t *summary = cg_sum_at(solution, function);
    if (summary == NULL || summary->param_reads == NULL || param >= summary->param_count) {
        return false;
    }
    return summary->param_reads[param];
}

bool cg_sum_returns_owned(const cg_sum_solution_t *solution, size_t function) {
    const cg_sum_function_summary_t *summary = cg_sum_at(solution, function);
    return summary != NULL && summary->returns_owned;
}

size_t cg_sum_param_evidence_count(const cg_sum_solution_t *solution, size_t function,
                                   size_t param) {
    const cg_sum_function_summary_t *summary = cg_sum_at(solution, function);
    if (summary == NULL || summary->evidence_offsets == NULL || param >= summary->param_count) {
        return 0;
    }
    return summary->evidence_offsets[param + 1] - summary->evidence_offsets[param];
}

const cg_sum_evidence_t *cg_sum_param_evidence_at(const cg_sum_solution_t *solution,
                                                  size_t function, size_t param, size_t position) {
    const cg_sum_function_summary_t *summary = cg_sum_at(solution, function);
    if (summary == NULL || summary->evidence == NULL || summary->evidence_offsets == NULL ||
        param >= summary->param_count) {
        return NULL;
    }
    size_t begin = summary->evidence_offsets[param];
    if (position >= summary->evidence_offsets[param + 1] - begin) {
        return NULL;
    }
    return &summary->evidence[begin + position];
}

size_t cg_sum_return_count(const cg_sum_solution_t *solution, size_t function) {
    const cg_sum_function_summary_t *summary = cg_sum_at(solution, function);
    return summary != NULL ? summary->return_count : 0;
}

const cg_sum_return_t *cg_sum_return_at(const cg_sum_solution_t *solution, size_t function,
                                        size_t position) {
    const cg_sum_function_summary_t *summary = cg_sum_at(solution, function);
    if (summary == NULL || summary->returns == NULL || position >= summary->return_count) {
        return NULL;
    }
    return &summary->returns[position];
}

size_t cg_sum_release_count(const cg_sum_solution_t *solution, size_t function) {
    const cg_sum_function_summary_t *summary = cg_sum_at(solution, function);
    return summary != NULL ? summary->release_count : 0;
}

const cg_sum_release_t *cg_sum_release_at(const cg_sum_solution_t *solution, size_t function,
                                          size_t position) {
    const cg_sum_function_summary_t *summary = cg_sum_at(solution, function);
    if (summary == NULL || summary->releases == NULL || position >= summary->release_count) {
        return NULL;
    }
    return &summary->releases[position];
}

bool cg_sum_escapes(const cg_sum_solution_t *solution, size_t function, size_t resource) {
    const cg_sum_function_summary_t *summary = cg_sum_at(solution, function);
    if (summary == NULL || summary->escaped == NULL) {
        return false;
    }
    for (size_t idx = 0; idx < summary->escaped_count; idx++) {
        if (summary->escaped[idx] == resource) {
            return true;
        }
    }
    return false;
}

/* --- Explanations --- */

/* A growable text buffer for explanation building. */
typedef struct cg_sum_buffer {
    char *items;
    size_t count;
    size_t capacity;
    bool oom;
} cg_sum_buffer_t;

static bool cg_sum_buffer_reserve(cg_sum_buffer_t *buffer, size_t needed) {
    if (needed <= buffer->capacity) {
        return true;
    }
    size_t new_capacity = buffer->capacity == 0 ? 64 : buffer->capacity;
    while (new_capacity < needed) {
        if (new_capacity > SIZE_MAX / 2) {
            buffer->oom = true;
            return false;
        }
        new_capacity *= 2;
    }
    char *grown = (char *)realloc(buffer->items, new_capacity);
    if (grown == NULL) {
        buffer->oom = true;
        return false;
    }
    buffer->items = grown;
    buffer->capacity = new_capacity;
    return true;
}

static bool cg_sum_buffer_append(cg_sum_buffer_t *buffer, const char *text) {
    size_t length = strlen(text);
    if (!cg_sum_buffer_reserve(buffer, buffer->count + length + 1)) {
        return false;
    }
    memcpy(buffer->items + buffer->count, text, length + 1);
    buffer->count += length;
    return true;
}

static bool cg_sum_buffer_appendf(cg_sum_buffer_t *buffer, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int needed = vsnprintf(NULL, 0, format, args);
    va_end(args);
    if (needed < 0 || !cg_sum_buffer_reserve(buffer, buffer->count + (size_t)needed + 1)) {
        buffer->oom = true;
        return false;
    }
    va_start(args, format);
    (void)vsnprintf(buffer->items + buffer->count, (size_t)needed + 1, format, args);
    va_end(args);
    buffer->count += (size_t)needed;
    return true;
}

/* Appends a span's source location: "file:line:column" when the span carries
 * a file, else "line N". */
static void cg_sum_append_location(cg_sum_buffer_t *buffer, cg_ir_span_t span) {
    if (span.begin.file != NULL) {
        (void)cg_sum_buffer_appendf(buffer, "%s:%u:%u", span.begin.file, span.begin.line,
                                    span.begin.column);
    } else {
        (void)cg_sum_buffer_appendf(buffer, "line %u", span.begin.line);
    }
}

/* The borrowed function name of an operation call, or NULL when the call is
 * not a plain function reference. */
static const char *cg_sum_operation_name(const cg_ir_expr_t *call) {
    if (call == NULL || call->kind != CG_IR_EXPR_CALL) {
        return NULL;
    }
    const cg_ir_expr_t *callee = call->as.call.callee;
    if (callee == NULL || callee->kind != CG_IR_EXPR_FUNC_REF) {
        return NULL;
    }
    return callee->as.func_ref.func_name;
}

/* The borrowed name of the module function at `index`, or NULL. */
static const char *cg_sum_function_name(const cg_sum_solution_t *solution, size_t index) {
    if (index == CG_SUM_NO_FUNCTION || index >= cg_ir_module_function_count(solution->module)) {
        return NULL;
    }
    const cg_ir_function_t *func = cg_ir_module_function_at(solution->module, index);
    return func != NULL ? func->name : NULL;
}

static const char *cg_sum_alloc_kind_name(cg_resource_alloc_kind_t kind) {
    switch (kind) {
    case CG_RESOURCE_ALLOC_MALLOC:
        return "malloc";
    case CG_RESOURCE_ALLOC_CALLOC:
        return "calloc";
    case CG_RESOURCE_ALLOC_REALLOC:
        return "realloc";
    }
    return "allocation";
}

/* Appends one release clause of a parameter: the release operation or the
 * forwarding callee, with the evidence site. */
static void cg_sum_explain_release_clause(cg_sum_buffer_t *buffer,
                                          const cg_sum_solution_t *solution,
                                          const cg_sum_evidence_t *evidence, bool first) {
    if (evidence->kind == CG_SUM_EVIDENCE_FORWARDED) {
        const char *name = cg_sum_function_name(solution, evidence->callee);
        (void)cg_sum_buffer_appendf(buffer,
                                    first ? "released through %s at " : "; also through %s at ",
                                    name != NULL ? name : "call");
    } else {
        const char *name = cg_sum_operation_name(evidence->anchor);
        (void)cg_sum_buffer_appendf(buffer, first ? "released by %s at " : "; also by %s at ",
                                    name != NULL ? name : "operation");
    }
    cg_sum_append_location(buffer, evidence->site);
}

static void cg_sum_explain_parameter(cg_sum_buffer_t *buffer, const cg_sum_solution_t *solution,
                                     const cg_sum_function_summary_t *summary, size_t param) {
    (void)cg_sum_buffer_appendf(buffer, "  parameter %zu: ", param);
    bool released = summary->param_releases != NULL && summary->param_releases[param];
    bool read = summary->param_reads != NULL && summary->param_reads[param];
    if (!released && !read) {
        (void)cg_sum_buffer_append(buffer, "unused\n");
        return;
    }
    bool first = true;
    size_t count = cg_sum_param_evidence_count(solution, summary->function, param);
    for (size_t pos = 0; pos < count; pos++) {
        const cg_sum_evidence_t *evidence =
            cg_sum_param_evidence_at(solution, summary->function, param, pos);
        if (evidence == NULL || evidence->kind == CG_SUM_EVIDENCE_READ) {
            continue;
        }
        cg_sum_explain_release_clause(buffer, solution, evidence, first);
        first = false;
    }
    if (read) {
        for (size_t pos = 0; pos < count; pos++) {
            const cg_sum_evidence_t *evidence =
                cg_sum_param_evidence_at(solution, summary->function, param, pos);
            if (evidence != NULL && evidence->kind == CG_SUM_EVIDENCE_READ) {
                (void)cg_sum_buffer_appendf(buffer, first ? "read at " : "; read at ");
                cg_sum_append_location(buffer, evidence->site);
                break;
            }
        }
        if (!released) {
            (void)cg_sum_buffer_append(buffer, " (borrowed)");
        }
    }
    (void)cg_sum_buffer_append(buffer, "\n");
}

static void cg_sum_explain_parameters(cg_sum_buffer_t *buffer, const cg_sum_solution_t *solution,
                                      const cg_sum_function_summary_t *summary) {
    for (size_t param = 0; param < summary->param_count; param++) {
        cg_sum_explain_parameter(buffer, solution, summary, param);
    }
}

static void cg_sum_explain_returns(cg_sum_buffer_t *buffer, const cg_sum_solution_t *solution,
                                   const cg_sum_function_summary_t *summary) {
    if (!summary->returns_owned) {
        return;
    }
    for (size_t pos = 0; pos < summary->return_count; pos++) {
        const cg_sum_return_t *entry = cg_sum_return_at(solution, summary->function, pos);
        if (entry == NULL) {
            continue;
        }
        if (entry->via_callee) {
            const char *name = cg_sum_function_name(solution, entry->callee);
            (void)cg_sum_buffer_appendf(buffer, "  returns ownership transferred from %s at ",
                                        name != NULL ? name : "callee");
            cg_sum_append_location(buffer, entry->site);
            (void)cg_sum_buffer_append(buffer, "\n");
            continue;
        }
        const cg_resource_t *resource = cg_resource_at(solution->resources, entry->resource);
        (void)cg_sum_buffer_append(buffer, "  returns a newly allocated resource");
        if (resource != NULL) {
            (void)cg_sum_buffer_appendf(buffer, " (%s at ",
                                        cg_sum_alloc_kind_name(resource->alloc_kind));
            cg_sum_append_location(buffer, resource->site);
            (void)cg_sum_buffer_append(buffer, ")");
        }
        (void)cg_sum_buffer_append(buffer, "\n");
    }
}

static void cg_sum_explain_releases(cg_sum_buffer_t *buffer, const cg_sum_solution_t *solution,
                                    const cg_sum_function_summary_t *summary) {
    for (size_t pos = 0; pos < summary->release_count; pos++) {
        const cg_sum_release_t *entry = cg_sum_release_at(solution, summary->function, pos);
        if (entry == NULL) {
            continue;
        }
        const char *name = cg_sum_function_name(solution, entry->callee);
        (void)cg_sum_buffer_appendf(buffer, "  call at ");
        cg_sum_append_location(buffer, entry->site);
        (void)cg_sum_buffer_appendf(buffer, " may release resource %zu through %s parameter %zu\n",
                                    entry->resource, name != NULL ? name : "callee",
                                    entry->argument);
    }
}

char *cg_sum_explain(const cg_sum_solution_t *solution, size_t function) {
    const cg_sum_function_summary_t *summary = cg_sum_at(solution, function);
    if (summary == NULL) {
        return NULL;
    }
    cg_sum_buffer_t buffer;
    memset(&buffer, 0, sizeof(buffer));
    const char *name = cg_sum_function_name(solution, function);
    (void)cg_sum_buffer_appendf(&buffer, "Function %s:\n", name != NULL ? name : "?");
    cg_sum_explain_parameters(&buffer, solution, summary);
    cg_sum_explain_returns(&buffer, solution, summary);
    cg_sum_explain_releases(&buffer, solution, summary);
    if (buffer.oom) {
        free(buffer.items);
        return NULL;
    }
    return buffer.items;
}