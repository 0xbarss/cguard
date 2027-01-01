#include "cguard/memory_safety.h"

#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/diagnostic.h"
#include "cguard/ir.h"
#include "cguard/ownership.h"
#include "cguard/summaries.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * Memory-safety detectors over the ownership inference (see
 * cguard/memory_safety.h).
 *
 * The scan consumes three evidence sources without re-deriving any of
 * them:
 *
 *  - the ownership inference's per-block path facts, recorded transitions,
 *    and resource identities (cguard/ownership.h);
 *  - the points-to flow solution's resolved effects: a free/realloc
 *    operation's acted-upon objects, resolved by the flow engine against
 *    the running state at the operation's position (never re-resolved
 *    here, so a release's object carries no block-granularity
 *    approximation);
 *  - the points-to flow solution's per-block OUT states, which bound the
 *    pointers a use may reference (the documented block-granularity
 *    boundary).
 *
 * Detection has two evidence regimes:
 *
 *  - Within one basic block the statement order is exact (blocks carry no
 *    internal branching), so a modeled release recorded before a use in
 *    the block's statement order proves the finding: use-after-free,
 *    double-free, release-of-replaced, and stale use after replacement all
 *    classify as Proven under model.
 *  - Across blocks a finding rests on may-facts: a release whose operation
 *    location reaches the use block along some path, and a used pointer
 *    whose points-to set at the block may contain the resource. Such
 *    findings classify as Potential. The all-paths release dimension is
 *    not used to upgrade them: it summarizes block-resolved may-effects and
 *    can overclaim definite release when an operation's action depends on
 *    merged path states, so may-release is the conservative direction.
 *
 * Invalid frees of non-heap storage ride the resolved effects: an effect
 * naming a stack object, a string-literal global, or a field slot is a
 * release of storage that is not a heap allocation. Effects over the
 * unknown object and effects over nothing (free(NULL)) produce no finding:
 * diagnosing unresolved releases would flag every forwarding wrapper.
 *
 * All loops iterate in deterministic order (effect order, function order,
 * block order, statement order), so a scan's findings are identical across
 * runs; identical findings are deduplicated on emission.
 */

/* One dereference use recorded during a block walk: the dereferencing
 * expression's location and the base variable the descent resolves (NULL
 * when the base is not a plain variable reference). At most one base
 * variable: the descent follows a single pointer-shaped chain. */
typedef struct ms_use {
    size_t stmt_index;
    cg_ir_span_t span;
    const cg_ir_variable_t *var;
} ms_use_t;

/* The resolved effects of one block, filtered from the points-to
 * solution. `stmt_index[i]` is the statement index holding effect `i`'s
 * call (SIZE_MAX when the call is not found among the block's
 * statements); the arrays are owned by the function scan. */
typedef struct ms_block_effects {
    size_t *effect_indices;
    size_t *stmt_index;
    size_t count;
} ms_block_effects_t;

/* Per-function scan context. */
typedef struct ms_function_scan {
    const cg_cfg_t *cfg;
    bool *reachable; /* [block_count] reachable from the entry */
    /* Uses of every reachable block, flat in block order. */
    ms_use_t *uses;
    size_t use_count;
    size_t use_capacity;
    /* [block_count + 1] offsets into `uses`. */
    size_t *use_offsets;
    /* Per-block effect lists (only reachable blocks carry entries). */
    ms_block_effects_t *effects;
    bool oom;
} ms_function_scan_t;

/* The detector context. */
typedef struct ms_detector {
    const cg_own_solution_t *own;
    /* Borrowed function summaries for the interprocedural checks (NULL runs
     * the intraprocedural scan). */
    const cg_sum_solution_t *summaries;
    size_t resource_count;
    /* Object node -> resource index (CG_PT_NO_INDEX otherwise). */
    size_t *object_resource;
    /* Findings collector. */
    cg_diag_finding_t *findings;
    size_t finding_count;
    size_t finding_capacity;
    bool oom;
} ms_detector_t;

/* --- Collector --- */

/* True when two spans begin at the same source location. */
static bool ms_span_equal(cg_ir_span_t left, cg_ir_span_t right) {
    const char *file_left = left.begin.file;
    const char *file_right = right.begin.file;
    bool same_file =
        (file_left == NULL) == (file_right == NULL) &&
        (file_left == NULL || file_right == NULL || strcmp(file_left, file_right) == 0);
    return same_file && left.begin.line == right.begin.line &&
           left.begin.column == right.begin.column;
}

/* True when two findings are identical — the deduplication key: kind,
 * confidence, category, resource, program location, both source
 * locations, and the involved expression. */
static bool ms_finding_equal(const cg_diag_finding_t *left, const cg_diag_finding_t *right) {
    if (left->kind != right->kind || left->confidence != right->confidence ||
        left->category != right->category || left->resource != right->resource ||
        left->function != right->function || left->block != right->block) {
        return false;
    }
    if (!ms_span_equal(left->location, right->location)) {
        return false;
    }
    if (left->has_related != right->has_related) {
        return false;
    }
    if (left->has_related && !ms_span_equal(left->related, right->related)) {
        return false;
    }
    if (left->expression == NULL || right->expression == NULL) {
        return left->expression == right->expression;
    }
    return strcmp(left->expression, right->expression) == 0;
}

