#include "cguard/borrow.h"

#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/diagnostic.h"
#include "cguard/ir.h"
#include "cguard/lifetime.h"
#include "cguard/ownership.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * Borrow analysis over the ownership inference (see cguard/borrow.h).
 *
 * The solve consumes the ownership inference's evidence sources without
 * re-deriving any of them:
 *
 *  - the points-to flow solution's per-block OUT states, which bound the
 *    pointers an access may reference (the documented block-granularity
 *    boundary shared with the memory-safety detectors);
 *  - the resource model's identities (one resource per modeled allocation),
 *    which turn an access to a heap object into a borrow of a resource.
 *
 * Detection walks every reachable block's statements in order. An access is
 * a dereference-shaped expression (dereference, field, or index) whose base
 * resolves to a plain variable reference; the access is a write when the
 * expression sits in an assignment's target position and a read otherwise.
 * Each access of a variable whose points-to set at the block's exit state
 * contains a resource's object records one borrow event per resource.
 *
 * Overlap pairing is policy-independent: two events of one resource through
 * different variables, with at least one write, overlap when they sit in
 * one block (statement order exact — the Proven tier) or in mutually
 * reachable blocks (a may-overlap — the Potential tier). Immutable-immutable
 * overlaps are permitted by the borrowing policy and recorded by nothing.
 *
 * With a lifetime solution, the pairing refines to the non-lexical model: a
 * borrow ends at the last use of its pointer variable, so a same-block pair
 * is recorded only when the earlier borrow's variable is still usable at the
 * later access, and a cross-block pair only when a CFG visit order permits
 * the two borrows to be simultaneously live. The liveness facts are
 * any-occurrence over-approximations (see cguard/lifetime.h), so a pair the
 * refinement drops was already unreachable on every path where the two
 * borrows could overlap. Without one, the pairing is lexical and
 * conservative: a borrow is live until the end of the function.
 *
 * The scan applies the selected policy to those facts: inference reports
 * nothing, checked reports the definite tier, strict also reports the
 * path-qualified tier. Findings are ownership-policy violations — the
 * distinction from native memory-safety defects is carried by the finding
 * category, never by a message template.
 *
 * All loops iterate in deterministic order (function order, block order,
 * statement order, event order), so a solve's events and conflicts and a
 * scan's findings are identical across runs; identical findings are
 * deduplicated on emission.
 */

/* --- Solver context --- */

typedef struct br_solver {
    const cg_own_solution_t *own;
    /* Borrowed lifetime solution backing the non-lexical pairing (NULL runs
     * the lexical-conservative model). */
    const cg_lifetime_solution_t *lifetimes;
    size_t resource_count;
    /* Object node -> resource index (CG_PT_NO_INDEX otherwise). */
    size_t *object_resource;
    /* Event collector. */
    cg_borrow_event_t *events;
    size_t event_count;
    size_t event_capacity;
    /* Conflict collector. */
    cg_borrow_conflict_t *conflicts;
    size_t conflict_count;
    size_t conflict_capacity;
    bool oom;
} br_solver_t;

/* --- Queries over the points-to solution --- */

/* The points-to set of `var` at the end of `block` in the function whose
 * CFG owns `var`, or NULL. */
static const cg_pt_set_t *br_points_to_at(const br_solver_t *solver, const cg_ir_variable_t *var,
                                          size_t block) {
    const cg_pt_node_t *node = cg_pt_flow_find_variable_node(solver->own->points_to, var);
    if (node == NULL) {
        return NULL;
    }
    return cg_pt_flow_points_to_at(solver->own->points_to, node, block);
}

/* The resource index of the object at `object_node`, or CG_PT_NO_INDEX. */
static size_t br_resource_of(const br_solver_t *solver, size_t object_node) {
    if (object_node >= solver->own->points_to->base.node_count) {
        return CG_PT_NO_INDEX;
    }
    return solver->object_resource[object_node];
}

/* --- Setup --- */

