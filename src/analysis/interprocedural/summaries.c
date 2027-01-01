#include "cguard/summaries.h"

#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/contracts.h"
#include "cguard/escape.h"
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
 * variable marks it read; a store through such a variable marks it written
 * and escapes the function's own resources stored into it; a store into
 * global storage escapes the function's own resources into the global, and a
 * store into the field slot of the function's own object records a
 * field-escape candidate that is kept only when the base resource itself
 * escapes; an allocation whose object flows to a return marks the return
 * owned; a call site passing such a variable to a consuming callee records
 * both the forwarding (the caller's parameter is released through the call)
 * and the consumption linkage (the call releases the resource the argument
 * may reference). Calls whose callee stays unknown (external names, indirect
 * calls with an empty or incomplete function-pointer may-set, unclassifiable
 * callee expressions, body-less declarations without a contract model)
 * record an unresolved call site and escape their pointer arguments — unless
 * a built-in contract model covers the callee: a contracted call's ownership
 * behavior is modeled (its release/alloc recognition happens in the ownership
 * layer), it records no unresolved call site, and arguments passed to its
 * contracted parameters neither escape nor consume (borrowed parameters only
 * read; consumed parameters are handled by the release recognition). A call
 * that is also a callback registration (a function-pointer argument) escapes
 * every argument past the contract's declarations: the registered callback
 * can make the callee retain its arguments beyond the call.
 *
 * The state lives in a fixed bitset (one row of source bits per variable,
 * row-aligned so merges are byte-wise ORs); assignments kill the target row,
 * the entry block seeds the parameters with their incoming values, and block
 * entries merge predecessors with OR. The generic worklist solver drives the
 * analysis to its least fixed point — the lattice is finite and the transfer
 * monotone, so the result is unique and deterministic.
 *
 * The strongly connected components of the call graph (calls resolved through
 * a function pointer count as direct edges) are processed callee-first: an
 * SCC is analyzed only after every SCC it calls. Within an SCC, the member
 * summaries are iterated to the least fixed point with a deterministic FIFO
 * worklist: a rebuilt summary that differs from the stored one invalidates
 * the member's in-SCC callers, which are re-enqueued and re-analyzed. The
 * summary map is monotone in the callee summaries it reads, so the iteration
 * converges; summaries can understate consumption and owned returns, never
 * invent them.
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

/* Sentinel for the Tarjan discovery index of an unvisited function. */
#define CG_SUM_SCC_UNVISITED ((size_t)-1)

typedef enum cg_sum_fact_kind {
    /* The body reads the incoming value of `param` (anchor: the use). */
    CG_SUM_FACT_READ = 0,
    /* A release operation in the body acts on the incoming value of `param`. */
    CG_SUM_FACT_RELEASED,
    /* The value is forwarded to a call site of a consuming callee. */
    CG_SUM_FACT_FORWARDED,
    /* The body writes through the incoming value of `param` (anchor: the
     * store target). */
    CG_SUM_FACT_WRITE,
    /* A call site may release `resource` through the callee's argument. */
    CG_SUM_FACT_CALL_RELEASE,
    /* A return statement returns an owned resource (direct allocation) or a
     * callee's owned return (propagated). */
    CG_SUM_FACT_RETURN,
    /* One of the function's own resources is stored into the object an
     * out-parameter may point to (`param` names the out-parameter). */
    CG_SUM_FACT_ESCAPE_OUT_PARAM,
    /* One of the function's own resources is passed to an external or
     * unresolved callee. */
    CG_SUM_FACT_ESCAPE_EXTERNAL,
    /* One of the function's own resources is stored into global storage
     * (`global` names the global variable). */
    CG_SUM_FACT_ESCAPE_GLOBAL,
    /* One of the function's own resources is stored into the field slot of
     * the function's own object (`base_resource` names the base, kept only
     * when the base escapes; `field_index` names the slot). */
    CG_SUM_FACT_ESCAPE_FIELD,
    /* One of the function's own resources is passed to an external or
     * unresolved callee registered with a function-pointer callback. */
    CG_SUM_FACT_ESCAPE_CALLBACK,
    /* One of the function's own resources is passed to a new thread as the
     * context argument of a thread-spawn call. */
    CG_SUM_FACT_ESCAPE_THREAD,
    /* A call site whose callee stays unknown (explicit uncertainty). */
    CG_SUM_FACT_UNRESOLVED_CALL,
} cg_sum_fact_kind_t;

typedef struct cg_sum_fact {
    cg_sum_fact_kind_t kind;
    /* READ/RELEASED/FORWARDED/WRITE: the parameter index. ESCAPE_OUT_PARAM:
     * the out-parameter index. */
    size_t param;
    /* CALL_RELEASE/RETURN/ESCAPE_*: the resource, or CG_SUM_NO_RESOURCE for
     * propagated returns and unnamed allocations. */
    size_t resource;
    /* CALL_RELEASE: the callee's argument index. */
    size_t argument;
    /* FORWARDED/CALL_RELEASE: the consuming callee; RETURN (propagated): the
     * callee whose owned return propagates. CG_SUM_NO_FUNCTION otherwise. */
    size_t callee;
    /* CALL_RELEASE: the caller block and statement index of the call site. */
    size_t block;
    size_t stmt;
    /* ESCAPE_GLOBAL: the module index of the global variable the resource is
     * stored into; CG_ESCAPE_NO_TARGET otherwise. */
    size_t global;
    /* ESCAPE_FIELD: the resource whose field slot receives the value (the
     * base whose escape keeps the fact); CG_SUM_NO_RESOURCE otherwise. */
    size_t base_resource;
    /* ESCAPE_FIELD: the field slot index within the base's type;
     * CG_ESCAPE_NO_TARGET otherwise. */
    size_t field_index;
    /* ESCAPE_EXTERNAL/ESCAPE_CALLBACK/UNRESOLVED_CALL: the external callee
     * name, or NULL when the target is wholly unknown. */
    const char *external_name;
    /* UNRESOLVED_CALL: the call goes through a function pointer. */
    bool indirect;
    /* Anchor expression the fact was recorded at (deduplication key part). */
    const cg_ir_expr_t *expr;
    cg_ir_span_t site;
} cg_sum_fact_t;

/* The function-pointer may-set of one function (built by the solve; see the
 * function-pointer may-set section below). */
typedef struct cg_sum_fp_map cg_sum_fp_map_t;

/* The per-function analysis context. */
typedef struct cg_sum_analysis {
    const cg_sum_solution_t *solution;
    const cg_resource_solution_t *resources;
    /* Borrowed user contract registry the allocator/release recognizers and
     * the external-call contract lookups are consulted under (NULL =
     * built-in models alone); shared by every function's analysis. */
    const cg_contract_registry_t *contracts;
    const cg_cfg_t *cfg;
    size_t function;
    /* Variable slots: the function's parameters then its locals (IR order). */
    const cg_ir_variable_t **vars;
    size_t var_count;
    size_t param_count;
    /* The function's function-pointer may-set (borrowed from the solve). */
    const cg_sum_fp_map_t *fp_map;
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

/* --- Name and span comparison --- */

static bool cg_sum_name_equal(const char *left, const char *right) {
    if (left == right) {
        return true;
    }
    if (left == NULL || right == NULL) {
        return false;
    }
    return strcmp(left, right) == 0;
}

static bool cg_sum_loc_equal(const cg_ir_loc_t *left, const cg_ir_loc_t *right) {
    return cg_sum_name_equal(left->file, right->file) && left->line == right->line &&
           left->column == right->column;
}

static bool cg_sum_span_equal(const cg_ir_span_t *left, const cg_ir_span_t *right) {
    return cg_sum_loc_equal(&left->begin, &right->begin) &&
           cg_sum_loc_equal(&left->end, &right->end);
}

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
           left->callee == right->callee && left->global == right->global &&
           left->base_resource == right->base_resource && left->field_index == right->field_index &&
           left->indirect == right->indirect && left->expr == right->expr &&
           cg_sum_name_equal(left->external_name, right->external_name);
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
static size_t cg_sum_var_slot(const cg_ir_variable_t **vars, size_t var_count,
                              const cg_ir_variable_t *var) {
    if (var == NULL) {
        return SIZE_MAX;
    }
    for (size_t idx = 0; idx < var_count; idx++) {
        if (vars[idx] == var) {
            return idx;
        }
    }
    return SIZE_MAX;
}

static size_t cg_sum_find_slot(const cg_sum_analysis_t *analysis, const cg_ir_variable_t *var) {
    return cg_sum_var_slot(analysis->vars, analysis->var_count, var);
}

/* The module index of the global variable `variable`, or CG_ESCAPE_NO_TARGET
 * when the module declares no such global. */
static size_t cg_sum_find_global(const cg_sum_analysis_t *analysis,
                                 const cg_ir_variable_t *variable) {
    const cg_ir_module_t *module = analysis->solution->module;
    for (size_t idx = 0; idx < cg_ir_module_global_count(module); idx++) {
        if (cg_ir_module_global_at(module, idx) == variable) {
            return idx;
        }
    }
    return CG_ESCAPE_NO_TARGET;
}

/* The number of variables (parameters then locals) of `func`. */
static size_t cg_sum_var_count(const cg_ir_function_t *func) {
    return func != NULL ? func->param_count + func->local_count : 0;
}

/* Fills `vars` (of capacity `count`) with the function's parameters then its
 * locals (IR order). */
static void cg_sum_fill_vars(const cg_ir_function_t *func, const cg_ir_variable_t **vars,
                             size_t count) {
    if (func == NULL || count == 0) {
        return;
    }
    for (size_t idx = 0; idx < func->param_count; idx++) {
        vars[idx] = func->params[idx];
    }
    for (size_t idx = 0; idx < func->local_count; idx++) {
        vars[func->param_count + idx] = func->locals[idx];
    }
}

/* The module function index whose name matches `name`, or CG_SUM_NO_FUNCTION
 * (unknown names are external). */
static size_t cg_sum_find_module_function(const cg_ir_module_t *module, const char *name) {
    if (name == NULL) {
        return CG_SUM_NO_FUNCTION;
    }
    size_t count = cg_ir_module_function_count(module);
    for (size_t idx = 0; idx < count; idx++) {
        const cg_ir_function_t *func = cg_ir_module_function_at(module, idx);
        if (func != NULL && cg_sum_name_equal(func->name, name)) {
            return idx;
        }
    }
    return CG_SUM_NO_FUNCTION;
}

/* The resource whose allocation call is `call`, or CG_SUM_NO_RESOURCE
 * (an allocator call outside the value or store positions has no heap object,
 * hence no resource). */
static size_t cg_sum_resource_of_call(const cg_sum_analysis_t *analysis, const cg_ir_expr_t *call) {
    for (size_t idx = 0; idx < analysis->resources->resource_count; idx++) {
        const cg_resource_t *resource = cg_resource_at(analysis->resources, idx);
        if (resource != NULL && resource->call == call) {
            return idx;
        }
    }
    return CG_SUM_NO_RESOURCE;
}

/* The expression a call's callee reduces to: casts and dereferences of the
 * callee expression are transparent (`(*fp)(x)` calls fp). */
static const cg_ir_expr_t *cg_sum_strip_call_target(const cg_ir_expr_t *expr) {
    while (expr != NULL) {
        if (expr->kind == CG_IR_EXPR_CAST) {
            expr = expr->as.cast.operand;
        } else if (expr->kind == CG_IR_EXPR_DEREF) {
            expr = expr->as.operand;
        } else {
            break;
        }
    }
    return expr;
}

/* --- Function-pointer may-sets ---
 *
 * The function references a body assigns (or declares with) to its
 * function-pointer variables, flow-insensitively within the body. A pointer
 * assigned or passed by another function does not contribute, so calls
 * through such pointers stay unresolved.
 */

typedef struct cg_sum_fp_target {
    /* Module function index, or CG_SUM_NO_FUNCTION for an external name. */
    size_t function;
    /* Borrowed callee name. */
    const char *name;
} cg_sum_fp_target_t;

struct cg_sum_fp_map {
    /* Parallel arrays: one (variable slot, target) pair per binding. */
    size_t *slots;
    cg_sum_fp_target_t *targets;
    size_t count;
    size_t capacity;
    bool oom;
};

static bool cg_sum_fp_add(cg_sum_fp_map_t *map, size_t slot, size_t function, const char *name) {
    for (size_t idx = 0; idx < map->count; idx++) {
        if (map->slots[idx] == slot && map->targets[idx].function == function &&
            cg_sum_name_equal(map->targets[idx].name, name)) {
            return true;
        }
    }
    if (map->count == map->capacity) {
        size_t capacity = map->capacity == 0 ? 8 : map->capacity * 2;
        size_t *grown_slots = (size_t *)realloc(map->slots, capacity * sizeof(*grown_slots));
        if (grown_slots == NULL) {
            map->oom = true;
            return false;
        }
        map->slots = grown_slots;
        cg_sum_fp_target_t *grown_targets =
            (cg_sum_fp_target_t *)realloc(map->targets, capacity * sizeof(*grown_targets));
        if (grown_targets == NULL) {
            map->oom = true;
            return false;
        }
        map->targets = grown_targets;
        map->capacity = capacity;
    }
    map->slots[map->count] = slot;
    map->targets[map->count].function = function;
    map->targets[map->count].name = name;
    map->count++;
    return true;
}

/* Records one function-pointer binding: `target` (a plain variable) takes the
 * function `value` references (casts transparent). */
static bool cg_sum_record_fp_binding(const cg_ir_module_t *module, cg_sum_fp_map_t *map,
                                     const cg_ir_variable_t **vars, size_t var_count,
                                     const cg_ir_variable_t *target, const cg_ir_expr_t *value) {
    if (target == NULL || value == NULL) {
        return true;
    }
    size_t slot = cg_sum_var_slot(vars, var_count, target);
    if (slot == SIZE_MAX) {
        return true;
    }
    const cg_ir_expr_t *referenced = cg_sum_strip_call_target(value);
    if (referenced == NULL || referenced->kind != CG_IR_EXPR_FUNC_REF) {
        return true;
    }
    const char *name = referenced->as.func_ref.func_name;
    if (name == NULL) {
        return true;
    }
    return cg_sum_fp_add(map, slot, cg_sum_find_module_function(module, name), name);
}

/* Walks one statement for function-pointer bindings: declarations and
 * assignments bind; structural statements contribute nothing (their bodies
 * live in separate blocks). A nested block statement is walked defensively. */
static void cg_sum_collect_fp_stmt(const cg_ir_module_t *module, cg_sum_fp_map_t *map,
                                   const cg_ir_variable_t **vars, size_t var_count,
                                   const cg_ir_stmt_t *stmt) {
    if (stmt == NULL) {
        return;
    }
    switch (stmt->kind) {
    case CG_IR_STMT_DECL: {
        const cg_ir_variable_t *var = stmt->as.decl.variable;
        (void)cg_sum_record_fp_binding(module, map, vars, var_count, var,
                                       var != NULL ? var->initializer : NULL);
        return;
    }
    case CG_IR_STMT_ASSIGN: {
        const cg_ir_expr_t *target = stmt->as.assign.target;
        const cg_ir_variable_t *target_var =
            target != NULL && target->kind == CG_IR_EXPR_VAR_REF ? target->as.var : NULL;
        (void)cg_sum_record_fp_binding(module, map, vars, var_count, target_var,
                                       stmt->as.assign.value);
        return;
    }
    case CG_IR_STMT_BLOCK:
        for (size_t idx = 0; idx < stmt->as.block.count; idx++) {
            cg_sum_collect_fp_stmt(module, map, vars, var_count, stmt->as.block.stmts[idx]);
        }
        return;
    default:
        return;
    }
}

/* Builds the per-function function-pointer may-sets. Returns the array (one
 * map per function) or NULL on allocation failure (the filled parts are
 * freed). */
static cg_sum_fp_map_t *cg_sum_build_fp_maps(const cg_ir_module_t *module,
                                             const cg_cfg_t *const *cfgs, size_t cfg_count) {
    cg_sum_fp_map_t *maps = (cg_sum_fp_map_t *)calloc(cfg_count > 0 ? cfg_count : 1, sizeof(*maps));
    if (maps == NULL) {
        return NULL;
    }
    for (size_t idx = 0; idx < cfg_count; idx++) {
        const cg_cfg_t *cfg = cfgs[idx];
        if (cfg == NULL) {
            continue;
        }
        const cg_ir_function_t *func = cg_ir_module_function_at(module, idx);
        size_t var_count = cg_sum_var_count(func);
        const cg_ir_variable_t **vars = NULL;
        if (var_count > 0) {
            vars = (const cg_ir_variable_t **)calloc(var_count, sizeof(*vars));
            if (vars == NULL) {
                goto fail;
            }
            cg_sum_fill_vars(func, vars, var_count);
        }
        for (size_t block = 0; block < cfg->block_count; block++) {
            for (size_t stmt = 0; stmt < cfg->blocks[block].stmt_count; stmt++) {
                cg_sum_collect_fp_stmt(module, &maps[idx], vars, var_count,
                                       cfg->blocks[block].stmts[stmt]);
            }
        }
        free((void *)vars);
        if (maps[idx].oom) {
            goto fail;
        }
    }
    return maps;
fail:
    for (size_t idx = 0; idx < cfg_count; idx++) {
        free(maps[idx].slots);
        free(maps[idx].targets);
    }
    free(maps);
    return NULL;
}

static void cg_sum_fp_maps_free(cg_sum_fp_map_t *maps, size_t count) {
    if (maps == NULL) {
        return;
    }
    for (size_t idx = 0; idx < count; idx++) {
        free(maps[idx].slots);
        free(maps[idx].targets);
    }
    free(maps);
}

/* --- Callee classification --- */

/*
 * The resolution of a call's callee expression: the module functions the call
 * may reach (a function-pointer may-set contributes every bound function —
 * the facts apply as a may-union), the first external name visible in the
 * may-set (or the direct external name), and whether the call goes through a
 * function pointer. A callee that classifies to nothing at all (not a plain
 * function reference, not a function-pointer variable) is unclassified.
 */
typedef struct cg_sum_callee {
    size_t *functions;
    size_t function_count;
    size_t function_capacity;
    const char *external_name;
    bool indirect;
    bool classified;
} cg_sum_callee_t;

static void cg_sum_callee_free(cg_sum_callee_t *callee) {
    free(callee->functions);
    callee->functions = NULL;
    callee->function_count = 0;
    callee->function_capacity = 0;
}

static bool cg_sum_callee_add_target(cg_sum_callee_t *callee, size_t function) {
    for (size_t idx = 0; idx < callee->function_count; idx++) {
        if (callee->functions[idx] == function) {
            return true;
        }
    }
    if (callee->function_count == callee->function_capacity) {
        size_t capacity = callee->function_capacity == 0 ? 4 : callee->function_capacity * 2;
        size_t *grown = (size_t *)realloc(callee->functions, capacity * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        callee->functions = grown;
        callee->function_capacity = capacity;
    }
    callee->functions[callee->function_count++] = function;
    return true;
}

/* Classifies `callee` into `out`; returns false on allocation failure. */
static bool cg_sum_classify_callee(const cg_ir_module_t *module, const cg_sum_fp_map_t *fp_map,
                                   const cg_ir_variable_t **vars, size_t var_count,
                                   const cg_ir_expr_t *callee, cg_sum_callee_t *out) {
    const cg_ir_expr_t *target = cg_sum_strip_call_target(callee);
    if (target != NULL && target->kind == CG_IR_EXPR_FUNC_REF &&
        target->as.func_ref.func_name != NULL) {
        out->classified = true;
        out->indirect = false;
        out->external_name = target->as.func_ref.func_name;
        size_t function = cg_sum_find_module_function(module, out->external_name);
        if (function != CG_SUM_NO_FUNCTION) {
            out->external_name = NULL;
            out->functions = (size_t *)calloc(1, sizeof(*out->functions));
            if (out->functions == NULL) {
                return false;
            }
            out->functions[0] = function;
            out->function_count = 1;
            out->function_capacity = 1;
        }
        return true;
    }
    if (target != NULL && target->kind == CG_IR_EXPR_VAR_REF) {
        out->classified = true;
        out->indirect = true;
        size_t slot = cg_sum_var_slot(vars, var_count, target->as.var);
        if (slot == SIZE_MAX || fp_map == NULL) {
            return true;
        }
        for (size_t idx = 0; idx < fp_map->count; idx++) {
            if (fp_map->slots[idx] != slot) {
                continue;
            }
            const cg_sum_fp_target_t *binding = &fp_map->targets[idx];
            if (binding->function != CG_SUM_NO_FUNCTION) {
                if (!cg_sum_callee_add_target(out, binding->function)) {
                    return false;
                }
            } else if (out->external_name == NULL) {
                out->external_name = binding->name;
            }
        }
        return true;
    }
    out->classified = false;
    out->indirect = true;
    return true;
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
 * call outside the tracked positions (a direct `return malloc(...)`, which the
 * points-to engine does not turn into a resource) still contributes an owned
 * return — the sentinel CG_SUM_NO_RESOURCE marks it (the callers that consume
 * resources ignore the sentinel: without a resource identity there is nothing
 * to link or release). A call through a function pointer contributes the
 * owned returns of every resolved target.
 */
static bool cg_sum_visit_call_source(const cg_sum_analysis_t *analysis, const cg_ir_expr_t *call,
                                     cg_sum_visit_fn visit, void *user, bool allow_unnamed) {
    cg_resource_alloc_kind_t kind;
    if (cg_resource_call_alloc_kind(call, &kind, analysis->contracts)) {
        size_t resource = cg_sum_resource_of_call(analysis, call);
        if (resource != CG_SUM_NO_RESOURCE) {
            return visit(analysis->param_count + resource, user);
        }
        return allow_unnamed ? visit(CG_SUM_NO_RESOURCE, user) : true;
    }
    cg_sum_callee_t callee;
    memset(&callee, 0, sizeof(callee));
    bool succeeded =
        cg_sum_classify_callee(analysis->solution->module, analysis->fp_map, analysis->vars,
                               analysis->var_count, call->as.call.callee, &callee);
    for (size_t idx = 0; succeeded && idx < callee.function_count; idx++) {
        if (analysis->solution->summaries[callee.functions[idx]].returns_owned) {
            succeeded = visit(analysis->param_count + analysis->resources->resource_count +
                                  callee.functions[idx],
                              user);
        }
    }
    cg_sum_callee_free(&callee);
    return succeeded;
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

/* The recording context of an escaping resource: the anchor expression the
 * escape is recorded at, plus the mechanism-specific identity — (out-parameter
 * escapes) the base variable slot carrying the parameter bits, (global
 * escapes) the global variable index, (field escapes) the base resource and
 * the field slot index, (external/callback escapes) the callee name. */
typedef struct cg_sum_escape_context {
    cg_sum_analysis_t *analysis;
    const unsigned char *state;
    const cg_ir_expr_t *expr;
    cg_ir_span_t span;
    size_t slot;
    size_t global;
    size_t base_resource;
    size_t field_index;
    const char *external_name;
} cg_sum_escape_context_t;

/* One of the function's own resources is stored into the object an
 * out-parameter may point to: it escapes through every parameter whose
 * incoming value the base may hold. */
static bool cg_sum_visit_out_param_escape(size_t source, void *user) {
    cg_sum_escape_context_t *ctx = (cg_sum_escape_context_t *)user;
    cg_sum_analysis_t *analysis = ctx->analysis;
    if (source < analysis->param_count ||
        source >= analysis->param_count + analysis->resources->resource_count) {
        return true;
    }
    size_t resource = source - analysis->param_count;
    for (size_t param = 0; param < analysis->param_count; param++) {
        if (!cg_sum_row_get(ctx->state, ctx->slot, param, analysis->row_bytes)) {
            continue;
        }
        cg_sum_fact_t fact;
        memset(&fact, 0, sizeof(fact));
        fact.kind = CG_SUM_FACT_ESCAPE_OUT_PARAM;
        fact.param = param;
        fact.resource = resource;
        fact.expr = ctx->expr;
        fact.site = ctx->span;
        if (!cg_sum_record_fact(analysis, &fact)) {
            return false;
        }
    }
    return true;
}

/* One of the function's own resources is passed to an external or unresolved
 * callee: it escapes to the unknown callee. */
static bool cg_sum_visit_external_escape(size_t source, void *user) {
    cg_sum_escape_context_t *ctx = (cg_sum_escape_context_t *)user;
    cg_sum_analysis_t *analysis = ctx->analysis;
    if (source < analysis->param_count ||
        source >= analysis->param_count + analysis->resources->resource_count) {
        return true;
    }
    cg_sum_fact_t fact;
    memset(&fact, 0, sizeof(fact));
    fact.kind = CG_SUM_FACT_ESCAPE_EXTERNAL;
    fact.resource = source - analysis->param_count;
    fact.external_name = ctx->external_name;
    fact.expr = ctx->expr;
    fact.site = ctx->span;
    return cg_sum_record_fact(analysis, &fact);
}

/* One of the function's own resources is stored into global storage: it is
 * reachable from anywhere in the program. */
static bool cg_sum_visit_global_escape(size_t source, void *user) {
    cg_sum_escape_context_t *ctx = (cg_sum_escape_context_t *)user;
    cg_sum_analysis_t *analysis = ctx->analysis;
    if (source < analysis->param_count ||
        source >= analysis->param_count + analysis->resources->resource_count) {
        return true;
    }
    cg_sum_fact_t fact;
    memset(&fact, 0, sizeof(fact));
    fact.kind = CG_SUM_FACT_ESCAPE_GLOBAL;
    fact.resource = source - analysis->param_count;
    fact.global = ctx->global;
    fact.expr = ctx->expr;
    fact.site = ctx->span;
    return cg_sum_record_fact(analysis, &fact);
}

/* One of the function's own resources is stored into the field slot of the
 * function's own object: the fact carries the base resource's provenance —
 * the fill keeps it only when the base itself escapes. */
static bool cg_sum_visit_field_escape(size_t source, void *user) {
    cg_sum_escape_context_t *ctx = (cg_sum_escape_context_t *)user;
    cg_sum_analysis_t *analysis = ctx->analysis;
    if (source < analysis->param_count ||
        source >= analysis->param_count + analysis->resources->resource_count) {
        return true;
    }
    cg_sum_fact_t fact;
    memset(&fact, 0, sizeof(fact));
    fact.kind = CG_SUM_FACT_ESCAPE_FIELD;
    fact.resource = source - analysis->param_count;
    fact.base_resource = ctx->base_resource;
    fact.field_index = ctx->field_index;
    fact.expr = ctx->expr;
    fact.site = ctx->span;
    return cg_sum_record_fact(analysis, &fact);
}

/* One of the function's own resources is passed to a new thread as the
 * context argument of a thread-spawn call: the thread can retain the resource
 * past the call, and no synchronization is modeled — every spawn of an owned
 * resource escapes. */
static bool cg_sum_visit_thread_escape(size_t source, void *user) {
    cg_sum_escape_context_t *ctx = (cg_sum_escape_context_t *)user;
    cg_sum_analysis_t *analysis = ctx->analysis;
    if (source < analysis->param_count ||
        source >= analysis->param_count + analysis->resources->resource_count) {
        return true;
    }
    cg_sum_fact_t fact;
    memset(&fact, 0, sizeof(fact));
    fact.kind = CG_SUM_FACT_ESCAPE_THREAD;
    fact.resource = source - analysis->param_count;
    fact.external_name = ctx->external_name;
    fact.expr = ctx->expr;
    fact.site = ctx->span;
    return cg_sum_record_fact(analysis, &fact);
}

/* One of the function's own resources is passed to a callee that is also
 * registered with a function-pointer callback: the callback can make the
 * callee retain the argument past the call, so the escape does not depend on
 * a contract's parameter declarations. */
static bool cg_sum_visit_callback_escape(size_t source, void *user) {
    cg_sum_escape_context_t *ctx = (cg_sum_escape_context_t *)user;
    cg_sum_analysis_t *analysis = ctx->analysis;
    if (source < analysis->param_count ||
        source >= analysis->param_count + analysis->resources->resource_count) {
        return true;
    }
    cg_sum_fact_t fact;
    memset(&fact, 0, sizeof(fact));
    fact.kind = CG_SUM_FACT_ESCAPE_CALLBACK;
    fact.resource = source - analysis->param_count;
    fact.external_name = ctx->external_name;
    fact.expr = ctx->expr;
    fact.site = ctx->span;
    return cg_sum_record_fact(analysis, &fact);
}

/* Records the forwarding and consumption facts of `call` passing its
 * arguments to the consuming parameters of `callee`. */
static bool cg_sum_record_consumption(cg_sum_analysis_t *analysis, const unsigned char *state,
                                      const cg_ir_expr_t *call, size_t callee) {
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

/* Records the explicit uncertainty of a call whose callee stays unknown. */
static bool cg_sum_record_unresolved(cg_sum_analysis_t *analysis, const cg_ir_expr_t *call,
                                     const char *external_name, bool indirect) {
    cg_sum_fact_t fact;
    memset(&fact, 0, sizeof(fact));
    fact.kind = CG_SUM_FACT_UNRESOLVED_CALL;
    fact.external_name = external_name;
    fact.indirect = indirect;
    fact.expr = call;
    fact.site = call->span;
    return cg_sum_record_fact(analysis, &fact);
}

/* True when the contract declares the argument at `index` (a declared
 * parameter's behavior is modeled; the argument keeps no default
 * uncertainty). */
static bool cg_sum_contract_covers_arg(const cg_contract_t *contract, size_t index) {
    if (contract == NULL) {
        return false;
    }
    for (size_t idx = 0; idx < contract->parameter_count; idx++) {
        if (contract->parameters[idx].index == index) {
            return true;
        }
    }
    return false;
}

/* Escapes the function's own resources passed as arguments to an unknown
 * callee. A contracted callee's declared parameters keep their default
 * treatment only for undeclared indices: a borrowed parameter's argument
 * never escapes (the callee only reads it), and a consumed parameter's
 * argument is handled by the release recognition before this point. */
static bool cg_sum_record_external_escapes(cg_sum_analysis_t *analysis, const unsigned char *state,
                                           const cg_ir_expr_t *call, const char *external_name,
                                           const cg_contract_t *contract) {
    for (size_t arg_idx = 0; arg_idx < call->as.call.arg_count; arg_idx++) {
        if (cg_sum_contract_covers_arg(contract, arg_idx)) {
            continue;
        }
        cg_sum_escape_context_t ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.analysis = analysis;
        ctx.state = state;
        ctx.expr = call;
        ctx.span = call->span;
        ctx.external_name = external_name;
        if (!cg_sum_visit_expr(analysis, state, call->as.call.args[arg_idx],
                               cg_sum_visit_external_escape, &ctx, false)) {
            return false;
        }
    }
    return true;
}

/* True when `arg` is function-pointer shaped: a function reference, or a
 * variable with a function-pointer binding in the function's may-set. */
static bool cg_sum_arg_is_function_pointer(const cg_sum_analysis_t *analysis,
                                           const cg_ir_expr_t *arg) {
    const cg_ir_expr_t *target = cg_sum_strip_call_target(arg);
    if (target == NULL) {
        return false;
    }
    if (target->kind == CG_IR_EXPR_FUNC_REF) {
        return true;
    }
    if (target->kind == CG_IR_EXPR_VAR_REF && analysis->fp_map != NULL) {
        size_t slot = cg_sum_find_slot(analysis, target->as.var);
        if (slot != SIZE_MAX) {
            for (size_t idx = 0; idx < analysis->fp_map->count; idx++) {
                if (analysis->fp_map->slots[idx] == slot) {
                    return true;
                }
            }
        }
    }
    return false;
}

/* True when any argument of `call` is function-pointer shaped: the callee is
 * registered with a callback and can retain its arguments past the call. */
static bool cg_sum_call_registers_callback(const cg_sum_analysis_t *analysis,
                                           const cg_ir_expr_t *call) {
    for (size_t idx = 0; idx < call->as.call.arg_count; idx++) {
        if (cg_sum_arg_is_function_pointer(analysis, call->as.call.args[idx])) {
            return true;
        }
    }
    return false;
}

/* Records the callback-registration escapes: every argument of the call
 * escapes under the CALLBACK mechanism. A registered callback can make the
 * callee retain its arguments past the call, so the escape does not depend on
 * a contract's parameter declarations. */
static bool cg_sum_record_callback_escapes(cg_sum_analysis_t *analysis, const unsigned char *state,
                                           const cg_ir_expr_t *call, const char *external_name) {
    for (size_t arg_idx = 0; arg_idx < call->as.call.arg_count; arg_idx++) {
        cg_sum_escape_context_t ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.analysis = analysis;
        ctx.state = state;
        ctx.expr = call;
        ctx.span = call->span;
        ctx.external_name = external_name;
        if (!cg_sum_visit_expr(analysis, state, call->as.call.args[arg_idx],
                               cg_sum_visit_callback_escape, &ctx, false)) {
            return false;
        }
    }
    return true;
}

/* The context argument of a thread-spawn call: the argument the new thread
 * runs with (the fourth argument of pthread_create's signature). */
#define CG_SUM_THREAD_CONTEXT_ARG ((size_t)3)

/* The thread-spawn names the escape analysis recognizes: a call to one of
 * these names whose context argument carries one of the function's own
 * resources records a thread escape for exactly those resources. The table
 * is the extension point for further spawn families. */
static const char *const cg_sum_thread_spawn_names[] = {"pthread_create"};

static bool cg_sum_is_thread_spawn(const char *name) {
    if (name == NULL) {
        return false;
    }
    for (size_t idx = 0;
         idx < sizeof(cg_sum_thread_spawn_names) / sizeof(*cg_sum_thread_spawn_names); idx++) {
        if (strcmp(cg_sum_thread_spawn_names[idx], name) == 0) {
            return true;
        }
    }
    return false;
}

/* Records the thread-spawn escape: the context argument of a thread-spawn
 * call carries the function's own resources into the new thread. Like the
 * callback registration, the spawn overrides a contract's parameter
 * declarations (the spawned thread can retain the argument past the call).
 * When the context argument carries no tracked resource nothing is recorded;
 * the caller then falls back to the generic external path. */
static bool cg_sum_record_thread_escape(cg_sum_analysis_t *analysis, const unsigned char *state,
                                        const cg_ir_expr_t *call, const char *external_name) {
    cg_sum_escape_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.analysis = analysis;
    ctx.state = state;
    ctx.expr = call;
    ctx.span = call->span;
    ctx.external_name = external_name;
    return cg_sum_visit_expr(analysis, state, call->as.call.args[CG_SUM_THREAD_CONTEXT_ARG],
                             cg_sum_visit_thread_escape, &ctx, false);
}

/* The contract model of a call whose targets include body-less declarations:
 * a library model for a declared name still applies (a call to a declaration
 * resolves to a module function that carries no body facts). `contract_name`
 * receives the declared name, which the unresolved record and the escapes
 * carry. Returns the contract, or NULL when no declaration is contracted. */
static const cg_contract_t *cg_sum_declaration_contract(const cg_sum_analysis_t *analysis,
                                                        const cg_sum_callee_t *callee,
                                                        const char **contract_name) {
    const cg_contract_t *contract = NULL;
    for (size_t idx = 0; contract == NULL && idx < callee->function_count; idx++) {
        const cg_ir_function_t *target =
            cg_ir_module_function_at(analysis->solution->module, callee->functions[idx]);
        if (target != NULL && target->body == NULL) {
            contract = cg_contract_find(analysis->contracts, target->name);
            *contract_name = target->name;
        }
    }
    return contract;
}

/* True when any classified target is a body-less declaration: a declaration
 * without a contract model is an unmodeled callee, so the call keeps its
 * explicit uncertainty. */
static bool cg_sum_target_unmodeled(const cg_ir_module_t *module, const cg_sum_callee_t *callee) {
    for (size_t idx = 0; idx < callee->function_count; idx++) {
        const cg_ir_function_t *target = cg_ir_module_function_at(module, callee->functions[idx]);
        if (target != NULL && target->body == NULL) {
            return true;
        }
    }
    return false;
}

/* Records the explicit uncertainty and the argument escapes of a call whose
 * callee stays unknown or contracted: the unresolved call site (when no
 * contract model covers the call), then the escapes — every argument under
 * the callback mechanism when the call is a callback registration, the
 * contract-covered arguments otherwise. */
static bool cg_sum_record_unknown_target(cg_sum_analysis_t *analysis, const unsigned char *state,
                                         const cg_ir_expr_t *call, const cg_sum_callee_t *callee,
                                         const cg_contract_t *contract, const char *contract_name,
                                         bool unresolved) {
    bool succeeded = true;
    if (unresolved && contract == NULL) {
        succeeded = cg_sum_record_unresolved(analysis, call, contract_name, callee->indirect);
    }
    if (succeeded && (unresolved || contract != NULL)) {
        bool thread_handled = false;
        if (cg_sum_is_thread_spawn(contract_name) &&
            call->as.call.arg_count > CG_SUM_THREAD_CONTEXT_ARG) {
            size_t facts_before = analysis->fact_count;
            succeeded = cg_sum_record_thread_escape(analysis, state, call, contract_name);
            thread_handled = succeeded && analysis->fact_count > facts_before;
        }
        if (succeeded && !thread_handled) {
            if (cg_sum_call_registers_callback(analysis, call)) {
                succeeded = cg_sum_record_callback_escapes(analysis, state, call, contract_name);
            } else {
                succeeded =
                    cg_sum_record_external_escapes(analysis, state, call, contract_name, contract);
            }
        }
    }
    return succeeded;
}

/* Records the facts of `call`: the release facts of a modeled release
 * operation on the incoming values; the forwarding/consumption facts of a
 * call site passing incoming values or own resources to consuming callees
 * (every resolved target of a function pointer, as a may-union); and the
 * uncertainty + argument escapes of a call whose callee stays unknown. A
 * contract model — a user contract from the registry or a built-in library
 * model — covers an external callee: one without a module declaration or a
 * call to a declaration (which carries no body facts). The call records no
 * unresolved call site (its ownership behavior is modeled) and its contracted
 * parameters keep their arguments from escaping — unless the call is also a
 * callback registration (a function-pointer argument), where every argument
 * escapes, or a thread spawn whose context argument carries one of the
 * function's own resources, where exactly those resources escape to the new
 * thread. A target that is a body-less declaration without a contract model
 * is an unmodeled callee: the call keeps its explicit uncertainty. */
static bool cg_sum_record_call_site(cg_sum_analysis_t *analysis, const unsigned char *state,
                                    const cg_ir_expr_t *call) {
    cg_resource_alloc_kind_t alloc_kind;
    if (cg_resource_call_is_release(call, analysis->contracts)) {
        if (call->as.call.arg_count >= 1 && call->as.call.args[0] != NULL) {
            cg_sum_call_context_t ctx = {analysis, state, call, CG_SUM_NO_FUNCTION, 0};
            return cg_sum_visit_expr(analysis, state, call->as.call.args[0], cg_sum_visit_released,
                                     &ctx, false);
        }
        return true;
    }
    if (cg_resource_call_alloc_kind(call, &alloc_kind, analysis->contracts)) {
        return true;
    }
    cg_sum_callee_t callee;
    memset(&callee, 0, sizeof(callee));
    bool classified =
        cg_sum_classify_callee(analysis->solution->module, analysis->fp_map, analysis->vars,
                               analysis->var_count, call->as.call.callee, &callee);
    if (!classified) {
        analysis->oom = true;
        cg_sum_callee_free(&callee);
        return false;
    }
    bool unresolved = callee.function_count == 0 || callee.external_name != NULL;
    const cg_contract_t *contract =
        callee.external_name != NULL ? cg_contract_find(analysis->contracts, callee.external_name)
                                     : NULL;
    const char *contract_name = callee.external_name;
    if (contract == NULL && !unresolved) {
        contract = cg_sum_declaration_contract(analysis, &callee, &contract_name);
        if (contract == NULL) {
            unresolved = cg_sum_target_unmodeled(analysis->solution->module, &callee);
        }
    }
    bool succeeded = true;
    for (size_t idx = 0; succeeded && idx < callee.function_count; idx++) {
        succeeded = cg_sum_record_consumption(analysis, state, call, callee.functions[idx]);
    }
    succeeded = succeeded && cg_sum_record_unknown_target(analysis, state, call, &callee, contract,
                                                          contract_name, unresolved);
    cg_sum_callee_free(&callee);
    return succeeded;
}

/* A direct store into global storage (`g = v`): the function's own resources
 * stored into the global escape — the global is reachable from anywhere in
 * the program. The global is not a local of the function, so the store has
 * no row to bind; only the escape is recorded. */
static bool cg_sum_record_global_store(cg_sum_analysis_t *analysis, const unsigned char *state,
                                       const cg_ir_expr_t *target, const cg_ir_expr_t *value,
                                       cg_ir_span_t site) {
    const cg_ir_variable_t *base = cg_sum_base_variable(target);
    size_t global = base != NULL ? cg_sum_find_global(analysis, base) : CG_ESCAPE_NO_TARGET;
    if (global == CG_ESCAPE_NO_TARGET) {
        return true;
    }
    cg_sum_escape_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.analysis = analysis;
    ctx.state = state;
    ctx.expr = target;
    ctx.span = site;
    ctx.global = global;
    return cg_sum_visit_expr(analysis, state, value, cg_sum_visit_global_escape, &ctx, false);
}

/* A store into the field slot of the function's own object (a FIELD-shaped
 * target whose base may hold one of the function's own resources): the
 * stored value's resources escape into the slot. One fact per (base, value)
 * resource pair — the fill keeps a fact only when its base itself escapes,
 * because a field slot dies with its base. */
static bool cg_sum_record_field_store(cg_sum_analysis_t *analysis, const unsigned char *state,
                                      const cg_ir_expr_t *target, const cg_ir_expr_t *value,
                                      cg_ir_span_t site) {
    if (target == NULL || target->kind != CG_IR_EXPR_FIELD) {
        return true;
    }
    size_t slot = cg_sum_find_slot(analysis, cg_sum_base_variable(target));
    if (slot == SIZE_MAX) {
        return true;
    }
    bool recorded = true;
    for (size_t resource = 0; resource < analysis->resources->resource_count && recorded;
         resource++) {
        if (!cg_sum_row_get(state, slot, analysis->param_count + resource, analysis->row_bytes)) {
            continue;
        }
        cg_sum_escape_context_t ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.analysis = analysis;
        ctx.state = state;
        ctx.expr = target;
        ctx.span = site;
        ctx.base_resource = resource;
        ctx.field_index = target->as.field.field_index;
        recorded =
            cg_sum_visit_expr(analysis, state, value, cg_sum_visit_field_escape, &ctx, false);
    }
    return recorded;
}

/* Records the out-parameter facts of a store through a pointer/field/index:
 * the parameters whose incoming value the base may hold are written through,
 * and the function's own resources stored into the object escape through
 * those parameters. A store into global storage escapes the function's own
 * resources into the global; a store into the field slot of the function's
 * own object records the field-escape candidates (see
 * cg_sum_record_field_store). */
static bool cg_sum_record_store(cg_sum_analysis_t *analysis, const unsigned char *state,
                                const cg_ir_expr_t *target, const cg_ir_expr_t *value,
                                cg_ir_span_t site) {
    const cg_ir_variable_t *base = cg_sum_base_variable(target);
    if (base == NULL) {
        return true;
    }
    if (cg_sum_find_global(analysis, base) != CG_ESCAPE_NO_TARGET) {
        /* A store through a global object (`g->f = v`) escapes into the
         * global storage just like a direct store. */
        return cg_sum_record_global_store(analysis, state, target, value, site);
    }
    size_t slot = cg_sum_find_slot(analysis, base);
    if (slot == SIZE_MAX) {
        return true;
    }
    bool through_param = false;
    for (size_t param = 0; param < analysis->param_count; param++) {
        if (!cg_sum_row_get(state, slot, param, analysis->row_bytes)) {
            continue;
        }
        through_param = true;
        cg_sum_fact_t fact;
        memset(&fact, 0, sizeof(fact));
        fact.kind = CG_SUM_FACT_WRITE;
        fact.param = param;
        fact.expr = target;
        fact.site = site;
        if (!cg_sum_record_fact(analysis, &fact)) {
            return false;
        }
    }
    if (!through_param) {
        return cg_sum_record_field_store(analysis, state, target, value, site);
    }
    cg_sum_escape_context_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.analysis = analysis;
    ctx.state = state;
    ctx.expr = target;
    ctx.span = site;
    ctx.slot = slot;
    return cg_sum_visit_expr(analysis, state, value, cg_sum_visit_out_param_escape, &ctx, false);
}

/* --- Recording walk --- */

static void cg_sum_walk_expr(cg_sum_analysis_t *analysis, const unsigned char *state,
                             const cg_ir_expr_t *expr);
static void cg_sum_set_row_from_expr(cg_sum_analysis_t *analysis, unsigned char *state, size_t slot,
                                     const cg_ir_expr_t *expr);

/* Records the facts of one assignment: a store into global storage escapes
 * the function's own resources stored into it (the global is not a local, so
 * there is no row to bind); a plain-variable target binds a new value; a
 * store through a pointer is an out-parameter/field effect, not a row
 * assignment. */
static void cg_sum_walk_assign(cg_sum_analysis_t *analysis, unsigned char *state,
                               const cg_ir_stmt_t *stmt) {
    cg_sum_walk_expr(analysis, state, stmt->as.assign.target);
    cg_sum_walk_expr(analysis, state, stmt->as.assign.value);
    if (stmt->as.assign.target != NULL && stmt->as.assign.target->kind == CG_IR_EXPR_VAR_REF) {
        if (cg_sum_find_global(analysis, stmt->as.assign.target->as.var) != CG_ESCAPE_NO_TARGET) {
            (void)cg_sum_record_global_store(analysis, state, stmt->as.assign.target,
                                             stmt->as.assign.value, stmt->span);
            return;
        }
        size_t slot = cg_sum_find_slot(analysis, stmt->as.assign.target->as.var);
        if (slot != SIZE_MAX) {
            cg_sum_set_row_from_expr(analysis, state, slot, stmt->as.assign.value);
        }
        return;
    }
    (void)cg_sum_record_store(analysis, state, stmt->as.assign.target, stmt->as.assign.value,
                              stmt->span);
}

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
 * (the value's row), a modeled allocation's resource, the owned returns of
 * the resolved call targets, or no tracked source for anything else. */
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
        if (cg_resource_call_alloc_kind(expr, &kind, analysis->contracts)) {
            size_t resource = cg_sum_resource_of_call(analysis, expr);
            if (resource != CG_SUM_NO_RESOURCE) {
                cg_sum_row_set(state, slot, analysis->param_count + resource, analysis->row_bytes);
            }
            return;
        }
        cg_sum_callee_t callee;
        memset(&callee, 0, sizeof(callee));
        bool classified =
            cg_sum_classify_callee(analysis->solution->module, analysis->fp_map, analysis->vars,
                                   analysis->var_count, expr->as.call.callee, &callee);
        if (classified) {
            for (size_t idx = 0; idx < callee.function_count; idx++) {
                if (analysis->solution->summaries[callee.functions[idx]].returns_owned) {
                    cg_sum_row_set(state, slot,
                                   analysis->param_count + analysis->resources->resource_count +
                                       callee.functions[idx],
                                   analysis->row_bytes);
                }
            }
        } else {
            analysis->oom = true;
        }
        cg_sum_callee_free(&callee);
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
    case CG_IR_STMT_ASSIGN:
        cg_sum_walk_assign(analysis, state, stmt);
        return;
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

/* Sinks every resolved call target of `expr` (a function pointer contributes
 * every bound function); returns false on allocation failure. */
static bool cg_sum_sink_calls_expr(const cg_ir_module_t *module, const cg_sum_fp_map_t *fp_map,
                                   const cg_ir_variable_t **vars, size_t var_count,
                                   const cg_ir_expr_t *expr, cg_sum_call_sink_fn sink, void *user) {
    if (expr == NULL) {
        return true;
    }
    switch (expr->kind) {
    case CG_IR_EXPR_CALL: {
        cg_sum_callee_t callee;
        memset(&callee, 0, sizeof(callee));
        bool classified =
            cg_sum_classify_callee(module, fp_map, vars, var_count, expr->as.call.callee, &callee);
        for (size_t idx = 0; classified && idx < callee.function_count; idx++) {
            sink(callee.functions[idx], user);
        }
        cg_sum_callee_free(&callee);
        if (!classified) {
            return false;
        }
        if (!cg_sum_sink_calls_expr(module, fp_map, vars, var_count, expr->as.call.callee, sink,
                                    user)) {
            return false;
        }
        for (size_t arg_idx = 0; arg_idx < expr->as.call.arg_count; arg_idx++) {
            if (!cg_sum_sink_calls_expr(module, fp_map, vars, var_count,
                                        expr->as.call.args[arg_idx], sink, user)) {
                return false;
            }
        }
        return true;
    }
    case CG_IR_EXPR_ADDR_OF:
    case CG_IR_EXPR_DEREF:
        return cg_sum_sink_calls_expr(module, fp_map, vars, var_count, expr->as.operand, sink,
                                      user);
    case CG_IR_EXPR_CAST:
        return cg_sum_sink_calls_expr(module, fp_map, vars, var_count, expr->as.cast.operand, sink,
                                      user);
    case CG_IR_EXPR_UNARY:
        return cg_sum_sink_calls_expr(module, fp_map, vars, var_count, expr->as.unary.operand, sink,
                                      user);
    case CG_IR_EXPR_FIELD:
        return cg_sum_sink_calls_expr(module, fp_map, vars, var_count, expr->as.field.base, sink,
                                      user);
    case CG_IR_EXPR_INDEX:
        return cg_sum_sink_calls_expr(module, fp_map, vars, var_count, expr->as.index.base, sink,
                                      user) &&
               cg_sum_sink_calls_expr(module, fp_map, vars, var_count, expr->as.index.index, sink,
                                      user);
    case CG_IR_EXPR_BINARY:
        return cg_sum_sink_calls_expr(module, fp_map, vars, var_count, expr->as.binary.lhs, sink,
                                      user) &&
               cg_sum_sink_calls_expr(module, fp_map, vars, var_count, expr->as.binary.rhs, sink,
                                      user);
    default:
        return true;
    }
}

static bool cg_sum_sink_calls_stmt(const cg_ir_module_t *module, const cg_sum_fp_map_t *fp_map,
                                   const cg_ir_variable_t **vars, size_t var_count,
                                   const cg_ir_stmt_t *stmt, cg_sum_call_sink_fn sink, void *user) {
    if (stmt == NULL) {
        return true;
    }
    switch (stmt->kind) {
    case CG_IR_STMT_DECL:
        if (stmt->as.decl.variable != NULL) {
            return cg_sum_sink_calls_expr(module, fp_map, vars, var_count,
                                          stmt->as.decl.variable->initializer, sink, user);
        }
        return true;
    case CG_IR_STMT_ASSIGN:
        return cg_sum_sink_calls_expr(module, fp_map, vars, var_count, stmt->as.assign.target, sink,
                                      user) &&
               cg_sum_sink_calls_expr(module, fp_map, vars, var_count, stmt->as.assign.value, sink,
                                      user);
    case CG_IR_STMT_EXPR:
        return cg_sum_sink_calls_expr(module, fp_map, vars, var_count, stmt->as.expr_stmt.expr,
                                      sink, user);
    case CG_IR_STMT_RETURN:
        return cg_sum_sink_calls_expr(module, fp_map, vars, var_count, stmt->as.ret.value, sink,
                                      user);
    case CG_IR_STMT_IF:
        return cg_sum_sink_calls_expr(module, fp_map, vars, var_count, stmt->as.if_stmt.cond, sink,
                                      user);
    case CG_IR_STMT_WHILE:
        return cg_sum_sink_calls_expr(module, fp_map, vars, var_count, stmt->as.while_stmt.cond,
                                      sink, user);
    case CG_IR_STMT_FOR:
        return cg_sum_sink_calls_expr(module, fp_map, vars, var_count, stmt->as.for_stmt.cond, sink,
                                      user);
    case CG_IR_STMT_SWITCH: {
        bool succeeded = cg_sum_sink_calls_expr(module, fp_map, vars, var_count,
                                                stmt->as.switch_stmt.cond, sink, user);
        const cg_ir_case_t *cases = stmt->as.switch_stmt.cases;
        for (size_t case_idx = 0; succeeded && case_idx < stmt->as.switch_stmt.case_count;
             case_idx++) {
            for (size_t value_idx = 0; succeeded && value_idx < cases[case_idx].value_count;
                 value_idx++) {
                succeeded = cg_sum_sink_calls_expr(module, fp_map, vars, var_count,
                                                   cases[case_idx].values[value_idx], sink, user);
            }
        }
        return succeeded;
    }
    case CG_IR_STMT_BLOCK:
        for (size_t idx = 0; idx < stmt->as.block.count; idx++) {
            if (!cg_sum_sink_calls_stmt(module, fp_map, vars, var_count, stmt->as.block.stmts[idx],
                                        sink, user)) {
                return false;
            }
        }
        return true;
    default:
        return true;
    }
}

/* --- Processing order: strongly connected components, callees first --- */

typedef struct cg_sum_edge_context {
    const cg_ir_module_t *module;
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

/* Collects the distinct caller->callee call edges (the processing order's
 * input) into `edges`. Returns false on allocation failure. */
static bool cg_sum_collect_edges(const cg_ir_module_t *module, const cg_sum_fp_map_t *fp_maps,
                                 const cg_cfg_t *const *cfgs, size_t cfg_count,
                                 cg_sum_edge_context_t *edges) {
    edges->module = module;
    for (size_t idx = 0; idx < cfg_count && !edges->oom; idx++) {
        edges->caller = idx;
        const cg_cfg_t *cfg = cfgs[idx];
        if (cfg == NULL) {
            continue;
        }
        const cg_ir_function_t *func = cg_ir_module_function_at(module, idx);
        size_t var_count = cg_sum_var_count(func);
        const cg_ir_variable_t **vars = NULL;
        if (var_count > 0) {
            vars = (const cg_ir_variable_t **)calloc(var_count, sizeof(*vars));
            if (vars == NULL) {
                edges->oom = true;
                break;
            }
            cg_sum_fill_vars(func, vars, var_count);
        }
        for (size_t block = 0; block < cfg->block_count && !edges->oom; block++) {
            for (size_t stmt = 0; stmt < cfg->blocks[block].stmt_count && !edges->oom; stmt++) {
                if (!cg_sum_sink_calls_stmt(module, &fp_maps[idx], vars, var_count,
                                            cfg->blocks[block].stmts[stmt], cg_sum_collect_callee,
                                            edges)) {
                    edges->oom = true;
                }
            }
        }
        free((void *)vars);
    }
    return !edges->oom;
}

/* Builds a CSR over `key_count` keys: for each key value, the positions where
 * it occurs in `keys`, in edge order. `offsets` holds key_count + 1 entries,
 * `items` the key occurrences. On failure the allocated parts stay NULL (the
 * caller frees whatever was filled in). */
static bool cg_sum_build_csr(size_t key_count, const size_t *keys, const size_t *values,
                             size_t pair_count, size_t **offsets_out, size_t **items_out) {
    *offsets_out = NULL;
    *items_out = NULL;
    size_t *offsets = (size_t *)calloc(key_count + 1, sizeof(*offsets));
    if (offsets == NULL) {
        return false;
    }
    for (size_t idx = 0; idx < pair_count; idx++) {
        offsets[keys[idx] + 1]++;
    }
    for (size_t idx = 0; idx < key_count; idx++) {
        offsets[idx + 1] += offsets[idx];
    }
    size_t *items = (size_t *)calloc(pair_count > 0 ? pair_count : 1, sizeof(*items));
    if (items == NULL) {
        free(offsets);
        return false;
    }
    size_t *cursor = (size_t *)malloc((key_count + 1) * sizeof(*cursor));
    if (cursor == NULL) {
        free(offsets);
        free(items);
        return false;
    }
    memcpy(cursor, offsets, (key_count + 1) * sizeof(*cursor));
    for (size_t idx = 0; idx < pair_count; idx++) {
        items[cursor[keys[idx]]++] = values[idx];
    }
    free(cursor);
    *offsets_out = offsets;
    *items_out = items;
    return true;
}

/* Marks the functions with a direct self-call edge. */
static void cg_sum_fill_self_edges(const cg_sum_edge_context_t *edges, bool *self_edge) {
    for (size_t idx = 0; idx < edges->edge_count; idx++) {
        if (edges->callers[idx] == edges->callees[idx]) {
            self_edge[edges->callers[idx]] = true;
        }
    }
}

/* One strongly connected component: its members in ascending module order. */
typedef struct cg_sum_scc {
    size_t *members;
    size_t member_count;
} cg_sum_scc_t;

/*
 * Iterative Tarjan strong-component decomposition over the call edges
 * (caller -> callee). The components are emitted in reverse topological
 * order: a component is emitted after every component it calls, so processing
 * them in emission order analyzes each component only after its callees are
 * final. The explicit frame stack keeps the traversal bounded by the call
 * chain depth without C recursion.
 */
typedef struct cg_sum_tarjan {
    size_t function_count;
    const size_t *adj_offsets;
    const size_t *adj_items;
    size_t *index;
    size_t *lowlink;
    bool *on_stack;
    size_t *stack;
    size_t stack_count;
    size_t *scratch;
    size_t scratch_count;
    size_t *frame_node;
    size_t *frame_edge;
    size_t frame_count;
    size_t frame_capacity;
    cg_sum_scc_t *sccs;
    size_t scc_count;
    size_t scc_capacity;
    size_t next_index;
    bool oom;
} cg_sum_tarjan_t;

static bool cg_sum_tarjan_init(cg_sum_tarjan_t *tarjan, size_t function_count,
                               const size_t *adj_offsets, const size_t *adj_items) {
    memset(tarjan, 0, sizeof(*tarjan));
    tarjan->function_count = function_count;
    tarjan->adj_offsets = adj_offsets;
    tarjan->adj_items = adj_items;
    size_t slots = function_count > 0 ? function_count : 1;
    tarjan->index = (size_t *)malloc(slots * sizeof(*tarjan->index));
    tarjan->lowlink = (size_t *)malloc(slots * sizeof(*tarjan->lowlink));
    tarjan->on_stack = (bool *)calloc(slots, sizeof(*tarjan->on_stack));
    tarjan->stack = (size_t *)malloc(slots * sizeof(*tarjan->stack));
    tarjan->scratch = (size_t *)malloc(slots * sizeof(*tarjan->scratch));
    if (tarjan->index == NULL || tarjan->lowlink == NULL || tarjan->on_stack == NULL ||
        tarjan->stack == NULL || tarjan->scratch == NULL) {
        tarjan->oom = true;
        return false;
    }
    for (size_t idx = 0; idx < slots; idx++) {
        tarjan->index[idx] = CG_SUM_SCC_UNVISITED;
    }
    return true;
}

static bool cg_sum_tarjan_push_frame(cg_sum_tarjan_t *tarjan, size_t node) {
    if (tarjan->frame_count == tarjan->frame_capacity) {
        size_t capacity = tarjan->frame_capacity == 0 ? 16 : tarjan->frame_capacity * 2;
        size_t *grown_node = (size_t *)realloc(tarjan->frame_node, capacity * sizeof(*grown_node));
        if (grown_node == NULL) {
            tarjan->oom = true;
            return false;
        }
        tarjan->frame_node = grown_node;
        size_t *grown_edge = (size_t *)realloc(tarjan->frame_edge, capacity * sizeof(*grown_edge));
        if (grown_edge == NULL) {
            tarjan->oom = true;
            return false;
        }
        tarjan->frame_edge = grown_edge;
        tarjan->frame_capacity = capacity;
    }
    tarjan->frame_node[tarjan->frame_count] = node;
    tarjan->frame_edge[tarjan->frame_count] = 0;
    tarjan->frame_count++;
    return true;
}

static bool cg_sum_tarjan_visit(cg_sum_tarjan_t *tarjan, size_t node) {
    if (tarjan->stack_count >= tarjan->function_count) {
        /* Each function is visited exactly once, so the traversal stack
         * never exceeds the per-function capacity; the guard keeps the
         * invariant explicit. */
        tarjan->oom = true;
        return false;
    }
    tarjan->index[node] = tarjan->next_index;
    tarjan->lowlink[node] = tarjan->next_index;
    tarjan->next_index++;
    tarjan->stack[tarjan->stack_count++] = node;
    tarjan->on_stack[node] = true;
    return cg_sum_tarjan_push_frame(tarjan, node);
}

/* Pops the component rooted at `root` off the traversal stack and appends it
 * (members sorted ascending). */
static bool cg_sum_tarjan_emit(cg_sum_tarjan_t *tarjan, size_t root) {
    tarjan->scratch_count = 0;
    while (tarjan->stack_count > 0) {
        size_t member = tarjan->stack[--tarjan->stack_count];
        tarjan->on_stack[member] = false;
        tarjan->scratch[tarjan->scratch_count++] = member;
        if (member == root) {
            break;
        }
    }
    for (size_t idx = 1; idx < tarjan->scratch_count; idx++) {
        size_t value = tarjan->scratch[idx];
        size_t position = idx;
        while (position > 0 && tarjan->scratch[position - 1] > value) {
            tarjan->scratch[position] = tarjan->scratch[position - 1];
            position--;
        }
        tarjan->scratch[position] = value;
    }
    if (tarjan->scc_count == tarjan->scc_capacity) {
        size_t capacity = tarjan->scc_capacity == 0 ? 8 : tarjan->scc_capacity * 2;
        cg_sum_scc_t *grown = (cg_sum_scc_t *)realloc(tarjan->sccs, capacity * sizeof(*grown));
        if (grown == NULL) {
            tarjan->oom = true;
            return false;
        }
        tarjan->sccs = grown;
        tarjan->scc_capacity = capacity;
    }
    cg_sum_scc_t *scc = &tarjan->sccs[tarjan->scc_count++];
    scc->members = (size_t *)malloc((tarjan->scratch_count > 0 ? tarjan->scratch_count : 1) *
                                    sizeof(*scc->members));
    if (scc->members == NULL) {
        tarjan->oom = true;
        return false;
    }
    if (tarjan->scratch_count > 0) {
        memcpy(scc->members, tarjan->scratch, tarjan->scratch_count * sizeof(*scc->members));
    }
    scc->member_count = tarjan->scratch_count;
    return true;
}

/* Processes the top frame: descends into an unvisited neighbor (pushing its
 * frame), relaxes a back-edge lowlink, or finishes the node (emitting its
 * component when it roots one) and restores the parent's lowlink. */
static bool cg_sum_tarjan_step(cg_sum_tarjan_t *tarjan) {
    size_t top = tarjan->frame_count - 1;
    size_t node = tarjan->frame_node[top];
    if (tarjan->frame_edge[top] < tarjan->adj_offsets[node + 1]) {
        size_t neighbor = tarjan->adj_items[tarjan->frame_edge[top]++];
        if (tarjan->index[neighbor] == CG_SUM_SCC_UNVISITED) {
            return cg_sum_tarjan_visit(tarjan, neighbor);
        }
        if (tarjan->on_stack[neighbor] && tarjan->index[neighbor] < tarjan->lowlink[node]) {
            tarjan->lowlink[node] = tarjan->index[neighbor];
        }
        return true;
    }
    if (tarjan->lowlink[node] == tarjan->index[node] && !cg_sum_tarjan_emit(tarjan, node)) {
        return false;
    }
    tarjan->frame_count--;
    if (tarjan->frame_count > 0) {
        size_t parent = tarjan->frame_node[tarjan->frame_count - 1];
        if (tarjan->lowlink[node] < tarjan->lowlink[parent]) {
            tarjan->lowlink[parent] = tarjan->lowlink[node];
        }
    }
    return true;
}

static bool cg_sum_tarjan_run(cg_sum_tarjan_t *tarjan) {
    for (size_t root = 0; root < tarjan->function_count && !tarjan->oom; root++) {
        if (tarjan->index[root] != CG_SUM_SCC_UNVISITED) {
            continue;
        }
        if (!cg_sum_tarjan_visit(tarjan, root)) {
            return false;
        }
        while (tarjan->frame_count > 0 && !tarjan->oom) {
            if (!cg_sum_tarjan_step(tarjan)) {
                return false;
            }
        }
    }
    return !tarjan->oom;
}

static void cg_sum_tarjan_free(cg_sum_tarjan_t *tarjan) {
    free(tarjan->index);
    free(tarjan->lowlink);
    free(tarjan->on_stack);
    free(tarjan->stack);
    free(tarjan->scratch);
    free(tarjan->frame_node);
    free(tarjan->frame_edge);
    for (size_t idx = 0; idx < tarjan->scc_count; idx++) {
        free(tarjan->sccs[idx].members);
    }
    free(tarjan->sccs);
    memset(tarjan, 0, sizeof(*tarjan));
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
    size_t var_count = cg_sum_var_count(func);
    analysis->var_count = var_count;
    if (var_count > 0) {
        analysis->vars = (const cg_ir_variable_t **)calloc(var_count, sizeof(*analysis->vars));
        if (analysis->vars == NULL) {
            analysis->oom = true;
            return false;
        }
        cg_sum_fill_vars(func, analysis->vars, var_count);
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
    if (fact->kind == CG_SUM_FACT_WRITE) {
        return CG_SUM_EVIDENCE_WRITTEN;
    }
    return CG_SUM_EVIDENCE_READ;
}

/* True when the fact contributes a parameter evidence entry. */
static bool cg_sum_fact_is_param_evidence(const cg_sum_fact_t *fact) {
    return fact->kind == CG_SUM_FACT_READ || fact->kind == CG_SUM_FACT_RELEASED ||
           fact->kind == CG_SUM_FACT_FORWARDED || fact->kind == CG_SUM_FACT_WRITE;
}

/* Fills the per-parameter flags and the evidence CSR (two passes over the
 * facts: count, then fill in recording order through a cursor copy). */
static bool cg_sum_fill_param_evidence(cg_sum_analysis_t *analysis,
                                       cg_sum_function_summary_t *summary) {
    if (analysis->param_count == 0) {
        /* A function without parameters carries no flags or evidence. */
        return true;
    }
    summary->param_reads = (bool *)calloc(analysis->param_count, sizeof(*summary->param_reads));
    summary->param_releases =
        (bool *)calloc(analysis->param_count, sizeof(*summary->param_releases));
    summary->param_writes = (bool *)calloc(analysis->param_count, sizeof(*summary->param_writes));
    summary->evidence_offsets =
        (size_t *)calloc(analysis->param_count + 1, sizeof(*summary->evidence_offsets));
    if (summary->param_reads == NULL || summary->param_releases == NULL ||
        summary->param_writes == NULL || summary->evidence_offsets == NULL) {
        return false;
    }
    for (size_t idx = 0; idx < analysis->fact_count; idx++) {
        const cg_sum_fact_t *fact = &analysis->facts[idx];
        if (fact->kind == CG_SUM_FACT_READ) {
            summary->param_reads[fact->param] = true;
            summary->evidence_offsets[fact->param + 1]++;
        } else if (fact->kind == CG_SUM_FACT_WRITE) {
            summary->param_writes[fact->param] = true;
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
    /* No evidence entries: nothing to fill through a cursor. */
    if (summary->evidence == NULL) {
        return true;
    }
    size_t *cursor = (size_t *)malloc((analysis->param_count + 1) * sizeof(*cursor));
    if (cursor == NULL) {
        return false;
    }
    memcpy(cursor, summary->evidence_offsets, (analysis->param_count + 1) * sizeof(*cursor));
    for (size_t idx = 0; idx < analysis->fact_count; idx++) {
        const cg_sum_fact_t *fact = &analysis->facts[idx];
        if (!cg_sum_fact_is_param_evidence(fact)) {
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

/* True when an escape fact other than a field escape names `resource` as the
 * escaping resource: the base set the field-escape candidates are filtered
 * against. */
static bool cg_sum_resource_escapes(const cg_sum_analysis_t *analysis, size_t resource) {
    for (size_t idx = 0; idx < analysis->fact_count; idx++) {
        const cg_sum_fact_t *fact = &analysis->facts[idx];
        if (fact->resource != resource) {
            continue;
        }
        if (fact->kind == CG_SUM_FACT_RETURN || fact->kind == CG_SUM_FACT_ESCAPE_OUT_PARAM ||
            fact->kind == CG_SUM_FACT_ESCAPE_EXTERNAL || fact->kind == CG_SUM_FACT_ESCAPE_GLOBAL ||
            fact->kind == CG_SUM_FACT_ESCAPE_CALLBACK || fact->kind == CG_SUM_FACT_ESCAPE_THREAD) {
            return true;
        }
    }
    return false;
}

/* Fills the escape list: the return evidence with a named resource (the
 * function's own allocations that leave with the caller), the out-parameter
 * stores, the external-call, callback, and thread-spawn argument escapes,
 * the global stores, and the field stores whose base escapes, in recording
 * order. A field-escape candidate whose base does not escape is dropped: a
 * field slot dies with its base, so a base that stays inside the function
 * keeps the stored value's leak finding. */
static bool cg_sum_fill_escapes(cg_sum_analysis_t *analysis, cg_sum_function_summary_t *summary) {
    for (size_t idx = 0; idx < analysis->fact_count; idx++) {
        const cg_sum_fact_t *fact = &analysis->facts[idx];
        if (fact->kind == CG_SUM_FACT_ESCAPE_FIELD &&
            !cg_sum_resource_escapes(analysis, fact->base_resource)) {
            continue;
        }
        cg_escape_record_t record;
        memset(&record, 0, sizeof(record));
        if (fact->kind == CG_SUM_FACT_RETURN && fact->resource != CG_SUM_NO_RESOURCE) {
            record.mechanism = CG_ESCAPE_MECHANISM_RETURN;
            record.resource = fact->resource;
            record.target = CG_ESCAPE_NO_TARGET;
            record.site = fact->site;
            record.anchor = fact->expr;
        } else if (fact->kind == CG_SUM_FACT_ESCAPE_OUT_PARAM) {
            record.mechanism = CG_ESCAPE_MECHANISM_OUT_PARAM;
            record.resource = fact->resource;
            record.target = fact->param;
            record.site = fact->site;
            record.anchor = fact->expr;
        } else if (fact->kind == CG_SUM_FACT_ESCAPE_EXTERNAL) {
            record.mechanism = CG_ESCAPE_MECHANISM_EXTERNAL_CALL;
            record.resource = fact->resource;
            record.target = CG_ESCAPE_NO_TARGET;
            record.callee_name = fact->external_name;
            record.site = fact->site;
            record.anchor = fact->expr;
        } else if (fact->kind == CG_SUM_FACT_ESCAPE_GLOBAL) {
            record.mechanism = CG_ESCAPE_MECHANISM_GLOBAL;
            record.resource = fact->resource;
            record.target = fact->global;
            record.site = fact->site;
            record.anchor = fact->expr;
        } else if (fact->kind == CG_SUM_FACT_ESCAPE_FIELD) {
            record.mechanism = CG_ESCAPE_MECHANISM_FIELD;
            record.resource = fact->resource;
            record.target = fact->field_index;
            record.site = fact->site;
            record.anchor = fact->expr;
        } else if (fact->kind == CG_SUM_FACT_ESCAPE_CALLBACK) {
            record.mechanism = CG_ESCAPE_MECHANISM_CALLBACK;
            record.resource = fact->resource;
            record.target = CG_ESCAPE_NO_TARGET;
            record.callee_name = fact->external_name;
            record.site = fact->site;
            record.anchor = fact->expr;
        } else if (fact->kind == CG_SUM_FACT_ESCAPE_THREAD) {
            record.mechanism = CG_ESCAPE_MECHANISM_THREAD;
            record.resource = fact->resource;
            record.target = CG_ESCAPE_NO_TARGET;
            record.callee_name = fact->external_name;
            record.site = fact->site;
            record.anchor = fact->expr;
        } else {
            continue;
        }
        if (!cg_escape_list_add(&summary->escapes, &record)) {
            return false;
        }
    }
    return true;
}

/* Fills the unresolved-call records in recording order. */
static bool cg_sum_fill_unresolved_calls(cg_sum_analysis_t *analysis,
                                         cg_sum_function_summary_t *summary) {
    size_t count = 0;
    for (size_t idx = 0; idx < analysis->fact_count; idx++) {
        if (analysis->facts[idx].kind == CG_SUM_FACT_UNRESOLVED_CALL) {
            count++;
        }
    }
    if (count > 0) {
        summary->unresolved_calls =
            (cg_sum_unresolved_call_t *)calloc(count, sizeof(*summary->unresolved_calls));
        if (summary->unresolved_calls == NULL) {
            return false;
        }
    }
    size_t cursor = 0;
    for (size_t idx = 0; idx < analysis->fact_count; idx++) {
        const cg_sum_fact_t *fact = &analysis->facts[idx];
        if (fact->kind != CG_SUM_FACT_UNRESOLVED_CALL) {
            continue;
        }
        cg_sum_unresolved_call_t *entry = &summary->unresolved_calls[cursor++];
        entry->callee_name = fact->external_name;
        entry->indirect = fact->indirect;
        entry->site = fact->site;
        entry->anchor = fact->expr;
    }
    summary->unresolved_call_count = count;
    return true;
}

/* Builds the summary of the analyzed function into `summary` (a zeroed
 * struct the caller owns). */
static bool cg_sum_build_summary(cg_sum_analysis_t *analysis, cg_sum_function_summary_t *summary) {
    summary->function = analysis->function;
    summary->param_count = analysis->param_count;
    return cg_sum_fill_param_evidence(analysis, summary) &&
           cg_sum_fill_return_facts(analysis, summary) && cg_sum_fill_escapes(analysis, summary) &&
           cg_sum_fill_unresolved_calls(analysis, summary);
}

/* --- Summary storage and comparison --- */

/* Releases the summary's owned storage and zeroes the struct. */
static void cg_sum_summary_clear(cg_sum_function_summary_t *summary) {
    free(summary->param_reads);
    free(summary->param_releases);
    free(summary->param_writes);
    free(summary->evidence);
    free(summary->evidence_offsets);
    free(summary->returns);
    free(summary->releases);
    free(summary->escapes.records);
    free(summary->unresolved_calls);
    memset(summary, 0, sizeof(*summary));
}

static bool cg_sum_evidence_equal(const cg_sum_evidence_t *left, const cg_sum_evidence_t *right) {
    return left->kind == right->kind && left->callee == right->callee &&
           left->anchor == right->anchor && cg_sum_span_equal(&left->site, &right->site);
}

static bool cg_sum_return_equal(const cg_sum_return_t *left, const cg_sum_return_t *right) {
    return left->via_callee == right->via_callee && left->resource == right->resource &&
           left->callee == right->callee && cg_sum_span_equal(&left->site, &right->site);
}

static bool cg_sum_release_equal(const cg_sum_release_t *left, const cg_sum_release_t *right) {
    return left->callee == right->callee && left->argument == right->argument &&
           left->resource == right->resource && left->block == right->block &&
           left->stmt == right->stmt && cg_sum_span_equal(&left->site, &right->site);
}

static bool cg_sum_escape_equal(const cg_escape_record_t *left, const cg_escape_record_t *right) {
    return left->mechanism == right->mechanism && left->resource == right->resource &&
           left->target == right->target &&
           cg_sum_name_equal(left->callee_name, right->callee_name) &&
           left->anchor == right->anchor && cg_sum_span_equal(&left->site, &right->site);
}

static bool cg_sum_unresolved_equal(const cg_sum_unresolved_call_t *left,
                                    const cg_sum_unresolved_call_t *right) {
    return cg_sum_name_equal(left->callee_name, right->callee_name) &&
           left->indirect == right->indirect && left->anchor == right->anchor &&
           cg_sum_span_equal(&left->site, &right->site);
}

/* The per-parameter read/release/write flags agree. */
static bool cg_sum_param_flags_equal(const cg_sum_function_summary_t *left,
                                     const cg_sum_function_summary_t *right) {
    for (size_t param = 0; param < left->param_count; param++) {
        bool left_reads = left->param_reads != NULL && left->param_reads[param];
        bool right_reads = right->param_reads != NULL && right->param_reads[param];
        bool left_releases = left->param_releases != NULL && left->param_releases[param];
        bool right_releases = right->param_releases != NULL && right->param_releases[param];
        bool left_writes = left->param_writes != NULL && left->param_writes[param];
        bool right_writes = right->param_writes != NULL && right->param_writes[param];
        if (left_reads != right_reads || left_releases != right_releases ||
            left_writes != right_writes) {
            return false;
        }
    }
    return true;
}

/* The parameter evidence CSR (layout + entries) agrees. */
static bool cg_sum_evidence_section_equal(const cg_sum_function_summary_t *left,
                                          const cg_sum_function_summary_t *right) {
    if ((left->evidence_offsets == NULL) != (right->evidence_offsets == NULL) ||
        (left->evidence == NULL) != (right->evidence == NULL)) {
        return false;
    }
    if (left->evidence_offsets == NULL || left->evidence == NULL) {
        return true;
    }
    for (size_t param = 0; param <= left->param_count; param++) {
        if (left->evidence_offsets[param] != right->evidence_offsets[param]) {
            return false;
        }
    }
    for (size_t idx = 0; idx < left->evidence_offsets[left->param_count]; idx++) {
        if (!cg_sum_evidence_equal(&left->evidence[idx], &right->evidence[idx])) {
            return false;
        }
    }
    return true;
}

/* The return-ownership and consumption-linkage entries agree. */
static bool cg_sum_linkage_section_equal(const cg_sum_function_summary_t *left,
                                         const cg_sum_function_summary_t *right) {
    if (left->returns != NULL && right->returns != NULL) {
        for (size_t idx = 0; idx < left->return_count; idx++) {
            if (!cg_sum_return_equal(&left->returns[idx], &right->returns[idx])) {
                return false;
            }
        }
    }
    if (left->releases != NULL && right->releases != NULL) {
        for (size_t idx = 0; idx < left->release_count; idx++) {
            if (!cg_sum_release_equal(&left->releases[idx], &right->releases[idx])) {
                return false;
            }
        }
    }
    return true;
}

/* The escape records and unresolved-call records agree. */
static bool cg_sum_escape_section_equal(const cg_sum_function_summary_t *left,
                                        const cg_sum_function_summary_t *right) {
    if (left->escapes.records != NULL && right->escapes.records != NULL) {
        for (size_t idx = 0; idx < left->escapes.count; idx++) {
            if (!cg_sum_escape_equal(&left->escapes.records[idx], &right->escapes.records[idx])) {
                return false;
            }
        }
    }
    if (left->unresolved_calls != NULL && right->unresolved_calls != NULL) {
        for (size_t idx = 0; idx < left->unresolved_call_count; idx++) {
            if (!cg_sum_unresolved_equal(&left->unresolved_calls[idx],
                                         &right->unresolved_calls[idx])) {
                return false;
            }
        }
    }
    return true;
}

/* True when two summaries agree on every fact (the invalidation test of the
 * SCC iteration). */
static bool cg_sum_summary_equal(const cg_sum_function_summary_t *left,
                                 const cg_sum_function_summary_t *right) {
    if (left->function != right->function || left->param_count != right->param_count ||
        left->returns_owned != right->returns_owned || left->return_count != right->return_count ||
        left->release_count != right->release_count ||
        left->escapes.count != right->escapes.count ||
        left->unresolved_call_count != right->unresolved_call_count) {
        return false;
    }
    return cg_sum_param_flags_equal(left, right) && cg_sum_evidence_section_equal(left, right) &&
           cg_sum_linkage_section_equal(left, right) && cg_sum_escape_section_equal(left, right);
}

/* --- SCC processing: the least fixed point with invalidation --- */

typedef struct cg_sum_processor {
    cg_sum_solution_t *solution;
    /* Borrowed user contract registry (NULL = built-in models alone). */
    const cg_contract_registry_t *contracts;
    const cg_sum_fp_map_t *fp_maps;
    const cg_cfg_t *const *cfgs;
    const size_t *caller_offsets;
    const size_t *caller_items;
    size_t caller_items_count;
    const bool *self_edge;
    /* Per-function iteration state. */
    bool *built;
    bool *member;
    bool *queued;
    /* The circular FIFO worklist (at most one live slot per function). */
    size_t *queue;
    size_t queue_slots;
    bool oom;
} cg_sum_processor_t;

static bool cg_sum_processor_init(cg_sum_processor_t *proc, cg_sum_solution_t *solution,
                                  const cg_contract_registry_t *contracts,
                                  const cg_sum_fp_map_t *fp_maps, const cg_cfg_t *const *cfgs,
                                  const size_t *caller_offsets, const size_t *caller_items,
                                  size_t caller_items_count, const bool *self_edge) {
    memset(proc, 0, sizeof(*proc));
    proc->solution = solution;
    proc->contracts = contracts;
    proc->fp_maps = fp_maps;
    proc->cfgs = cfgs;
    proc->caller_offsets = caller_offsets;
    proc->caller_items = caller_items;
    proc->caller_items_count = caller_items_count;
    proc->self_edge = self_edge;
    size_t slots = solution->summary_count > 0 ? solution->summary_count : 1;
    proc->built = (bool *)calloc(slots, sizeof(*proc->built));
    proc->member = (bool *)calloc(slots, sizeof(*proc->member));
    proc->queued = (bool *)calloc(slots, sizeof(*proc->queued));
    proc->queue = (size_t *)malloc(slots * sizeof(*proc->queue));
    proc->queue_slots = slots;
    if (proc->built == NULL || proc->member == NULL || proc->queued == NULL ||
        proc->queue == NULL) {
        proc->oom = true;
        return false;
    }
    return true;
}

static void cg_sum_processor_free(cg_sum_processor_t *proc) {
    free(proc->built);
    proc->built = NULL;
    free(proc->member);
    proc->member = NULL;
    free(proc->queued);
    proc->queued = NULL;
    free(proc->queue);
    proc->queue = NULL;
}

/* Analyzes `function` and builds its summary into `fresh` (a zeroed struct
 * the caller owns; on failure the caller clears it). */
static bool cg_sum_analyze_into(cg_sum_processor_t *proc, size_t function,
                                cg_sum_function_summary_t *fresh) {
    cg_sum_analysis_t analysis;
    memset(&analysis, 0, sizeof(analysis));
    analysis.solution = proc->solution;
    analysis.resources = proc->solution->resources;
    analysis.contracts = proc->contracts;
    analysis.cfg = proc->cfgs[function];
    analysis.function = function;
    analysis.fp_map = &proc->fp_maps[function];
    bool analyzed =
        cg_sum_analyze(&analysis) && !analysis.oom && cg_sum_build_summary(&analysis, fresh);
    free(analysis.facts);
    cg_sum_analysis_free_vars(&analysis);
    proc->oom = proc->oom || analysis.oom || !analyzed;
    return !proc->oom;
}

/* Stores `fresh` as the summary of `function` when it differs from the stored
 * one (freeing the previous storage); reports whether the summary changed. */
static void cg_sum_store_summary(cg_sum_processor_t *proc, size_t function,
                                 cg_sum_function_summary_t *fresh, bool *changed_out) {
    bool first = !proc->built[function];
    bool equal = !first && cg_sum_summary_equal(&proc->solution->summaries[function], fresh);
    if (equal) {
        cg_sum_summary_clear(fresh);
        *changed_out = false;
        return;
    }
    if (!first) {
        cg_sum_summary_clear(&proc->solution->summaries[function]);
    }
    proc->solution->summaries[function] = *fresh;
    memset(fresh, 0, sizeof(*fresh));
    proc->built[function] = true;
    *changed_out = true;
}

/* Processes the SCCs in reverse topological order: a singleton without a
 * self-edge is analyzed once (its callees are final); every other component
 * bootstraps its members to the least fixed point — a deterministic FIFO
 * worklist re-analyzes members whose stored summary changed and re-enqueues
 * their in-component callers (invalidation). */
/* Sets or clears the component-membership flags of `scc`'s members. */
static void cg_sum_mark_members(cg_sum_processor_t *proc, const cg_sum_scc_t *scc, bool mark) {
    for (size_t idx = 0; idx < scc->member_count; idx++) {
        proc->member[scc->members[idx]] = mark;
    }
}

/* Analyzes and stores the summary of a singleton member without a self-edge
 * (its callees are final: the components are processed callee-first). */
static bool cg_sum_process_singleton(cg_sum_processor_t *proc, size_t member) {
    cg_sum_function_summary_t fresh;
    memset(&fresh, 0, sizeof(fresh));
    if (!cg_sum_analyze_into(proc, member, &fresh)) {
        cg_sum_summary_clear(&fresh);
        return false;
    }
    bool changed = false;
    cg_sum_store_summary(proc, member, &fresh, &changed);
    return true;
}

/* Enqueues the changed summary's callers that belong to the component being
 * processed (the invalidation step: their facts may rest on the old
 * summary). */
static void cg_sum_invalidate_callers(cg_sum_processor_t *proc, size_t function, size_t *tail,
                                      size_t *live) {
    for (size_t idx = proc->caller_offsets[function];
         idx < proc->caller_offsets[function + 1] && idx < proc->caller_items_count; idx++) {
        size_t caller = proc->caller_items[idx];
        if (proc->member[caller] && !proc->queued[caller]) {
            proc->queued[caller] = true;
            proc->queue[*tail] = caller;
            *tail = (*tail + 1) % proc->queue_slots;
            (*live)++;
        }
    }
}

/* Bootstraps one component's member summaries to the least fixed point: a
 * deterministic FIFO worklist re-analyzes members whose stored summary
 * changed and re-enqueues their in-component callers. The summary map is
 * monotone in the callee summaries it reads, so the worklist empties at the
 * fixed point. */
static bool cg_sum_process_component(cg_sum_processor_t *proc, const cg_sum_scc_t *scc) {
    size_t head = 0;
    size_t tail = 0;
    size_t live = 0;
    for (size_t idx = 0; idx < scc->member_count; idx++) {
        proc->queued[scc->members[idx]] = true;
        proc->queue[tail] = scc->members[idx];
        tail = (tail + 1) % proc->queue_slots;
        live++;
    }
    while (live > 0 && !proc->oom) {
        size_t function = proc->queue[head];
        head = (head + 1) % proc->queue_slots;
        live--;
        proc->queued[function] = false;
        cg_sum_function_summary_t fresh;
        memset(&fresh, 0, sizeof(fresh));
        if (!cg_sum_analyze_into(proc, function, &fresh)) {
            cg_sum_summary_clear(&fresh);
            break;
        }
        bool changed = false;
        cg_sum_store_summary(proc, function, &fresh, &changed);
        if (changed) {
            cg_sum_invalidate_callers(proc, function, &tail, &live);
        }
    }
    return !proc->oom;
}

static bool cg_sum_process_sccs(cg_sum_processor_t *proc, const cg_sum_scc_t *sccs,
                                size_t scc_count) {
    for (size_t scc_idx = 0; scc_idx < scc_count && !proc->oom; scc_idx++) {
        const cg_sum_scc_t *scc = &sccs[scc_idx];
        cg_sum_mark_members(proc, scc, true);
        bool singleton = scc->member_count == 1 && !proc->self_edge[scc->members[0]];
        bool processed = singleton ? cg_sum_process_singleton(proc, scc->members[0])
                                   : cg_sum_process_component(proc, scc);
        cg_sum_mark_members(proc, scc, false);
        proc->oom = proc->oom || !processed;
    }
    return !proc->oom;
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

cg_sum_solution_t *cg_sum_solve(const cg_ir_module_t *module, const cg_cfg_t *const *cfgs,
                                size_t cfg_count, const cg_resource_solution_t *resources,
                                const cg_contract_registry_t *contracts) {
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

    /* The processing pipeline: function-pointer may-sets, call edges, the
     * caller/component CSR data, the SCC decomposition, and the SCC
     * processing itself. Every scratch allocation follows the single-exit
     * cleanup discipline. */
    cg_sum_fp_map_t *fp_maps = NULL;
    cg_sum_edge_context_t edges;
    memset(&edges, 0, sizeof(edges));
    size_t *caller_offsets = NULL;
    size_t *caller_items = NULL;
    size_t *adj_offsets = NULL;
    size_t *adj_items = NULL;
    bool *self_edge = NULL;
    cg_sum_tarjan_t tarjan;
    memset(&tarjan, 0, sizeof(tarjan));
    bool failed = false;

    if (cfg_count > 0) {
        fp_maps = cg_sum_build_fp_maps(module, cfgs, cfg_count);
        failed = fp_maps == NULL;
    }
    if (!failed) {
        failed = !cg_sum_collect_edges(module, fp_maps, cfgs, cfg_count, &edges);
    }
    if (!failed) {
        /* The callers of each function (the invalidation edges). */
        failed = !cg_sum_build_csr(function_count, edges.callees, edges.callers, edges.edge_count,
                                   &caller_offsets, &caller_items);
    }
    if (!failed) {
        /* The callees of each function (the Tarjan adjacency). */
        failed = !cg_sum_build_csr(function_count, edges.callers, edges.callees, edges.edge_count,
                                   &adj_offsets, &adj_items);
    }
    if (!failed && function_count > 0) {
        self_edge = (bool *)calloc(function_count, sizeof(*self_edge));
        if (self_edge == NULL) {
            failed = true;
        } else {
            cg_sum_fill_self_edges(&edges, self_edge);
        }
    }
    if (!failed) {
        failed = !cg_sum_tarjan_init(&tarjan, function_count, adj_offsets, adj_items) ||
                 !cg_sum_tarjan_run(&tarjan);
    }
    if (!failed) {
        cg_sum_processor_t proc;
        bool proc_ok =
            cg_sum_processor_init(&proc, solution, contracts, fp_maps, cfgs, caller_offsets,
                                  caller_items, edges.edge_count, self_edge);
        if (proc_ok) {
            proc_ok = cg_sum_process_sccs(&proc, tarjan.sccs, tarjan.scc_count);
        }
        cg_sum_processor_free(&proc);
        failed = !proc_ok;
    }

    free(edges.callers);
    free(edges.callees);
    free(caller_offsets);
    free(caller_items);
    free(adj_offsets);
    free(adj_items);
    free(self_edge);
    cg_sum_tarjan_free(&tarjan);
    cg_sum_fp_maps_free(fp_maps, cfg_count);

    if (failed) {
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
            free(summary->param_writes);
            free(summary->evidence);
            free(summary->evidence_offsets);
            free(summary->returns);
            free(summary->releases);
            free(summary->escapes.records);
            free(summary->unresolved_calls);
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

bool cg_sum_param_writes(const cg_sum_solution_t *solution, size_t function, size_t param) {
    const cg_sum_function_summary_t *summary = cg_sum_at(solution, function);
    if (summary == NULL || summary->param_writes == NULL || param >= summary->param_count) {
        return false;
    }
    return summary->param_writes[param];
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
    return summary != NULL && cg_escape_list_contains(&summary->escapes, resource);
}

size_t cg_sum_escape_count(const cg_sum_solution_t *solution, size_t function) {
    const cg_sum_function_summary_t *summary = cg_sum_at(solution, function);
    return summary != NULL ? summary->escapes.count : 0;
}

const cg_escape_record_t *cg_sum_escape_at(const cg_sum_solution_t *solution, size_t function,
                                           size_t position) {
    const cg_sum_function_summary_t *summary = cg_sum_at(solution, function);
    if (summary == NULL || summary->escapes.records == NULL || position >= summary->escapes.count) {
        return NULL;
    }
    return &summary->escapes.records[position];
}

size_t cg_sum_unresolved_call_count(const cg_sum_solution_t *solution, size_t function) {
    const cg_sum_function_summary_t *summary = cg_sum_at(solution, function);
    return summary != NULL ? summary->unresolved_call_count : 0;
}

const cg_sum_unresolved_call_t *cg_sum_unresolved_call_at(const cg_sum_solution_t *solution,
                                                          size_t function, size_t position) {
    const cg_sum_function_summary_t *summary = cg_sum_at(solution, function);
    if (summary == NULL || summary->unresolved_calls == NULL ||
        position >= summary->unresolved_call_count) {
        return NULL;
    }
    return &summary->unresolved_calls[position];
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
    const cg_ir_expr_t *callee = cg_sum_strip_call_target(call->as.call.callee);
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
    case CG_RESOURCE_ALLOC_OTHER:
        return "custom allocation";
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

/* The first evidence entry of `kind` among the parameter's entries, or NULL. */
static const cg_sum_evidence_t *cg_sum_find_evidence(const cg_sum_solution_t *solution,
                                                     size_t function, size_t param,
                                                     cg_sum_evidence_kind_t kind) {
    size_t count = cg_sum_param_evidence_count(solution, function, param);
    for (size_t pos = 0; pos < count; pos++) {
        const cg_sum_evidence_t *evidence =
            cg_sum_param_evidence_at(solution, function, param, pos);
        if (evidence != NULL && evidence->kind == kind) {
            return evidence;
        }
    }
    return NULL;
}

/* Appends the release clauses (the release operations and the forwarding
 * callees); `first_out` tracks whether the clause chain is still empty. */
static void cg_sum_explain_release_clauses(cg_sum_buffer_t *buffer,
                                           const cg_sum_solution_t *solution,
                                           const cg_sum_function_summary_t *summary, size_t param,
                                           bool *first_out) {
    size_t count = cg_sum_param_evidence_count(solution, summary->function, param);
    for (size_t pos = 0; pos < count; pos++) {
        const cg_sum_evidence_t *evidence =
            cg_sum_param_evidence_at(solution, summary->function, param, pos);
        if (evidence == NULL || (evidence->kind != CG_SUM_EVIDENCE_RELEASED &&
                                 evidence->kind != CG_SUM_EVIDENCE_FORWARDED)) {
            continue;
        }
        cg_sum_explain_release_clause(buffer, solution, evidence, *first_out);
        *first_out = false;
    }
}

/* Appends the read clause (the first read use; "borrowed" when the parameter
 * is not released). */
static void cg_sum_explain_read_clause(cg_sum_buffer_t *buffer, const cg_sum_solution_t *solution,
                                       const cg_sum_function_summary_t *summary, size_t param,
                                       bool first, bool released) {
    const cg_sum_evidence_t *evidence =
        cg_sum_find_evidence(solution, summary->function, param, CG_SUM_EVIDENCE_READ);
    if (evidence == NULL) {
        return;
    }
    (void)cg_sum_buffer_appendf(buffer, first ? "read at " : "; read at ");
    cg_sum_append_location(buffer, evidence->site);
    if (!released) {
        (void)cg_sum_buffer_append(buffer, " (borrowed)");
    }
}

/* Appends the written clause (the first store through the parameter). */
static void cg_sum_explain_written_clause(cg_sum_buffer_t *buffer,
                                          const cg_sum_solution_t *solution,
                                          const cg_sum_function_summary_t *summary, size_t param,
                                          bool first) {
    const cg_sum_evidence_t *evidence =
        cg_sum_find_evidence(solution, summary->function, param, CG_SUM_EVIDENCE_WRITTEN);
    if (evidence == NULL) {
        return;
    }
    (void)cg_sum_buffer_appendf(buffer, first ? "written through at " : "; written through at ");
    cg_sum_append_location(buffer, evidence->site);
}

static void cg_sum_explain_parameter(cg_sum_buffer_t *buffer, const cg_sum_solution_t *solution,
                                     const cg_sum_function_summary_t *summary, size_t param) {
    (void)cg_sum_buffer_appendf(buffer, "  parameter %zu: ", param);
    bool released = summary->param_releases != NULL && summary->param_releases[param];
    bool read = summary->param_reads != NULL && summary->param_reads[param];
    bool written = summary->param_writes != NULL && summary->param_writes[param];
    if (!released && !read && !written) {
        (void)cg_sum_buffer_append(buffer, "unused\n");
        return;
    }
    bool first = true;
    cg_sum_explain_release_clauses(buffer, solution, summary, param, &first);
    if (read) {
        cg_sum_explain_read_clause(buffer, solution, summary, param, first, released);
    }
    if (written) {
        cg_sum_explain_written_clause(buffer, solution, summary, param, first);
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

static void cg_sum_explain_escapes(cg_sum_buffer_t *buffer, const cg_sum_solution_t *solution,
                                   const cg_sum_function_summary_t *summary) {
    for (size_t pos = 0; pos < summary->escapes.count; pos++) {
        const cg_escape_record_t *record = cg_sum_escape_at(solution, summary->function, pos);
        if (record == NULL) {
            continue;
        }
        (void)cg_sum_buffer_appendf(buffer, "  resource %zu escapes", record->resource);
        if (record->mechanism == CG_ESCAPE_MECHANISM_OUT_PARAM) {
            (void)cg_sum_buffer_appendf(buffer, " through out-parameter %zu at ", record->target);
        } else if (record->mechanism == CG_ESCAPE_MECHANISM_EXTERNAL_CALL) {
            (void)cg_sum_buffer_appendf(buffer, " to %s at ",
                                        record->callee_name != NULL ? record->callee_name
                                                                    : "an unknown callee");
        } else {
            (void)cg_sum_buffer_appendf(buffer, " via %s at ",
                                        cg_escape_mechanism_name(record->mechanism));
        }
        cg_sum_append_location(buffer, record->site);
        (void)cg_sum_buffer_append(buffer, "\n");
    }
}

static void cg_sum_explain_unresolved_calls(cg_sum_buffer_t *buffer,
                                            const cg_sum_solution_t *solution,
                                            const cg_sum_function_summary_t *summary) {
    for (size_t pos = 0; pos < summary->unresolved_call_count; pos++) {
        const cg_sum_unresolved_call_t *entry =
            cg_sum_unresolved_call_at(solution, summary->function, pos);
        if (entry == NULL) {
            continue;
        }
        (void)cg_sum_buffer_append(buffer, "  unresolved call at ");
        cg_sum_append_location(buffer, entry->site);
        if (entry->indirect) {
            (void)cg_sum_buffer_appendf(buffer,
                                        entry->callee_name != NULL
                                            ? " (function pointer, external target '%s')"
                                            : " (function pointer, unknown target)",
                                        entry->callee_name != NULL ? entry->callee_name : "");
        } else if (entry->callee_name != NULL) {
            (void)cg_sum_buffer_appendf(buffer, " (external function '%s')", entry->callee_name);
        }
        (void)cg_sum_buffer_append(buffer, "\n");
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
    cg_sum_explain_escapes(&buffer, solution, summary);
    cg_sum_explain_unresolved_calls(&buffer, solution, summary);
    if (buffer.oom) {
        free(buffer.items);
        return NULL;
    }
    return buffer.items;
}