static bool ms_emit(ms_detector_t *det, cg_diag_finding_kind_t kind, cg_diag_confidence_t conf,
                    cg_diag_category_t cat, size_t resource, size_t function, size_t block,
                    cg_ir_span_t location, bool has_related, cg_ir_span_t related,
                    const char *expression) {
    cg_diag_finding_t finding;
    memset(&finding, 0, sizeof(finding));
    finding.kind = kind;
    finding.severity =
        kind == CG_DIAG_MEMORY_LEAK ? CG_DIAG_SEVERITY_WARNING : CG_DIAG_SEVERITY_ERROR;
    finding.confidence = conf;
    finding.category = cat;
    finding.resource = resource;
    finding.function = function;
    finding.block = block;
    finding.location = location;
    finding.has_related = has_related;
    finding.related = related;
    finding.expression = expression;
    for (size_t idx = 0; idx < det->finding_count; idx++) {
        if (ms_finding_equal(&det->findings[idx], &finding)) {
            return true;
        }
    }
    if (det->finding_count == det->finding_capacity) {
        size_t capacity = det->finding_capacity == 0 ? 8 : det->finding_capacity * 2;
        cg_diag_finding_t *grown =
            (cg_diag_finding_t *)realloc(det->findings, capacity * sizeof(*grown));
        if (grown == NULL) {
            det->oom = true;
            return false;
        }
        det->findings = grown;
        det->finding_capacity = capacity;
    }
    det->findings[det->finding_count++] = finding;
    return true;
}

/* --- Setup --- */

static bool ms_build_object_map(ms_detector_t *det) {
    size_t node_count = det->own->points_to->base.node_count;
    det->object_resource =
        (size_t *)calloc(node_count > 0 ? node_count : 1, sizeof(*det->object_resource));
    if (det->object_resource == NULL) {
        det->oom = true;
        return false;
    }
    for (size_t idx = 0; idx < node_count; idx++) {
        det->object_resource[idx] = CG_PT_NO_INDEX;
    }
    for (size_t idx = 0; idx < det->resource_count; idx++) {
        const cg_resource_t *resource = cg_resource_at(det->own->resources, idx);
        if (resource != NULL && resource->object_node < node_count) {
            det->object_resource[resource->object_node] = idx;
        }
    }
    return true;
}

/* The module function index whose CFG was built from `function`, or
 * CG_PT_NO_INDEX. */
static size_t ms_find_function(const ms_detector_t *det, const cg_ir_function_t *function) {
    if (function == NULL) {
        return CG_PT_NO_INDEX;
    }
    for (size_t idx = 0; idx < det->own->cfg_count; idx++) {
        const cg_cfg_t *cfg = det->own->cfgs[idx];
        if (cfg != NULL && cfg->function == function) {
            return idx;
        }
    }
    return CG_PT_NO_INDEX;
}

/* The points-to set of `var` at the end of `block` in the function whose
 * CFG owns `var`, or NULL. */
static const cg_pt_set_t *ms_points_to_at(const ms_detector_t *det, const cg_ir_variable_t *var,
                                          size_t block) {
    const cg_pt_node_t *node = cg_pt_flow_find_variable_node(det->own->points_to, var);
    if (node == NULL) {
        return NULL;
    }
    return cg_pt_flow_points_to_at(det->own->points_to, node, block);
}

/* True when the set contains `object`. */
static bool ms_set_contains(const cg_pt_set_t *set, size_t object) {
    if (set == NULL) {
        return false;
    }
    for (size_t idx = 0; idx < set->count; idx++) {
        if (set->items[idx] == object) {
            return true;
        }
    }
    return false;
}

/* The resource index of the object at `object_node`, or CG_PT_NO_INDEX. */
static size_t ms_resource_of(const ms_detector_t *det, size_t object_node) {
    if (object_node >= det->own->points_to->base.node_count) {
        return CG_PT_NO_INDEX;
    }
    return det->object_resource[object_node];
}

/* --- Statement walk: uses and effect positions --- */

/* Descends the pointer-shaped containers of a dereference expression to
 * the variable it references; NULL when the base is not a plain variable
 * reference (pointer arithmetic, unknown bases, ...). */