static bool br_build_object_map(br_solver_t *solver) {
    size_t node_count = solver->own->points_to->base.node_count;
    solver->object_resource =
        (size_t *)calloc(node_count > 0 ? node_count : 1, sizeof(*solver->object_resource));
    if (solver->object_resource == NULL) {
        solver->oom = true;
        return false;
    }
    for (size_t idx = 0; idx < node_count; idx++) {
        solver->object_resource[idx] = CG_PT_NO_INDEX;
    }
    for (size_t idx = 0; idx < solver->resource_count; idx++) {
        const cg_resource_t *resource = cg_resource_at(solver->own->resources, idx);
        if (resource != NULL && resource->object_node < node_count) {
            solver->object_resource[resource->object_node] = idx;
        }
    }
    return true;
}

/* --- Statement walk: borrow events --- */

/* Descends the pointer-shaped containers of an access expression to the
 * variable it references; NULL when the base is not a plain variable
 * reference (pointer arithmetic, unknown bases, ...). */
static const cg_ir_variable_t *br_base_variable(const cg_ir_expr_t *expr) {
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

/* The block-walk context: the solver collecting events, plus the access's
 * program location. */
typedef struct br_walk {
    br_solver_t *solver;
    size_t function;
    size_t block;
    size_t stmt_index;
} br_walk_t;

static bool br_walk_add_event(br_walk_t *walk, const cg_ir_expr_t *expr, cg_borrow_kind_t kind,
                              const cg_ir_variable_t *var) {
    const cg_pt_set_t *set = br_points_to_at(walk->solver, var, walk->block);
    if (set == NULL) {
        return true;
    }
    for (size_t idx = 0; idx < set->count; idx++) {
        size_t resource = br_resource_of(walk->solver, set->items[idx]);
        if (resource == CG_PT_NO_INDEX) {
            continue;
        }
        if (walk->solver->event_count == walk->solver->event_capacity) {
            size_t capacity =
                walk->solver->event_capacity == 0 ? 8 : walk->solver->event_capacity * 2;
            cg_borrow_event_t *grown =
                (cg_borrow_event_t *)realloc(walk->solver->events, capacity * sizeof(*grown));
            if (grown == NULL) {
                walk->solver->oom = true;
                return false;
            }
            walk->solver->events = grown;
            walk->solver->event_capacity = capacity;
        }
        cg_borrow_event_t event;
        memset(&event, 0, sizeof(event));
        event.kind = kind;
        event.function = walk->function;
        event.block = walk->block;
        event.stmt_index = walk->stmt_index;
        event.resource = resource;
        event.variable = var;
        event.site = expr->span;
        walk->solver->events[walk->solver->event_count++] = event;
    }
    return true;
}

static bool br_walk_expr(br_walk_t *walk, size_t stmt_index, const cg_ir_expr_t *expr, bool write);

/* Walks the operand subtree of an access expression after the access it
 * records (the subtrees are value positions: nested reads). */
static bool br_walk_access_children(br_walk_t *walk, size_t stmt_index, const cg_ir_expr_t *expr) {
    if (expr->kind == CG_IR_EXPR_DEREF) {
        return br_walk_expr(walk, stmt_index, expr->as.operand, false);
    }
    if (expr->kind == CG_IR_EXPR_FIELD) {
        return br_walk_expr(walk, stmt_index, expr->as.field.base, false);
    }
    return br_walk_expr(walk, stmt_index, expr->as.index.base, false) &&
           br_walk_expr(walk, stmt_index, expr->as.index.index, false);
}

static bool br_walk_expr(br_walk_t *walk, size_t stmt_index, const cg_ir_expr_t *expr, bool write) {
    if (expr == NULL) {
        return true;
    }
    switch (expr->kind) {
    case CG_IR_EXPR_DEREF:
    case CG_IR_EXPR_FIELD:
    case CG_IR_EXPR_INDEX: {
        /* A dereference-shaped expression accesses the pointer value it
         * reads through: a write in target position, a read otherwise. */
        const cg_ir_variable_t *var = br_base_variable(expr);
        if (var != NULL &&
            !br_walk_add_event(walk, expr, write ? CG_BORROW_MUTABLE : CG_BORROW_IMMUTABLE, var)) {
            return false;
        }
        return br_walk_access_children(walk, stmt_index, expr);
    }
    case CG_IR_EXPR_CALL: {
        if (!br_walk_expr(walk, stmt_index, expr->as.call.callee, false)) {
            return false;
        }
        for (size_t arg = 0; arg < expr->as.call.arg_count; arg++) {
            if (!br_walk_expr(walk, stmt_index, expr->as.call.args[arg], false)) {
                return false;
            }
        }
        return true;
    }
    case CG_IR_EXPR_ADDR_OF:
        return br_walk_expr(walk, stmt_index, expr->as.operand, false);
    case CG_IR_EXPR_CAST:
        return br_walk_expr(walk, stmt_index, expr->as.cast.operand, false);
    case CG_IR_EXPR_UNARY:
        return br_walk_expr(walk, stmt_index, expr->as.unary.operand, false);
    case CG_IR_EXPR_BINARY:
        return br_walk_expr(walk, stmt_index, expr->as.binary.lhs, false) &&
               br_walk_expr(walk, stmt_index, expr->as.binary.rhs, false);
    default:
        /* Leaves: constants, variable/function references, unknown
         * expressions — no access at this layer. */
        return true;
    }
}

/* Walks one block statement: an assignment's target is the write position,
 * every other expression position is a read. Structural statements
 * contribute only their condition (bodies, loop steps, and case statements
 * live in separate blocks — the CFG layer places them; a loop's init and
 * step are emitted as ordinary statements of their own blocks). A nested
 * block statement is walked defensively so a misplaced statement cannot drop
 * an access. */
static bool br_walk_stmt(br_walk_t *walk, size_t stmt_index, const cg_ir_stmt_t *stmt) {
    if (stmt == NULL) {
        return true;
    }
    switch (stmt->kind) {
    case CG_IR_STMT_DECL:
        return stmt->as.decl.variable != NULL &&
               br_walk_expr(walk, stmt_index, stmt->as.decl.variable->initializer, false);
    case CG_IR_STMT_ASSIGN:
        return br_walk_expr(walk, stmt_index, stmt->as.assign.target, true) &&
               br_walk_expr(walk, stmt_index, stmt->as.assign.value, false);
    case CG_IR_STMT_EXPR:
        return br_walk_expr(walk, stmt_index, stmt->as.expr_stmt.expr, false);
    case CG_IR_STMT_RETURN:
        return br_walk_expr(walk, stmt_index, stmt->as.ret.value, false);
    case CG_IR_STMT_IF:
        return br_walk_expr(walk, stmt_index, stmt->as.if_stmt.cond, false);
    case CG_IR_STMT_WHILE:
        return br_walk_expr(walk, stmt_index, stmt->as.while_stmt.cond, false);
    case CG_IR_STMT_FOR:
        return br_walk_expr(walk, stmt_index, stmt->as.for_stmt.cond, false);
    case CG_IR_STMT_SWITCH: {
        if (!br_walk_expr(walk, stmt_index, stmt->as.switch_stmt.cond, false)) {
            return false;
        }
        const cg_ir_case_t *cases = stmt->as.switch_stmt.cases;
        for (size_t case_idx = 0; case_idx < stmt->as.switch_stmt.case_count; case_idx++) {
            for (size_t value_idx = 0; value_idx < cases[case_idx].value_count; value_idx++) {
                if (!br_walk_expr(walk, stmt_index, cases[case_idx].values[value_idx], false)) {
                    return false;
                }
            }
        }
        return true;
    }
    case CG_IR_STMT_BLOCK:
        for (size_t idx = 0; idx < stmt->as.block.count; idx++) {
            if (!br_walk_stmt(walk, stmt_index, stmt->as.block.stmts[idx])) {
                return false;
            }
        }
        return true;
    default:
        /* Empty, jumps, break/continue, and UNKNOWN statements carry no
         * visible access at this layer. */
        return true;
    }
}

/* --- Reachability --- */

/* Marks every block reachable from the entry (deterministic forward
 * closure). */
static void br_mark_reachable(const cg_cfg_t *cfg, bool *reachable) {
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
 * including the source itself); caller frees. NULL on allocation failure. */
static bool *br_reachable_from(const cg_cfg_t *cfg, size_t source) {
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

/* --- Overlap pairing --- */

/* True when `variable` is still usable at the given position — it occurs at
 * the statement or later of the block, or on some path from the block's
 * successors (the non-lexical termination evidence). The lexical model (no
 * lifetime solution) carries no termination evidence: always true. */
static bool br_variable_live_at(const br_solver_t *solver, size_t function,
                                const cg_ir_variable_t *variable, size_t block, size_t stmt) {
    if (solver->lifetimes == NULL) {
        return true;
    }
    return cg_lifetime_used_at_or_after(solver->lifetimes, function, variable, block, stmt) ||
           cg_lifetime_used_after_block(solver->lifetimes, function, variable, block);
}

/* True when the pair conflicts under the exclusive-borrow rule: one
 * resource, different pointer variables, at least one write access. */
static bool br_conflicting_pair(const cg_borrow_event_t *first, const cg_borrow_event_t *second) {
    return first->resource == second->resource && first->variable != second->variable &&
           (first->kind == CG_BORROW_MUTABLE || second->kind == CG_BORROW_MUTABLE);
}

static bool br_add_conflict(br_solver_t *solver, cg_borrow_overlap_t overlap,
                            const cg_borrow_event_t *first, const cg_borrow_event_t *second) {
    if (solver->conflict_count == solver->conflict_capacity) {
        size_t capacity = solver->conflict_capacity == 0 ? 8 : solver->conflict_capacity * 2;
        cg_borrow_conflict_t *grown =
            (cg_borrow_conflict_t *)realloc(solver->conflicts, capacity * sizeof(*grown));
        if (grown == NULL) {
            solver->oom = true;
            return false;
        }
        solver->conflicts = grown;
        solver->conflict_capacity = capacity;
    }
    cg_borrow_conflict_t conflict;
    memset(&conflict, 0, sizeof(conflict));
    conflict.overlap = overlap;
    conflict.resource = first->resource;
    conflict.function = first->function;
    conflict.first = (size_t)(first - solver->events);
    conflict.second = (size_t)(second - solver->events);
    solver->conflicts[solver->conflict_count++] = conflict;
    return true;
}

/* Same-block pairs: the function's events are collected in block order, so
 * each block's events form one contiguous slice in statement order; within
 * a slice the statement order is exact, so a conflicting pair overlaps when
 * the earlier borrow's variable is still usable at the later access (the
 * non-lexical termination test — the lexical model keeps every pair).
 * `start`/`end` bound the function's event slice. */
static bool br_pair_same_block(br_solver_t *solver, size_t start, size_t end) {
    size_t idx = start;
    while (idx < end) {
        size_t last = idx;
        while (last + 1 < end && solver->events[last + 1].block == solver->events[idx].block) {
            last++;
        }
        for (size_t left = idx; left <= last; left++) {
            for (size_t right = left + 1; right <= last; right++) {
                const cg_borrow_event_t *first = &solver->events[left];
                const cg_borrow_event_t *second = &solver->events[right];
                /* The statement order is exact within a block: the pair
                 * overlaps when the earlier borrow's variable is still
                 * usable at the later access (the non-lexical termination
                 * test; the lexical model always keeps the pair). */
                if (br_conflicting_pair(first, second) &&
                    br_variable_live_at(solver, first->function, first->variable, first->block,
                                        second->stmt_index) &&
                    !br_add_conflict(solver, CG_BORROW_OVERLAP_PROVEN, first, second)) {
                    return false;
                }
            }
        }
        idx = last + 1;
    }
    return true;
}

/* The reachability closure of `block` from the per-function cache, or NULL
 * on allocation failure (`failed` records it). */
static bool *br_reach_cached(bool **reach_cache, const cg_cfg_t *cfg, size_t block, bool *failed) {
    if (block >= cfg->block_count) {
        /* Defensive: events are recorded on reachable blocks only. */
        *failed = true;
        return NULL;
    }
    if (reach_cache[block] == NULL) {
        reach_cache[block] = br_reachable_from(cfg, block);
        if (reach_cache[block] == NULL) {
            *failed = true;
            return NULL;
        }
    }
    return reach_cache[block];
}

/* True when a cross-block pair may overlap: the lexical model keeps the
 * pair when some path visits both blocks (either direction — a may-overlap);
 * the non-lexical model keeps it only when a visit order permits the two
 * borrows to be simultaneously live — forward reachability with the first
 * borrow's variable usable at or after the second access, or backward
 * reachability with the symmetric condition for the second borrow's
 * variable. The reachability closures are cached per block. */
static bool br_cross_pair_live(const br_solver_t *solver, const cg_borrow_event_t *first,
                               const cg_borrow_event_t *second, bool forward_visit,
                               bool backward_visit) {
    if (solver->lifetimes == NULL) {
        return forward_visit || backward_visit;
    }
    if (forward_visit && br_variable_live_at(solver, first->function, first->variable,
                                             second->block, second->stmt_index)) {
        return true;
    }
    return backward_visit && br_variable_live_at(solver, second->function, second->variable,
                                                 first->block, first->stmt_index);
}

/* Cross-block pairs: two events in different blocks are paired per
 * br_cross_pair_live. */
static bool br_pair_cross_block(br_solver_t *solver, const cg_cfg_t *cfg, size_t start,
                                size_t end) {
    bool **reach_cache =
        (bool **)calloc(cfg->block_count > 0 ? cfg->block_count : 1, sizeof(*reach_cache));
    if (reach_cache == NULL) {
        solver->oom = true;
        return false;
    }
    bool solved = true;
    for (size_t left = start; left < end && solved; left++) {
        const cg_borrow_event_t *first = &solver->events[left];
        for (size_t right = left + 1; right < end; right++) {
            const cg_borrow_event_t *second = &solver->events[right];
            if (second->block == first->block || !br_conflicting_pair(first, second)) {
                continue;
            }
            bool failed = false;
            bool *forward = br_reach_cached(reach_cache, cfg, first->block, &failed);
            if (forward == NULL) {
                solver->oom = true;
                solved = false;
                break;
            }
            bool *backward = br_reach_cached(reach_cache, cfg, second->block, &failed);
            if (backward == NULL) {
                solver->oom = true;
                solved = false;
                break;
            }
            if (br_cross_pair_live(solver, first, second, forward[second->block],
                                   backward[first->block])) {
                solved = br_add_conflict(solver, CG_BORROW_OVERLAP_POTENTIAL, first, second);
            }
        }
    }
    for (size_t block = 0; block < cfg->block_count; block++) {
        free(reach_cache[block]);
    }
    free((void *)reach_cache);
    return solved;
}

/* --- Per-function driver --- */

static bool br_scan_function(br_solver_t *solver, size_t function) {
    const cg_cfg_t *cfg = solver->own->cfgs[function];
    if (cfg == NULL) {
        return true;
    }
    bool *reachable = (bool *)calloc(cfg->block_count, sizeof(*reachable));
    if (reachable == NULL) {
        solver->oom = true;
        return false;
    }
    br_mark_reachable(cfg, reachable);
    size_t start = solver->event_count;
    for (size_t block = 0; block < cfg->block_count; block++) {
        if (!reachable[block]) {
            continue;
        }
        br_walk_t walk = {solver, function, block, 0};
        const cg_cfg_block_t *blk = &cfg->blocks[block];
        for (size_t stmt = 0; stmt < blk->stmt_count; stmt++) {
            walk.stmt_index = stmt;
            if (!br_walk_stmt(&walk, stmt, blk->stmts[stmt])) {
                free(reachable);
                return false;
            }
        }
    }
    free(reachable);
    size_t end = solver->event_count;
    return br_pair_same_block(solver, start, end) && br_pair_cross_block(solver, cfg, start, end);
}

/* --- Public API: solve --- */

cg_borrow_solution_t *cg_borrow_solve(const cg_own_solution_t *ownership) {
    return cg_borrow_solve_with_lifetimes(ownership, NULL);
}

cg_borrow_solution_t *cg_borrow_solve_with_lifetimes(const cg_own_solution_t *ownership,
                                                     const cg_lifetime_solution_t *lifetimes) {
    if (ownership == NULL || ownership->points_to == NULL) {
        return NULL;
    }
    if (lifetimes != NULL && lifetimes->ownership != ownership) {
        return NULL;
    }
    br_solver_t solver;
    memset(&solver, 0, sizeof(solver));
    solver.own = ownership;
    solver.lifetimes = lifetimes;
    solver.resource_count = ownership->resources != NULL ? ownership->resources->resource_count : 0;

    if (!br_build_object_map(&solver)) {
        free(solver.object_resource);
        return NULL;
    }
    for (size_t function = 0; function < ownership->cfg_count && !solver.oom; function++) {
        if (!br_scan_function(&solver, function)) {
            solver.oom = true;
        }
    }
    if (solver.oom) {
        free(solver.object_resource);
        free(solver.events);
        free(solver.conflicts);
        return NULL;
    }

    cg_borrow_solution_t *solution = (cg_borrow_solution_t *)calloc(1, sizeof(*solution));
    if (solution == NULL) {
        free(solver.object_resource);
        free(solver.events);
        free(solver.conflicts);
        return NULL;
    }
    solution->ownership = ownership;
    solution->events = solver.events;
    solution->event_count = solver.event_count;
    solution->conflicts = solver.conflicts;
    solution->conflict_count = solver.conflict_count;
    free(solver.object_resource);
    return solution;
}

void cg_borrow_solution_free(cg_borrow_solution_t *solution) {
    if (solution == NULL) {
        return;
    }
    free(solution->events);
    solution->events = NULL;
    solution->event_count = 0;
    free(solution->conflicts);
    solution->conflicts = NULL;
    solution->conflict_count = 0;
    free(solution);
}

size_t cg_borrow_event_count(const cg_borrow_solution_t *solution) {
    return solution != NULL ? solution->event_count : 0;
}

const cg_borrow_event_t *cg_borrow_event_at(const cg_borrow_solution_t *solution, size_t index) {
    if (solution == NULL || solution->events == NULL || index >= solution->event_count) {
        return NULL;
    }
    return &solution->events[index];
}

size_t cg_borrow_conflict_count(const cg_borrow_solution_t *solution) {
    return solution != NULL ? solution->conflict_count : 0;
}

const cg_borrow_conflict_t *cg_borrow_conflict_at(const cg_borrow_solution_t *solution,
                                                  size_t index) {
    if (solution == NULL || solution->conflicts == NULL || index >= solution->conflict_count) {
        return NULL;
    }
    return &solution->conflicts[index];
}

/* --- Public API: policy-gated scan --- */

/* True when two spans begin at the same source location. */
static bool br_span_equal(cg_ir_span_t left, cg_ir_span_t right) {
    const char *file_left = left.begin.file;
    const char *file_right = right.begin.file;
    bool same_file =
        (file_left == NULL) == (file_right == NULL) &&
        (file_left == NULL || file_right == NULL || strcmp(file_left, file_right) == 0);
    return same_file && left.begin.line == right.begin.line &&
           left.begin.column == right.begin.column;
}

/* True when two findings are identical — the deduplication key: kind,
 * confidence, category, resource, program location, both source locations,
 * and the involved expression. */
static bool br_finding_equal(const cg_diag_finding_t *left, const cg_diag_finding_t *right) {
    if (left->kind != right->kind || left->confidence != right->confidence ||
        left->category != right->category || left->resource != right->resource ||
        left->function != right->function || left->block != right->block) {
        return false;
    }
    if (!br_span_equal(left->location, right->location)) {
        return false;
    }
    if (left->has_related != right->has_related) {
        return false;
    }
    if (left->has_related && !br_span_equal(left->related, right->related)) {
        return false;
    }
    if (left->expression == NULL || right->expression == NULL) {
        return left->expression == right->expression;
    }
    return strcmp(left->expression, right->expression) == 0;
}

/* The scanner context. */
typedef struct br_scanner {
    cg_diag_finding_t *findings;
    size_t finding_count;
    size_t finding_capacity;
    bool oom;
} br_scanner_t;

static bool br_emit(br_scanner_t *scanner, const cg_diag_finding_t *finding) {
    for (size_t idx = 0; idx < scanner->finding_count; idx++) {
        if (br_finding_equal(&scanner->findings[idx], finding)) {
            return true;
        }
    }
    if (scanner->finding_count == scanner->finding_capacity) {
        size_t capacity = scanner->finding_capacity == 0 ? 8 : scanner->finding_capacity * 2;
        cg_diag_finding_t *grown =
            (cg_diag_finding_t *)realloc(scanner->findings, capacity * sizeof(*grown));
        if (grown == NULL) {
            scanner->oom = true;
            return false;
        }
        scanner->findings = grown;
        scanner->finding_capacity = capacity;
    }
    scanner->findings[scanner->finding_count++] = *finding;
    return true;
}

/* True when `policy` reports the overlap tier. */
static bool br_policy_reports(cg_borrow_policy_t policy, cg_borrow_overlap_t overlap) {
    if (policy == CG_BORROW_POLICY_INFERENCE) {
        return false;
    }
    if (policy == CG_BORROW_POLICY_CHECKED) {
        return overlap == CG_BORROW_OVERLAP_PROVEN;
    }
    return true;
}

cg_diag_report_t *cg_borrow_scan(const cg_borrow_solution_t *borrows, cg_borrow_policy_t policy) {
    if (borrows == NULL ||
        (policy != CG_BORROW_POLICY_INFERENCE && policy != CG_BORROW_POLICY_CHECKED &&
         policy != CG_BORROW_POLICY_STRICT)) {
        return NULL;
    }
    cg_diag_report_t *report = (cg_diag_report_t *)calloc(1, sizeof(*report));
    if (report == NULL) {
        return NULL;
    }
    report->ownership = borrows->ownership;
    if (policy == CG_BORROW_POLICY_INFERENCE) {
        /* Inference reconstructs the facts without policy reporting. */
        return report;
    }

    br_scanner_t scanner;
    memset(&scanner, 0, sizeof(scanner));
    for (size_t idx = 0; idx < borrows->conflict_count && !scanner.oom; idx++) {
        const cg_borrow_conflict_t *conflict = &borrows->conflicts[idx];
        if (!br_policy_reports(policy, conflict->overlap)) {
            continue;
        }
        if (conflict->first >= borrows->event_count || conflict->second >= borrows->event_count ||
            borrows->events == NULL) {
            continue;
        }
        const cg_borrow_event_t *second = &borrows->events[conflict->second];
        const cg_borrow_event_t *first = &borrows->events[conflict->first];
        cg_diag_finding_t finding;
        memset(&finding, 0, sizeof(finding));
        finding.kind = CG_DIAG_CONFLICTING_BORROW;
        finding.severity = CG_DIAG_SEVERITY_WARNING;
        finding.confidence =
            conflict->overlap == CG_BORROW_OVERLAP_PROVEN ? CG_DIAG_PROVEN : CG_DIAG_POTENTIAL;
        finding.category = CG_DIAG_CATEGORY_OWNERSHIP;
        finding.resource = conflict->resource;
        finding.function = second->function;
        finding.block = second->block;
        finding.location = second->site;
        finding.has_related = true;
        finding.related = first->site;
        finding.expression = second->variable != NULL ? second->variable->name : NULL;
        if (!br_emit(&scanner, &finding)) {
            scanner.oom = true;
        }
    }
    if (scanner.oom) {
        free(scanner.findings);
        cg_diag_report_free(report);
        return NULL;
    }
    report->findings = scanner.findings;
    report->finding_count = scanner.finding_count;
    return report;
}