static const cg_ir_variable_t *ms_base_variable(const cg_ir_expr_t *expr) {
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

/* The block-walk context: the function scan collecting uses, plus the
 * block's resolved effects whose call positions the walk fixes. */
typedef struct ms_walk {
    ms_detector_t *det;
    ms_function_scan_t *scan;
    const ms_block_effects_t *effects;
} ms_walk_t;

static bool ms_walk_add_use(ms_walk_t *walk, size_t stmt_index, const cg_ir_expr_t *expr) {
    ms_use_t use;
    use.stmt_index = stmt_index;
    use.span = expr->span;
    use.var = ms_base_variable(expr);
    if (walk->scan->use_count == walk->scan->use_capacity) {
        size_t capacity = walk->scan->use_capacity == 0 ? 8 : walk->scan->use_capacity * 2;
        ms_use_t *grown = (ms_use_t *)realloc(walk->scan->uses, capacity * sizeof(*grown));
        if (grown == NULL) {
            walk->scan->oom = true;
            return false;
        }
        walk->scan->uses = grown;
        walk->scan->use_capacity = capacity;
    }
    walk->scan->uses[walk->scan->use_count++] = use;
    return true;
}

static bool ms_walk_expr(ms_walk_t *walk, size_t stmt_index, const cg_ir_expr_t *expr);

/* Walks the operand subtree of a dereference-shaped expression after the
 * use it records (a use and a modeled operation can share one expression
 * tree). */
static bool ms_walk_deref_children(ms_walk_t *walk, size_t stmt_index, const cg_ir_expr_t *expr) {
    if (expr->kind == CG_IR_EXPR_DEREF) {
        return ms_walk_expr(walk, stmt_index, expr->as.operand);
    }
    if (expr->kind == CG_IR_EXPR_FIELD) {
        return ms_walk_expr(walk, stmt_index, expr->as.field.base);
    }
    return ms_walk_expr(walk, stmt_index, expr->as.index.base) &&
           ms_walk_expr(walk, stmt_index, expr->as.index.index);
}

/* Walks a call expression: a call matching one of the block's resolved
 * effects fixes that effect's position in the block's statement order,
 * then the callee and the arguments are walked. */
static bool ms_walk_call(ms_walk_t *walk, size_t stmt_index, const cg_ir_expr_t *expr) {
    for (size_t idx = 0; idx < walk->effects->count; idx++) {
        const cg_pt_effect_t *effect =
            &walk->det->own->points_to->effects[walk->effects->effect_indices[idx]];
        if (effect->call == expr) {
            walk->effects->stmt_index[idx] = stmt_index;
        }
    }
    if (!ms_walk_expr(walk, stmt_index, expr->as.call.callee)) {
        return false;
    }
    for (size_t arg = 0; arg < expr->as.call.arg_count; arg++) {
        if (!ms_walk_expr(walk, stmt_index, expr->as.call.args[arg])) {
            return false;
        }
    }
    return true;
}

static bool ms_walk_expr(ms_walk_t *walk, size_t stmt_index, const cg_ir_expr_t *expr) {
    if (expr == NULL) {
        return true;
    }
    switch (expr->kind) {
    case CG_IR_EXPR_DEREF:
    case CG_IR_EXPR_FIELD:
    case CG_IR_EXPR_INDEX:
        /* A dereference-shaped expression uses the pointer value it
         * reads through. */
        return ms_walk_add_use(walk, stmt_index, expr) &&
               ms_walk_deref_children(walk, stmt_index, expr);
    case CG_IR_EXPR_CALL:
        return ms_walk_call(walk, stmt_index, expr);
    case CG_IR_EXPR_ADDR_OF:
        return ms_walk_expr(walk, stmt_index, expr->as.operand);
    case CG_IR_EXPR_CAST:
        return ms_walk_expr(walk, stmt_index, expr->as.cast.operand);
    case CG_IR_EXPR_UNARY:
        return ms_walk_expr(walk, stmt_index, expr->as.unary.operand);
    case CG_IR_EXPR_BINARY:
        return ms_walk_expr(walk, stmt_index, expr->as.binary.lhs) &&
               ms_walk_expr(walk, stmt_index, expr->as.binary.rhs);
    default:
        /* Leaves: constants, variable/function references, unknown
         * expressions — no use or modeled operation inside. */
        return true;
    }
}

/* Walks one block statement. Structural statements contribute only their
 * condition (bodies, loop steps, and case statements live in separate
 * blocks — the CFG layer places them; the for statement's init and step
 * are emitted as ordinary statements of their own blocks). A nested block
 * statement is walked defensively so a misplaced statement cannot drop a
 * use. */
static bool ms_walk_stmt(ms_walk_t *walk, size_t stmt_index, const cg_ir_stmt_t *stmt) {
    if (stmt == NULL) {
        return true;
    }
    switch (stmt->kind) {
    case CG_IR_STMT_DECL:
        return stmt->as.decl.variable != NULL &&
               ms_walk_expr(walk, stmt_index, stmt->as.decl.variable->initializer);
    case CG_IR_STMT_ASSIGN:
        return ms_walk_expr(walk, stmt_index, stmt->as.assign.target) &&
               ms_walk_expr(walk, stmt_index, stmt->as.assign.value);
    case CG_IR_STMT_EXPR:
        return ms_walk_expr(walk, stmt_index, stmt->as.expr_stmt.expr);
    case CG_IR_STMT_RETURN:
        return ms_walk_expr(walk, stmt_index, stmt->as.ret.value);
    case CG_IR_STMT_IF:
        return ms_walk_expr(walk, stmt_index, stmt->as.if_stmt.cond);
    case CG_IR_STMT_WHILE:
        return ms_walk_expr(walk, stmt_index, stmt->as.while_stmt.cond);
    case CG_IR_STMT_FOR:
        return ms_walk_expr(walk, stmt_index, stmt->as.for_stmt.cond);
    case CG_IR_STMT_SWITCH: {
        if (!ms_walk_expr(walk, stmt_index, stmt->as.switch_stmt.cond)) {
            return false;
        }
        const cg_ir_case_t *cases = stmt->as.switch_stmt.cases;
        for (size_t case_idx = 0; case_idx < stmt->as.switch_stmt.case_count; case_idx++) {
            for (size_t value_idx = 0; value_idx < cases[case_idx].value_count; value_idx++) {
                if (!ms_walk_expr(walk, stmt_index, cases[case_idx].values[value_idx])) {
                    return false;
                }
            }
        }
        return true;
    }
    case CG_IR_STMT_BLOCK:
        for (size_t idx = 0; idx < stmt->as.block.count; idx++) {
            if (!ms_walk_stmt(walk, stmt_index, stmt->as.block.stmts[idx])) {
                return false;
            }
        }
        return true;
    default:
        /* Empty, jumps, break/continue, and UNKNOWN statements carry no
         * visible use or modeled operation at this layer. */
        return true;
    }
}

/* --- Reachability --- */

/* Marks every block reachable from the entry (deterministic forward
 * closure). */
static void ms_mark_reachable(const cg_cfg_t *cfg, bool *reachable) {
    if (cfg->entry >= cfg->block_count) {
        return;
    }
    reachable[cfg->entry] = true;
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t block = 0; block < cfg->block_count; block++) {
            if (!reachable[block]) {
                continue;
            }
            for (size_t edge = 0; edge < cfg->blocks[block].edge_count; edge++) {
                size_t target = cfg->blocks[block].edges[edge].target;
                if (target < cfg->block_count && !reachable[target]) {
                    reachable[target] = true;
                    changed = true;
                }
            }
        }
    }
}

/* The blocks reachable from `source` (deterministic forward closure,
 * including the source itself); caller frees. NULL on allocation
 * failure. */
static bool *ms_reachable_from(const cg_cfg_t *cfg, size_t source) {
    bool *seen = (bool *)calloc(cfg->block_count, sizeof(*seen));
    if (seen == NULL || source >= cfg->block_count) {
        free(seen);
        return NULL;
    }
    seen[source] = true;
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t block = 0; block < cfg->block_count; block++) {
            if (!seen[block]) {
                continue;
            }
            for (size_t edge = 0; edge < cfg->blocks[block].edge_count; edge++) {
                size_t target = cfg->blocks[block].edges[edge].target;
                if (target < cfg->block_count && !seen[target]) {
                    seen[target] = true;
                    changed = true;
                }
            }
        }
    }
    return seen;
}

/* --- Per-block collection --- */

/* Collects the block's resolved effects (free/realloc operations resolved
 * in the block) into freshly allocated storage. */
static bool ms_collect_block_effects(ms_detector_t *det, ms_function_scan_t *scan, size_t function,
                                     size_t block) {
    const cg_pt_flow_solution_t *points_to = det->own->points_to;
    size_t *indices = (size_t *)calloc(points_to->effect_count > 0 ? points_to->effect_count : 1,
                                       sizeof(*indices));
    scan->effects[block].stmt_index =
        (size_t *)calloc(points_to->effect_count > 0 ? points_to->effect_count : 1,
                         sizeof(*scan->effects[block].stmt_index));
    if (indices == NULL || scan->effects[block].stmt_index == NULL) {
        scan->oom = true;
        free(indices);
        return false;
    }
    for (size_t idx = 0; idx < points_to->effect_count; idx++) {
        const cg_pt_effect_t *effect = &points_to->effects[idx];
        if (ms_find_function(det, effect->function) != function || effect->block != block) {
            continue;
        }
        indices[scan->effects[block].count] = idx;
        scan->effects[block].stmt_index[scan->effects[block].count] = SIZE_MAX;
        scan->effects[block].count++;
    }
    scan->effects[block].effect_indices = indices;
    return true;
}

/* The replacement result object recorded for `transition` (the heap object
 * of the replacing allocation), or CG_PT_NO_INDEX when the effect carries
 * none or cannot be located. */
static size_t ms_replacement_result(const ms_detector_t *det, const cg_own_transition_t *transition,
                                    size_t resource_object) {
    const cg_pt_flow_solution_t *points_to = det->own->points_to;
    for (size_t idx = 0; idx < points_to->effect_count; idx++) {
        const cg_pt_effect_t *effect = &points_to->effects[idx];
        if (effect->kind == CG_PT_EFFECT_REPLACE && effect->call == transition->operation &&
            effect->object == resource_object) {
            return effect->result_object;
        }
    }
    return CG_PT_NO_INDEX;
}

/* --- Same-block detection (statement order is exact) --- */

/* Use-after-free: a free recorded before a use in the statement order,
 * the use reading through a pointer whose set contains the acted-upon
 * object. */
static bool ms_check_block_uaf(ms_detector_t *det, size_t function, const ms_function_scan_t *scan,
                               size_t block) {
    const ms_block_effects_t *effects = &scan->effects[block];
    for (size_t idx = 0; idx < effects->count; idx++) {
        const cg_pt_effect_t *effect = &det->own->points_to->effects[effects->effect_indices[idx]];
        size_t stmt = effects->stmt_index[idx];
        if (effect->kind != CG_PT_EFFECT_FREE || stmt == SIZE_MAX) {
            continue;
        }
        size_t resource = ms_resource_of(det, effect->object);
        if (resource == CG_PT_NO_INDEX) {
            continue;
        }
        for (size_t use = scan->use_offsets[block]; use < scan->use_offsets[block + 1]; use++) {
            const ms_use_t *entry = &scan->uses[use];
            if (entry->stmt_index <= stmt || entry->var == NULL) {
                continue;
            }
            if (!ms_set_contains(ms_points_to_at(det, entry->var, block), effect->object)) {
                continue;
            }
            if (!ms_emit(det, CG_DIAG_USE_AFTER_FREE, CG_DIAG_PROVEN, CG_DIAG_CATEGORY_NATIVE,
                         resource, function, block, entry->span, true, effect->site,
                         entry->var->name)) {
                return false;
            }
        }
    }
    return true;
}

/* True when the pair is an ordered double-free pair: two frees of one
 * object at distinct statement positions, `first` the earlier. */
static bool ms_ordered_double_free_pair(const cg_pt_effect_t *first, size_t stmt_first,
                                        const cg_pt_effect_t *second, size_t stmt_second) {
    return first->kind == CG_PT_EFFECT_FREE && second->kind == CG_PT_EFFECT_FREE &&
           stmt_first != SIZE_MAX && stmt_second != SIZE_MAX && stmt_second > stmt_first &&
           second->object == first->object;
}

/* Double-free: two frees of one object in the statement order — the
 * later release acts on an allocation the earlier one released. */
static bool ms_check_block_double_free(ms_detector_t *det, size_t function,
                                       const ms_function_scan_t *scan, size_t block) {
    const ms_block_effects_t *effects = &scan->effects[block];
    for (size_t first = 0; first < effects->count; first++) {
        const cg_pt_effect_t *effect_a =
            &det->own->points_to->effects[effects->effect_indices[first]];
        size_t stmt_a = effects->stmt_index[first];
        for (size_t second = 0; second < effects->count; second++) {
            if (second == first) {
                continue;
            }
            const cg_pt_effect_t *effect_b =
                &det->own->points_to->effects[effects->effect_indices[second]];
            size_t stmt_b = effects->stmt_index[second];
            if (!ms_ordered_double_free_pair(effect_a, stmt_a, effect_b, stmt_b)) {
                continue;
            }
            size_t resource = ms_resource_of(det, effect_a->object);
            if (resource == CG_PT_NO_INDEX) {
                continue;
            }
            if (!ms_emit(det, CG_DIAG_DOUBLE_FREE, CG_DIAG_PROVEN, CG_DIAG_CATEGORY_NATIVE,
                         resource, function, block, effect_b->site, true, effect_a->site, NULL)) {
                return false;
            }
        }
    }
    return true;
}

/* True when the pair is an ordered release-of-replaced pair: a
 * replacement followed by a free of the same object. */
static bool ms_ordered_replaced_free_pair(const cg_pt_effect_t *replaced, size_t stmt_replaced,
                                          const cg_pt_effect_t *freed, size_t stmt_freed) {
    return replaced->kind == CG_PT_EFFECT_REPLACE && freed->kind == CG_PT_EFFECT_FREE &&
           stmt_replaced != SIZE_MAX && stmt_freed != SIZE_MAX && stmt_freed > stmt_replaced &&
           freed->object == replaced->object;
}

/* Release-of-replaced: a replacement recorded before a free of the same
 * object — the release acts on an allocation whose lifetime moved. */
static bool ms_check_block_replaced_free(ms_detector_t *det, size_t function,
                                         const ms_function_scan_t *scan, size_t block) {
    const ms_block_effects_t *effects = &scan->effects[block];
    for (size_t idx = 0; idx < effects->count; idx++) {
        const cg_pt_effect_t *effect = &det->own->points_to->effects[effects->effect_indices[idx]];
        size_t stmt = effects->stmt_index[idx];
        if (effect->kind != CG_PT_EFFECT_REPLACE || stmt == SIZE_MAX) {
            continue;
        }
        size_t resource = ms_resource_of(det, effect->object);
        if (resource == CG_PT_NO_INDEX) {
            continue;
        }
        for (size_t other = 0; other < effects->count; other++) {
            const cg_pt_effect_t *free_effect =
                &det->own->points_to->effects[effects->effect_indices[other]];
            size_t free_stmt = effects->stmt_index[other];
            if (!ms_ordered_replaced_free_pair(effect, stmt, free_effect, free_stmt)) {
                continue;
            }
            if (!ms_emit(det, CG_DIAG_INVALID_FREE, CG_DIAG_PROVEN, CG_DIAG_CATEGORY_NATIVE,
                         resource, function, block, free_effect->site, true, effect->site, NULL)) {
                return false;
            }
        }
    }
    return true;
}

/* Stale use after replacement: a use recorded after the replacement whose
 * pointer still references the old allocation (not the replacement
 * result). */
static bool ms_check_block_stale_use(ms_detector_t *det, size_t function,
                                     const ms_function_scan_t *scan, size_t block) {
    const ms_block_effects_t *effects = &scan->effects[block];
    for (size_t idx = 0; idx < effects->count; idx++) {
        const cg_pt_effect_t *effect = &det->own->points_to->effects[effects->effect_indices[idx]];
        size_t stmt = effects->stmt_index[idx];
        if (effect->kind != CG_PT_EFFECT_REPLACE || stmt == SIZE_MAX) {
            continue;
        }
        size_t resource = ms_resource_of(det, effect->object);
        if (resource == CG_PT_NO_INDEX) {
            continue;
        }
        for (size_t use = scan->use_offsets[block]; use < scan->use_offsets[block + 1]; use++) {
            const ms_use_t *entry = &scan->uses[use];
            if (entry->stmt_index <= stmt || entry->var == NULL) {
                continue;
            }
            const cg_pt_set_t *set = ms_points_to_at(det, entry->var, block);
            if (!ms_set_contains(set, effect->object)) {
                continue;
            }
            if (effect->result_object != CG_PT_NO_INDEX &&
                ms_set_contains(set, effect->result_object)) {
                continue;
            }
            if (!ms_emit(det, CG_DIAG_USE_AFTER_INVALIDATION, CG_DIAG_PROVEN,
                         CG_DIAG_CATEGORY_NATIVE, resource, function, block, entry->span, true,
                         effect->site, entry->var->name)) {
                return false;
            }
        }
    }
    return true;
}

static bool ms_check_block(ms_detector_t *det, size_t function, const ms_function_scan_t *scan,
                           size_t block) {
    return ms_check_block_uaf(det, function, scan, block) &&
           ms_check_block_double_free(det, function, scan, block) &&
           ms_check_block_replaced_free(det, function, scan, block) &&
           ms_check_block_stale_use(det, function, scan, block);
}

/* --- Cross-block detection (may-facts over block reachability) --- */

/* True when `second` locates in a reachable block distinct from
 * `skip_block` and reachable from the source block (`reach` is the
 * source's forward closure). */
static bool ms_second_reaches(const ms_function_scan_t *scan, const cg_cfg_t *cfg,
                              const bool *reach, size_t skip_block,
                              const cg_own_transition_t *second) {
    return second != NULL && second->block < cfg->block_count && second->block != skip_block &&
           reach[second->block] && scan->reachable[second->block];
}

/* Use-after-free across blocks: the release reaches the use block, and
 * the used pointer may reference the resource. */
static bool ms_cross_uaf(ms_detector_t *det, size_t function, const ms_function_scan_t *scan,
                         size_t resource_index, const cg_resource_t *res,
                         const cg_own_transition_t *transition, const bool *reach) {
    const cg_cfg_t *cfg = scan->cfg;
    for (size_t block = 0; block < cfg->block_count; block++) {
        if (!reach[block] || !scan->reachable[block] || block == transition->block) {
            continue;
        }
        for (size_t use = scan->use_offsets[block]; use < scan->use_offsets[block + 1]; use++) {
            const ms_use_t *entry = &scan->uses[use];
            if (entry->var == NULL) {
                continue;
            }
            if (!ms_set_contains(ms_points_to_at(det, entry->var, block), res->object_node)) {
                continue;
            }
            if (!ms_emit(det, CG_DIAG_USE_AFTER_FREE, CG_DIAG_POTENTIAL,
                         CG_DIAG_CATEGORY_POTENTIAL_DEFECT, resource_index, function, block,
                         entry->span, true, transition->site, entry->var->name)) {
                return false;
            }
        }
    }
    return true;
}

/* True when `second` is the release of a cross-block double-free or
 * release-of-replaced pair with `transition`. */
static bool ms_release_pair_second(const cg_own_transition_t *transition,
                                   const cg_own_transition_t *second) {
    return second != NULL && second != transition && second->kind == CG_OWN_TRANSITION_RELEASED &&
           second->function == transition->function;
}

/* Double-free across blocks: the first release reaches the second
 * release's block. */
static bool ms_cross_double_free(ms_detector_t *det, size_t function,
                                 const ms_function_scan_t *scan, size_t resource_index,
                                 const cg_own_transition_t *transition, const bool *reach) {
    const cg_cfg_t *cfg = scan->cfg;
    size_t transitions = cg_own_transition_count(det->own, resource_index);
    for (size_t other = 0; other < transitions; other++) {
        const cg_own_transition_t *second = cg_own_transition_at(det->own, resource_index, other);
        if (!ms_release_pair_second(transition, second) ||
            !ms_second_reaches(scan, cfg, reach, transition->block, second)) {
            continue;
        }
        if (!ms_emit(det, CG_DIAG_DOUBLE_FREE, CG_DIAG_POTENTIAL, CG_DIAG_CATEGORY_POTENTIAL_DEFECT,
                     resource_index, function, second->block, second->site, true, transition->site,
                     NULL)) {
            return false;
        }
    }
    return true;
}

/* The pointer variable a modeled release acts on: the first argument of the
 * release call, unwrapped from casts down to a variable reference (the
 * implicit typed-pointer-to-void* conversion of a free argument is not a
 * transparent cast, and a cast does not change the referenced object — the
 * points-to resolution traces through casts the same way). An unresolvable
 * release expression carries no discriminable identity (the same stance the
 * cross-block checks take for unresolvable pointer expressions). */
static const cg_ir_variable_t *ms_released_variable(const cg_own_transition_t *release) {
    const cg_ir_expr_t *operation = release->operation;
    if (operation == NULL || operation->kind != CG_IR_EXPR_CALL ||
        operation->as.call.args == NULL || operation->as.call.arg_count == 0) {
        return NULL;
    }
    const cg_ir_expr_t *expr = operation->as.call.args[0];
    while (expr != NULL && expr->kind == CG_IR_EXPR_CAST) {
        expr = expr->as.cast.operand;
    }
    if (expr == NULL || expr->kind != CG_IR_EXPR_VAR_REF) {
        return NULL;
    }
    return expr->as.var;
}

/* Release-of-replaced across blocks: the replacement reaches the release,
 * and the released pointer may reference the replaced allocation without
 * already referencing the replacement's result. A release whose pointer
 * adopted the successor frees the live allocation and does not fire (the
 * conditional-replacement idiom: on the paths without the replacement the
 * pointer still holds the original, and on the replacement path it holds
 * the successor — both valid). An unresolvable release expression carries
 * no discriminable identity and does not fire either, consistent with the
 * cross-block stale-use check. */
static bool ms_cross_replaced_release(ms_detector_t *det, size_t function,
                                      const ms_function_scan_t *scan, size_t resource_index,
                                      const cg_resource_t *res,
                                      const cg_own_transition_t *transition, const bool *reach) {
    size_t result = ms_replacement_result(det, transition, res->object_node);
    const cg_cfg_t *cfg = scan->cfg;
    size_t transitions = cg_own_transition_count(det->own, resource_index);
    for (size_t other = 0; other < transitions; other++) {
        const cg_own_transition_t *second = cg_own_transition_at(det->own, resource_index, other);
        if (!ms_release_pair_second(transition, second) ||
            !ms_second_reaches(scan, cfg, reach, transition->block, second)) {
            continue;
        }
        const cg_ir_variable_t *released = ms_released_variable(second);
        if (released == NULL) {
            continue;
        }
        const cg_pt_set_t *set = ms_points_to_at(det, released, second->block);
        if (!ms_set_contains(set, res->object_node)) {
            continue;
        }
        if (result != CG_PT_NO_INDEX && ms_set_contains(set, result)) {
            continue;
        }
        if (!ms_emit(det, CG_DIAG_INVALID_FREE, CG_DIAG_POTENTIAL,
                     CG_DIAG_CATEGORY_POTENTIAL_DEFECT, resource_index, function, second->block,
                     second->site, true, transition->site, released->name)) {
            return false;
        }
    }
    return true;
}

/* Stale use across blocks: the replacement reaches the use block, and the
 * used pointer still references the old allocation (not the replacement
 * result). */
static bool ms_cross_stale_use(ms_detector_t *det, size_t function, const ms_function_scan_t *scan,
                               size_t resource_index, const cg_resource_t *res,
                               const cg_own_transition_t *transition, const bool *reach) {
    size_t result = ms_replacement_result(det, transition, res->object_node);
    const cg_cfg_t *cfg = scan->cfg;
    for (size_t block = 0; block < cfg->block_count; block++) {
        if (!reach[block] || !scan->reachable[block] || block == transition->block) {
            continue;
        }
        for (size_t use = scan->use_offsets[block]; use < scan->use_offsets[block + 1]; use++) {
            const ms_use_t *entry = &scan->uses[use];
            if (entry->var == NULL) {
                continue;
            }
            const cg_pt_set_t *set = ms_points_to_at(det, entry->var, block);
            if (!ms_set_contains(set, res->object_node)) {
                continue;
            }
            if (result != CG_PT_NO_INDEX && ms_set_contains(set, result)) {
                continue;
            }
            if (!ms_emit(det, CG_DIAG_USE_AFTER_INVALIDATION, CG_DIAG_POTENTIAL,
                         CG_DIAG_CATEGORY_POTENTIAL_DEFECT, resource_index, function, block,
                         entry->span, true, transition->site, entry->var->name)) {
                return false;
            }
        }
    }
    return true;
}

static bool ms_check_cross_block(ms_detector_t *det, size_t function,
                                 const ms_function_scan_t *scan) {
    const cg_cfg_t *cfg = scan->cfg;
    for (size_t resource = 0; resource < det->resource_count; resource++) {
        const cg_resource_t *res = cg_resource_at(det->own->resources, resource);
        if (res == NULL) {
            continue;
        }
        size_t transitions = cg_own_transition_count(det->own, resource);
        for (size_t pos = 0; pos < transitions; pos++) {
            const cg_own_transition_t *transition = cg_own_transition_at(det->own, resource, pos);
            if (transition == NULL || transition->function != function ||
                transition->block >= cfg->block_count) {
                continue;
            }
            bool *reach = ms_reachable_from(cfg, transition->block);
            if (reach == NULL) {
                return false;
            }
            bool solved = true;
            if (transition->kind == CG_OWN_TRANSITION_RELEASED) {
                solved = ms_cross_uaf(det, function, scan, resource, res, transition, reach) &&
                         ms_cross_double_free(det, function, scan, resource, transition, reach);
            } else {
                solved = ms_cross_replaced_release(det, function, scan, resource, res, transition,
                                                   reach) &&
                         ms_cross_stale_use(det, function, scan, resource, res, transition, reach);
            }
            free(reach);
            if (!solved) {
                return false;
            }
        }
    }
    return true;
}

/* --- Leak detection --- */

/*
 * True when the function summaries record that `resource` leaves the function
 * without an intraprocedural release: it escapes under one of the recorded
 * mechanisms (the return, a store through an out-parameter, a call to an
 * external or unresolved callee), or a call site consumes it (the call's
 * block reaches the unified exit, so every path leaving the function passed
 * the call). May-facts suppress may-findings: the suppression direction is
 * the conservative one for leak reporting.
 */
static bool ms_interproc_release(ms_detector_t *det, size_t function,
                                 const ms_function_scan_t *scan, size_t resource) {
    if (cg_sum_escapes(det->summaries, function, resource)) {
        return true;
    }
    size_t releases = cg_sum_release_count(det->summaries, function);
    for (size_t pos = 0; pos < releases; pos++) {
        const cg_sum_release_t *entry = cg_sum_release_at(det->summaries, function, pos);
        if (entry == NULL || entry->resource != resource) {
            continue;
        }
        if (entry->block >= scan->cfg->block_count || !scan->reachable[entry->block]) {
            continue;
        }
        bool *reach = ms_reachable_from(scan->cfg, entry->block);
        if (reach == NULL) {
            det->oom = true;
            return false;
        }
        bool reaches_exit = reach[scan->cfg->exit];
        free(reach);
        if (reaches_exit) {
            return true;
        }
    }
    return false;
}

static bool ms_check_leaks(ms_detector_t *det, size_t function, const ms_function_scan_t *scan) {
    const cg_cfg_t *cfg = scan->cfg;
    if (cfg->exit >= cfg->block_count || !scan->reachable[cfg->exit]) {
        return true;
    }
    for (size_t resource = 0; resource < det->resource_count; resource++) {
        const cg_resource_t *res = cg_resource_at(det->own->resources, resource);
        const cg_own_facts_t *facts = cg_own_facts_at(det->own, resource, function, cfg->exit);
        if (res == NULL || facts == NULL || !facts->allocated || facts->released || facts->moved) {
            continue;
        }
        if (det->summaries != NULL && ms_interproc_release(det, function, scan, resource)) {
            continue;
        }
        if (!ms_emit(det, CG_DIAG_MEMORY_LEAK, CG_DIAG_POTENTIAL, CG_DIAG_CATEGORY_POTENTIAL_DEFECT,
                     resource, function, cfg->exit, res->site, false, (cg_ir_span_t){0}, NULL)) {
            return false;
        }
    }
    return true;
}

/* --- Cross-function use-after-free (function summaries) --- */

/*
 * A call site that consumes a resource (the summaries record the release)
 * followed by a use of a pointer that may reference the released resource.
 * Within one block the statement order decides (a use strictly after the
 * call proves the finding — Proven under model, like the intraprocedural
 * same-block tier); across blocks reachability of the use from the call's
 * block makes the finding Potential.
 */
static bool ms_interproc_use(ms_detector_t *det, size_t function, const ms_function_scan_t *scan,
                             const cg_sum_release_t *entry, const cg_resource_t *res,
                             const bool *reach) {
    bool solved = true;
    for (size_t block = 0; block < scan->cfg->block_count && solved; block++) {
        if (!reach[block] || !scan->reachable[block]) {
            continue;
        }
        bool same_block = block == entry->block;
        for (size_t use = scan->use_offsets[block]; use < scan->use_offsets[block + 1] && solved;
             use++) {
            const ms_use_t *entry_use = &scan->uses[use];
            if (entry_use->var == NULL) {
                continue;
            }
            if (same_block && entry_use->stmt_index <= entry->stmt) {
                continue;
            }
            if (!ms_set_contains(ms_points_to_at(det, entry_use->var, block), res->object_node)) {
                continue;
            }
            solved = ms_emit(
                det, CG_DIAG_USE_AFTER_FREE, same_block ? CG_DIAG_PROVEN : CG_DIAG_POTENTIAL,
                same_block ? CG_DIAG_CATEGORY_NATIVE : CG_DIAG_CATEGORY_POTENTIAL_DEFECT,
                entry->resource, function, block, entry_use->span, true, entry->site,
                entry_use->var->name);
        }
    }
    return solved;
}

static bool ms_check_interproc_uaf(ms_detector_t *det, size_t function,
                                   const ms_function_scan_t *scan) {
    if (det->summaries == NULL) {
        return true;
    }
    size_t releases = cg_sum_release_count(det->summaries, function);
    for (size_t pos = 0; pos < releases; pos++) {
        const cg_sum_release_t *entry = cg_sum_release_at(det->summaries, function, pos);
        if (entry == NULL) {
            continue;
        }
        if (entry->resource >= det->resource_count || entry->block >= scan->cfg->block_count ||
            !scan->reachable[entry->block]) {
            continue;
        }
        const cg_resource_t *res = cg_resource_at(det->own->resources, entry->resource);
        if (res == NULL) {
            continue;
        }
        bool *reach = ms_reachable_from(scan->cfg, entry->block);
        if (reach == NULL) {
            det->oom = true;
            return false;
        }
        bool solved = ms_interproc_use(det, function, scan, entry, res, reach);
        free(reach);
        if (!solved) {
            return false;
        }
    }
    return true;
}

/* --- Effect scan: invalid frees of non-heap storage --- */

static bool ms_detect_non_heap_releases(ms_detector_t *det) {
    const cg_pt_flow_solution_t *points_to = det->own->points_to;
    for (size_t idx = 0; idx < points_to->effect_count; idx++) {
        const cg_pt_effect_t *effect = &points_to->effects[idx];
        if (effect->kind != CG_PT_EFFECT_FREE || effect->object >= points_to->base.node_count) {
            continue;
        }
        const cg_pt_node_t *node = &points_to->base.nodes[effect->object];
        if (node->object_kind != CG_PT_OBJECT_STACK && node->object_kind != CG_PT_OBJECT_GLOBAL &&
            node->object_kind != CG_PT_OBJECT_FIELD) {
            continue;
        }
        size_t function = ms_find_function(det, effect->function);
        if (!ms_emit(det, CG_DIAG_INVALID_FREE, CG_DIAG_HIGH, CG_DIAG_CATEGORY_NATIVE,
                     CG_DIAG_NO_RESOURCE, function, effect->block, effect->site, false,
                     (cg_ir_span_t){0}, NULL)) {
            return false;
        }
    }
    return true;
}

/* --- Per-function driver --- */

static void ms_scan_free(ms_function_scan_t *scan) {
    free(scan->reachable);
    free(scan->uses);
    free(scan->use_offsets);
    if (scan->effects != NULL) {
        for (size_t block = 0; block < scan->cfg->block_count; block++) {
            free(scan->effects[block].effect_indices);
            free(scan->effects[block].stmt_index);
        }
        free(scan->effects);
    }
}

static bool ms_scan_function(ms_detector_t *det, size_t function) {
    const cg_cfg_t *cfg = det->own->cfgs[function];
    if (cfg == NULL) {
        return true;
    }
    ms_function_scan_t scan;
    memset(&scan, 0, sizeof(scan));
    scan.cfg = cfg;
    scan.reachable = (bool *)calloc(cfg->block_count, sizeof(*scan.reachable));
    scan.use_offsets = (size_t *)calloc(cfg->block_count + 1, sizeof(*scan.use_offsets));
    scan.effects = (ms_block_effects_t *)calloc(cfg->block_count, sizeof(*scan.effects));
    if (scan.reachable == NULL || scan.use_offsets == NULL || scan.effects == NULL) {
        free(scan.reachable);
        free(scan.use_offsets);
        free(scan.effects);
        return false;
    }
    ms_mark_reachable(cfg, scan.reachable);
    for (size_t block = 0; block < cfg->block_count; block++) {
        scan.use_offsets[block] = scan.use_count;
        if (!scan.reachable[block]) {
            continue;
        }
        if (!ms_collect_block_effects(det, &scan, function, block)) {
            ms_scan_free(&scan);
            return false;
        }
        ms_walk_t walk = {det, &scan, &scan.effects[block]};
        const cg_cfg_block_t *blk = &cfg->blocks[block];
        for (size_t stmt = 0; stmt < blk->stmt_count; stmt++) {
            if (!ms_walk_stmt(&walk, stmt, blk->stmts[stmt])) {
                ms_scan_free(&scan);
                return false;
            }
        }
    }
    scan.use_offsets[cfg->block_count] = scan.use_count;
    bool solved = true;
    for (size_t block = 0; block < cfg->block_count && solved; block++) {
        if (scan.reachable[block]) {
            solved = ms_check_block(det, function, &scan, block);
        }
    }
    solved = solved && ms_check_cross_block(det, function, &scan);
    solved = solved && ms_check_interproc_uaf(det, function, &scan);
    solved = solved && ms_check_leaks(det, function, &scan);
    ms_scan_free(&scan);
    return solved;
}

/* --- Public API --- */

cg_diag_report_t *cg_memory_safety_scan(const cg_own_solution_t *ownership) {
    return cg_memory_safety_scan_with_summaries(ownership, NULL);
}

cg_diag_report_t *cg_memory_safety_scan_with_summaries(const cg_own_solution_t *ownership,
                                                       const cg_sum_solution_t *summaries) {
    if (ownership == NULL || ownership->points_to == NULL) {
        return NULL;
    }
    ms_detector_t det;
    memset(&det, 0, sizeof(det));
    det.own = ownership;
    det.summaries = summaries;
    det.resource_count = ownership->resources != NULL ? ownership->resources->resource_count : 0;

    cg_diag_report_t *report = (cg_diag_report_t *)calloc(1, sizeof(*report));
    if (report == NULL) {
        return NULL;
    }
    report->ownership = ownership;

    if (!ms_build_object_map(&det) || !ms_detect_non_heap_releases(&det)) {
        free(det.findings);
        free(det.object_resource);
        cg_diag_report_free(report);
        return NULL;
    }
    for (size_t function = 0; function < ownership->cfg_count && !det.oom; function++) {
        if (!ms_scan_function(&det, function)) {
            det.oom = true;
        }
    }
    if (det.oom) {
        free(det.findings);
        free(det.object_resource);
        cg_diag_report_free(report);
        return NULL;
    }
    report->findings = det.findings;
    report->finding_count = det.finding_count;
    free(det.object_resource);
    return report;
}