#include "cguard/ownership.h"

#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/ir.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Ownership inference over CFG paths (see cguard/ownership.h).
 *
 * A forward worklist computes, per function block and resource, the path
 * facts behind the resource's lifecycle state: allocation liveness, and
 * release/replacement with may (some path) and all-paths dimensions kept
 * apart. A block's entry merges its predecessors' facts — OR for the
 * may-dimensions, AND for the all-paths ones — so a release on one branch
 * does not collapse into a release on every path. A skipped release survives
 * the merge because every predecessor chain reaches the CFG entry, whose
 * facts carry no release before it; a loop back edge therefore cannot
 * launder the skipped path's release into a definite one.
 *
 * The block transfer walks the block's statements for modeled allocation
 * calls (marking their resource allocated) and applies the points-to
 * solution's resolved effects for the block (free and realloc replacement
 * facts, each carrying the resolving function/block as its program
 * location). Effects never re-resolve objects here: the points-to layer
 * already resolved each operation against the running state.
 *
 * Pointer assignment is not ownership transfer: the transfer never marks a
 * resource moved from a plain assignment; the modeled transfer is the
 * realloc replacement effect.
 *
 * Iteration safety: the fact lattice is finite and every dimension is
 * monotone under the merge and transfer, so the fixed point is unique and
 * runs are deterministic; facts are plain zero-initialized storage.
 */

typedef struct cg_own_solver {
    cg_own_solution_t *solution;
    const cg_resource_solution_t *resources;
    const cg_pt_flow_solution_t *points_to;
    size_t resource_count;
    /* [cfg_count + 1] flat block offsets (function order). */
    size_t *block_offsets;
    size_t total_blocks;
    /* [total_blocks] function owning each flat block. */
    size_t *block_function;
    /* Predecessor CSR over flat block indices: [total_blocks + 1] offsets. */
    size_t *pred_offsets;
    size_t *pred_items;
    /* Effect CSR over flat blocks: [total_blocks + 1] offsets into
     * effect_items (effect indices, in effect order). */
    size_t *effect_offsets;
    size_t *effect_items;
    /* Object node -> resource index (CG_PT_NO_INDEX otherwise). */
    size_t *object_resource;
    /* Reused scratch: the merged block entry and the candidate block exit. */
    cg_own_facts_t *in_facts;
    cg_own_facts_t *out_facts;
    /* FIFO worklist of flat blocks. */
    size_t *queue;
    size_t queue_head;
    size_t queue_count;
    size_t queue_capacity;
    bool *in_queue;
    bool oom;
} cg_own_solver_t;

/* --- Fact helpers --- */

/* The path-fact lattice join (see cguard/ownership.h): the may-dimensions
 * accumulate with OR (least upper bound), the all-paths dimensions with AND
 * — the meet in the Boolean order, so the merged point asserts a definite
 * property only when every incoming path does. Commutative, associative,
 * idempotent; all-false facts are the bottom. */
void cg_own_facts_join(cg_own_facts_t *dst, const cg_own_facts_t *src) {
    dst->allocated = dst->allocated || src->allocated;
    dst->released = dst->released || src->released;
    dst->moved = dst->moved || src->moved;
    dst->released_all = dst->released_all && src->released_all;
    dst->moved_all = dst->moved_all && src->moved_all;
}

static cg_own_lifecycle_t cg_own_lifecycle_of(const cg_own_facts_t *facts) {
    if (!facts->allocated) {
        return CG_OWN_LIFECYCLE_UNALLOCATED;
    }
    if (facts->released_all) {
        return CG_OWN_LIFECYCLE_FREED;
    }
    if (facts->released) {
        return CG_OWN_LIFECYCLE_POSSIBLY_FREED;
    }
    if (facts->moved_all) {
        return CG_OWN_LIFECYCLE_MOVED;
    }
    if (facts->moved) {
        return CG_OWN_LIFECYCLE_POSSIBLY_MOVED;
    }
    return CG_OWN_LIFECYCLE_LIVE;
}

/* --- Setup --- */

static bool cg_own_alloc_index_map(cg_own_solver_t *solver) {
    /* Block offsets and the flat-block-to-function map. */
    size_t offset = 0;
    solver->block_offsets =
        (size_t *)calloc(solver->solution->cfg_count + 1, sizeof(*solver->block_offsets));
    if (solver->block_offsets == NULL) {
        solver->oom = true;
        return false;
    }
    for (size_t idx = 0; idx < solver->solution->cfg_count; idx++) {
        solver->block_offsets[idx] = offset;
        offset +=
            solver->solution->cfgs[idx] != NULL ? solver->solution->cfgs[idx]->block_count : 0;
    }
    solver->block_offsets[solver->solution->cfg_count] = offset;
    solver->total_blocks = offset;
    if (solver->total_blocks > 0) {
        solver->block_function =
            (size_t *)calloc(solver->total_blocks, sizeof(*solver->block_function));
        if (solver->block_function == NULL) {
            solver->oom = true;
            return false;
        }
        for (size_t idx = 0; idx < solver->solution->cfg_count; idx++) {
            const cg_cfg_t *cfg = solver->solution->cfgs[idx];
            if (cfg == NULL) {
                continue;
            }
            for (size_t block = 0; block < cfg->block_count; block++) {
                solver->block_function[solver->block_offsets[idx] + block] = idx;
            }
        }
    }
    return true;
}

static bool cg_own_build_object_map(cg_own_solver_t *solver) {
    size_t node_count = solver->points_to->base.node_count;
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
        const cg_resource_t *resource = cg_resource_at(solver->solution->resources, idx);
        if (resource != NULL && resource->object_node < node_count) {
            solver->object_resource[resource->object_node] = idx;
        }
    }
    return true;
}

/* The function whose CFG was built from `function`, or CG_PT_NO_INDEX. */
static size_t cg_own_find_function(const cg_own_solver_t *solver,
                                   const cg_ir_function_t *function) {
    if (function == NULL) {
        return CG_PT_NO_INDEX;
    }
    for (size_t idx = 0; idx < solver->solution->cfg_count; idx++) {
        const cg_cfg_t *cfg = solver->solution->cfgs[idx];
        if (cfg != NULL && cfg->function == function) {
            return idx;
        }
    }
    return CG_PT_NO_INDEX;
}

/* Counts the incoming CFG edges per flat block. */
static bool cg_own_count_preds(cg_own_solver_t *solver, size_t *counts) {
    for (size_t function = 0; function < solver->solution->cfg_count; function++) {
        const cg_cfg_t *cfg = solver->solution->cfgs[function];
        if (cfg == NULL) {
            continue;
        }
        for (size_t block = 0; block < cfg->block_count; block++) {
            for (size_t edge = 0; edge < cfg->blocks[block].edge_count; edge++) {
                size_t target = cfg->blocks[block].edges[edge].target;
                if (target >= cfg->block_count) {
                    solver->oom = true;
                    return false;
                }
                counts[solver->block_offsets[function] + target]++;
            }
        }
    }
    return true;
}

/* Fills the predecessor items from the counts, in edge order
 * (deterministic); `cursor` starts at the offsets. */
static void cg_own_fill_pred_items(cg_own_solver_t *solver, size_t *cursor) {
    for (size_t function = 0; function < solver->solution->cfg_count; function++) {
        const cg_cfg_t *cfg = solver->solution->cfgs[function];
        if (cfg == NULL) {
            continue;
        }
        for (size_t block = 0; block < cfg->block_count; block++) {
            for (size_t edge = 0; edge < cfg->blocks[block].edge_count; edge++) {
                size_t target = cfg->blocks[block].edges[edge].target;
                size_t flat = solver->block_offsets[function] + target;
                solver->pred_items[cursor[flat]++] = solver->block_offsets[function] + block;
            }
        }
    }
}

/* Reverses the CFG edges into predecessor CSR lists over flat block
 * indices. */
static bool cg_own_build_preds(cg_own_solver_t *solver) {
    size_t total = solver->total_blocks;
    solver->pred_offsets = (size_t *)calloc(total + 1, sizeof(*solver->pred_offsets));
    if (solver->pred_offsets == NULL) {
        solver->oom = true;
        return false;
    }
    if (total == 0) {
        return true;
    }
    size_t *counts = (size_t *)calloc(total, sizeof(*counts));
    if (counts == NULL) {
        solver->oom = true;
        return false;
    }
    bool counted = cg_own_count_preds(solver, counts);
    size_t sum = 0;
    for (size_t block = 0; block < total; block++) {
        solver->pred_offsets[block] = sum;
        sum += counts[block];
    }
    solver->pred_offsets[total] = sum;
    free(counts);
    if (!counted) {
        return false;
    }
    if (sum > 0) {
        solver->pred_items = (size_t *)calloc(sum, sizeof(*solver->pred_items));
        if (solver->pred_items == NULL) {
            solver->oom = true;
            return false;
        }
        size_t *cursor = (size_t *)malloc((total + 1) * sizeof(*cursor));
        if (cursor == NULL) {
            solver->oom = true;
            return false;
        }
        memcpy(cursor, solver->pred_offsets, (total + 1) * sizeof(*cursor));
        cg_own_fill_pred_items(solver, cursor);
        free(cursor);
    }
    return true;
}

/* Groups the points-to solution's effects by their program location: the
 * CSR range of a flat block lists the effects resolved in that block. */
static bool cg_own_build_effect_ranges(cg_own_solver_t *solver) {
    const cg_pt_flow_solution_t *points_to = solver->points_to;
    size_t total = solver->total_blocks;
    solver->effect_offsets = (size_t *)calloc(total + 1, sizeof(*solver->effect_offsets));
    if (solver->effect_offsets == NULL) {
        solver->oom = true;
        return false;
    }
    if (total == 0 || points_to->effect_count == 0) {
        return true;
    }
    size_t *counts = (size_t *)calloc(total, sizeof(*counts));
    if (counts == NULL) {
        solver->oom = true;
        return false;
    }
    for (size_t idx = 0; idx < points_to->effect_count; idx++) {
        const cg_pt_effect_t *effect = &points_to->effects[idx];
        size_t function = cg_own_find_function(solver, effect->function);
        const cg_cfg_t *cfg = function != CG_PT_NO_INDEX ? solver->solution->cfgs[function] : NULL;
        /* Effects come from transfers over this module's CFGs, so every
         * effect locates; an unlocatable one is an internal inconsistency. */
        if (cfg == NULL || effect->block >= cfg->block_count) {
            solver->oom = true;
            free(counts);
            return false;
        }
        counts[solver->block_offsets[function] + effect->block]++;
    }
    size_t sum = 0;
    for (size_t block = 0; block < total; block++) {
        solver->effect_offsets[block] = sum;
        sum += counts[block];
    }
    solver->effect_offsets[total] = sum;
    free(counts);
    solver->effect_items = (size_t *)calloc(sum, sizeof(*solver->effect_items));
    if (solver->effect_items == NULL) {
        solver->oom = true;
        return false;
    }
    size_t *cursor = (size_t *)malloc((total + 1) * sizeof(*cursor));
    if (cursor == NULL) {
        solver->oom = true;
        return false;
    }
    memcpy(cursor, solver->effect_offsets, (total + 1) * sizeof(*cursor));
    for (size_t idx = 0; idx < points_to->effect_count; idx++) {
        const cg_pt_effect_t *effect = &points_to->effects[idx];
        size_t function = cg_own_find_function(solver, effect->function);
        size_t flat = solver->block_offsets[function] + effect->block;
        solver->effect_items[cursor[flat]++] = idx;
    }
    free(cursor);
    return true;
}

static bool cg_own_alloc_facts(cg_own_solver_t *solver) {
    if (solver->total_blocks == 0 || solver->resource_count == 0) {
        return true;
    }
    size_t blocks = solver->total_blocks;
    size_t resources = solver->resource_count;
    if (blocks > SIZE_MAX / sizeof(*solver->solution->facts) / resources) {
        solver->oom = true;
        return false;
    }
    solver->solution->facts =
        (cg_own_facts_t *)calloc(blocks * resources, sizeof(*solver->solution->facts));
    if (solver->solution->facts == NULL) {
        solver->oom = true;
        return false;
    }
    /* Scratch states stay valid even without blocks to transfer. */
    solver->in_facts = (cg_own_facts_t *)calloc(resources, sizeof(*solver->in_facts));
    solver->out_facts = (cg_own_facts_t *)calloc(resources, sizeof(*solver->out_facts));
    solver->in_queue = (bool *)calloc(blocks, sizeof(*solver->in_queue));
    if (solver->in_facts == NULL || solver->out_facts == NULL || solver->in_queue == NULL) {
        solver->oom = true;
        return false;
    }
    return true;
}

/* --- Statement walk: allocation sites --- */

/* Marks the resource of every allocation call in `expr` into the candidate
 * OUT facts: the points-to layer created a resource exactly for the calls it
 * classified in value position, so a call matching a resource's allocation
 * call marks that resource. The walk mirrors the points-to generation's
 * expression recursion. */
static void cg_own_walk_expr(cg_own_solver_t *solver, const cg_ir_expr_t *expr) {
    if (expr == NULL) {
        return;
    }
    switch (expr->kind) {
    case CG_IR_EXPR_CALL: {
        for (size_t idx = 0; idx < solver->resource_count; idx++) {
            const cg_resource_t *resource = cg_resource_at(solver->solution->resources, idx);
            if (resource != NULL && resource->call == expr) {
                solver->out_facts[idx].allocated = true;
            }
        }
        cg_own_walk_expr(solver, expr->as.call.callee);
        for (size_t arg = 0; arg < expr->as.call.arg_count; arg++) {
            cg_own_walk_expr(solver, expr->as.call.args[arg]);
        }
        return;
    }
    case CG_IR_EXPR_ADDR_OF:
    case CG_IR_EXPR_DEREF:
        cg_own_walk_expr(solver, expr->as.operand);
        return;
    case CG_IR_EXPR_CAST:
        cg_own_walk_expr(solver, expr->as.cast.operand);
        return;
    case CG_IR_EXPR_UNARY:
        cg_own_walk_expr(solver, expr->as.unary.operand);
        return;
    case CG_IR_EXPR_FIELD:
        cg_own_walk_expr(solver, expr->as.field.base);
        return;
    case CG_IR_EXPR_INDEX:
        cg_own_walk_expr(solver, expr->as.index.base);
        cg_own_walk_expr(solver, expr->as.index.index);
        return;
    case CG_IR_EXPR_BINARY:
        cg_own_walk_expr(solver, expr->as.binary.lhs);
        cg_own_walk_expr(solver, expr->as.binary.rhs);
        return;
    default:
        /* Leaves: constants, variable/function references, unknown
         * expressions — no allocation site inside. */
        return;
    }
}

/* Walks one block statement for allocation sites. Structural statements
 * contribute only their condition: bodies, loop steps, and case statements
 * live in separate blocks (the CFG layer places them). */
static void cg_own_walk_stmt(cg_own_solver_t *solver, const cg_ir_stmt_t *stmt) {
    if (stmt == NULL) {
        return;
    }
    switch (stmt->kind) {
    case CG_IR_STMT_DECL:
        if (stmt->as.decl.variable != NULL) {
            cg_own_walk_expr(solver, stmt->as.decl.variable->initializer);
        }
        return;
    case CG_IR_STMT_ASSIGN:
        cg_own_walk_expr(solver, stmt->as.assign.target);
        cg_own_walk_expr(solver, stmt->as.assign.value);
        return;
    case CG_IR_STMT_EXPR:
        cg_own_walk_expr(solver, stmt->as.expr_stmt.expr);
        return;
    case CG_IR_STMT_RETURN:
        cg_own_walk_expr(solver, stmt->as.ret.value);
        return;
    case CG_IR_STMT_IF:
    case CG_IR_STMT_WHILE:
    case CG_IR_STMT_FOR: {
        const cg_ir_expr_t *cond = NULL;
        if (stmt->kind == CG_IR_STMT_IF) {
            cond = stmt->as.if_stmt.cond;
        } else if (stmt->kind == CG_IR_STMT_WHILE) {
            cond = stmt->as.while_stmt.cond;
        } else {
            cond = stmt->as.for_stmt.cond;
        }
        cg_own_walk_expr(solver, cond);
        return;
    }
    case CG_IR_STMT_SWITCH: {
        cg_own_walk_expr(solver, stmt->as.switch_stmt.cond);
        const cg_ir_case_t *cases = stmt->as.switch_stmt.cases;
        for (size_t case_idx = 0; case_idx < stmt->as.switch_stmt.case_count; case_idx++) {
            for (size_t value_idx = 0; value_idx < cases[case_idx].value_count; value_idx++) {
                cg_own_walk_expr(solver, cases[case_idx].values[value_idx]);
            }
        }
        return;
    }
    case CG_IR_STMT_BLOCK: {
        /* The CFG layer flattens blocks; recurse defensively so a misplaced
         * block cannot silently drop an allocation site. */
        for (size_t idx = 0; idx < stmt->as.block.count; idx++) {
            cg_own_walk_stmt(solver, stmt->as.block.stmts[idx]);
        }
        return;
    }
    default:
        /* Empty, jumps, break/continue, and UNKNOWN statements carry no
         * visible allocation at this layer. */
        return;
    }
}

/* --- Block transfer --- */

/* Merges the predecessors' facts into the entry scratch state with the
 * path-fact lattice join. The first predecessor seeds the merge (copy),
 * later ones join; a block without predecessors stays at the bottom. A
 * skipped release survives the merge because every predecessor chain
 * reaches the CFG entry, whose facts carry no release before it. */
static void cg_own_merge_in(cg_own_solver_t *solver, size_t function_index, size_t block) {
    const size_t resources = solver->resource_count;
    memset(solver->in_facts, 0, resources * sizeof(*solver->in_facts));
    size_t flat = solver->block_offsets[function_index] + block;
    bool seeded = false;
    for (size_t idx = solver->pred_offsets[flat]; idx < solver->pred_offsets[flat + 1]; idx++) {
        const cg_own_facts_t *pred = &solver->solution->facts[solver->pred_items[idx] * resources];
        for (size_t res = 0; res < resources; res++) {
            if (!seeded) {
                solver->in_facts[res] = pred[res];
            } else {
                cg_own_facts_join(&solver->in_facts[res], &pred[res]);
            }
        }
        seeded = true;
    }
}

static bool cg_own_enqueue(cg_own_solver_t *solver, size_t flat) {
    if (solver->in_queue[flat]) {
        return true;
    }
    solver->in_queue[flat] = true;
    /* Full means the live items reach the array end; the head offset matters
     * (a queue with head > 0 fills the array before `queue_count` alone
     * reaches the capacity). */
    if (solver->queue_head + solver->queue_count == solver->queue_capacity) {
        if (solver->queue_head > 0) {
            memmove(solver->queue, solver->queue + solver->queue_head,
                    solver->queue_count * sizeof(*solver->queue));
            solver->queue_head = 0;
        } else {
            size_t new_capacity = solver->queue_capacity == 0 ? 16 : solver->queue_capacity * 2;
            size_t *grown = (size_t *)realloc(solver->queue, new_capacity * sizeof(*grown));
            if (grown == NULL) {
                solver->oom = true;
                return false;
            }
            solver->queue = grown;
            solver->queue_capacity = new_capacity;
        }
    }
    solver->queue[solver->queue_head + solver->queue_count] = flat;
    solver->queue_count++;
    return true;
}

/* Applies the block's transfer: entry merge, allocation walk, then the
 * block's resolved effects (a free releases, a replacement moves — both on
 * the may- and all-paths dimensions of the resource they name). Stores the
 * candidate OUT facts when they changed and re-enqueues successors. */
static bool cg_own_transfer(cg_own_solver_t *solver, size_t function_index, size_t block) {
    const size_t resources = solver->resource_count;
    cg_own_merge_in(solver, function_index, block);
    cg_own_facts_t *out = solver->out_facts;
    memcpy(out, solver->in_facts, resources * sizeof(*out));
    const cg_cfg_t *cfg = solver->solution->cfgs[function_index];
    const cg_cfg_block_t *blk = &cfg->blocks[block];
    for (size_t idx = 0; idx < blk->stmt_count; idx++) {
        cg_own_walk_stmt(solver, blk->stmts[idx]);
    }
    size_t flat = solver->block_offsets[function_index] + block;
    for (size_t idx = solver->effect_offsets[flat]; idx < solver->effect_offsets[flat + 1]; idx++) {
        const cg_pt_effect_t *effect = &solver->points_to->effects[solver->effect_items[idx]];
        size_t res = solver->object_resource[effect->object];
        if (res == CG_PT_NO_INDEX) {
            continue;
        }
        if (effect->kind == CG_PT_EFFECT_FREE) {
            out[res].released = true;
            out[res].released_all = true;
        } else {
            out[res].moved = true;
            out[res].moved_all = true;
        }
    }
    cg_own_facts_t *stored = &solver->solution->facts[flat * resources];
    if (memcmp(out, stored, resources * sizeof(*out)) == 0) {
        return true;
    }
    memcpy(stored, out, resources * sizeof(*stored));
    for (size_t idx = 0; idx < blk->edge_count; idx++) {
        if (!cg_own_enqueue(solver,
                            solver->block_offsets[function_index] + blk->edges[idx].target)) {
            return false;
        }
    }
    return true;
}

static bool cg_own_run(cg_own_solver_t *solver) {
    if (solver->resource_count == 0 || solver->total_blocks == 0) {
        return true;
    }
    for (size_t flat = 0; flat < solver->total_blocks; flat++) {
        if (!cg_own_enqueue(solver, flat)) {
            return false;
        }
    }
    while (solver->queue_count > 0) {
        size_t flat = solver->queue[solver->queue_head];
        solver->queue_head++;
        solver->queue_count--;
        if (solver->queue_count == 0) {
            solver->queue_head = 0;
        }
        size_t function_index = solver->block_function[flat];
        size_t block = flat - solver->block_offsets[function_index];
        solver->in_queue[flat] = false;
        if (!cg_own_transfer(solver, function_index, block)) {
            solver->oom = true;
            return false;
        }
    }
    return true;
}

/* --- Transition recording --- */

/* Records one transition per (operation, resource) from the resolved
 * effects: effects are deduplicated by operation and object upstream, so
 * the recorded provenance needs no further deduplication. Effects over
 * non-resource objects record nothing. */
static bool cg_own_record_transitions(cg_own_solver_t *solver) {
    cg_own_solution_t *solution = solver->solution;
    const cg_pt_flow_solution_t *points_to = solver->points_to;
    if (solver->resource_count == 0 || points_to->effect_count == 0) {
        return true;
    }
    size_t *counts = (size_t *)calloc(solver->resource_count, sizeof(*counts));
    if (counts == NULL) {
        solver->oom = true;
        return false;
    }
    for (size_t idx = 0; idx < points_to->effect_count; idx++) {
        const cg_pt_effect_t *effect = &points_to->effects[idx];
        if (effect->object < points_to->base.node_count &&
            solver->object_resource[effect->object] != CG_PT_NO_INDEX) {
            counts[solver->object_resource[effect->object]]++;
        }
    }
    solution->transition_offsets =
        (size_t *)calloc(solver->resource_count + 1, sizeof(*solution->transition_offsets));
    if (solution->transition_offsets == NULL) {
        solver->oom = true;
        free(counts);
        return false;
    }
    size_t total = 0;
    for (size_t idx = 0; idx < solver->resource_count; idx++) {
        solution->transition_offsets[idx] = total;
        total += counts[idx];
    }
    solution->transition_offsets[solver->resource_count] = total;
    free(counts);
    if (total == 0) {
        return true;
    }
    solution->transitions = (cg_own_transition_t *)calloc(total, sizeof(*solution->transitions));
    if (solution->transitions == NULL) {
        solver->oom = true;
        return false;
    }
    size_t *cursor = (size_t *)malloc((solver->resource_count + 1) * sizeof(*cursor));
    if (cursor == NULL) {
        solver->oom = true;
        return false;
    }
    memcpy(cursor, solution->transition_offsets, (solver->resource_count + 1) * sizeof(*cursor));
    for (size_t idx = 0; idx < points_to->effect_count; idx++) {
        const cg_pt_effect_t *effect = &points_to->effects[idx];
        if (effect->object >= points_to->base.node_count) {
            continue;
        }
        size_t res = solver->object_resource[effect->object];
        if (res == CG_PT_NO_INDEX) {
            continue;
        }
        cg_own_transition_t *transition = &solution->transitions[cursor[res]++];
        transition->kind = effect->kind == CG_PT_EFFECT_FREE ? CG_OWN_TRANSITION_RELEASED
                                                             : CG_OWN_TRANSITION_REPLACED;
        transition->operation = effect->call;
        transition->site = effect->site;
        /* Effects resolve in the function/block of their operation; the
         * location lets explanations scope transitions to the queried
         * program point. */
        transition->function = cg_own_find_function(solver, effect->function);
        transition->block = effect->block;
        solution->transition_count++;
    }
    free(cursor);
    return true;
}

static void cg_own_free_solver(cg_own_solver_t *solver) {
    free(solver->block_offsets);
    solver->block_offsets = NULL;
    free(solver->block_function);
    solver->block_function = NULL;
    free(solver->pred_offsets);
    solver->pred_offsets = NULL;
    free(solver->pred_items);
    solver->pred_items = NULL;
    free(solver->effect_offsets);
    solver->effect_offsets = NULL;
    free(solver->effect_items);
    solver->effect_items = NULL;
    free(solver->object_resource);
    solver->object_resource = NULL;
    free(solver->in_facts);
    solver->in_facts = NULL;
    free(solver->out_facts);
    solver->out_facts = NULL;
    free(solver->queue);
    solver->queue = NULL;
    free(solver->in_queue);
    solver->in_queue = NULL;
}

/* --- Public API --- */

cg_own_solution_t *cg_own_solve(const cg_resource_solution_t *resources) {
    if (resources == NULL || resources->points_to == NULL) {
        return NULL;
    }
    cg_own_solution_t *solution = (cg_own_solution_t *)calloc(1, sizeof(*solution));
    if (solution == NULL) {
        return NULL;
    }
    solution->module = resources->module;
    solution->resources = resources;
    solution->points_to = resources->points_to;
    solution->cfgs = resources->points_to->cfgs;
    solution->cfg_count = resources->points_to->cfg_count;

    cg_own_solver_t solver;
    memset(&solver, 0, sizeof(solver));
    solver.solution = solution;
    solver.resources = resources;
    solver.points_to = resources->points_to;
    solver.resource_count = resources->resource_count;

    bool solved = cg_own_alloc_index_map(&solver) && cg_own_build_object_map(&solver) &&
                  cg_own_build_preds(&solver) && cg_own_build_effect_ranges(&solver) &&
                  cg_own_alloc_facts(&solver);
    solved = solved && !solver.oom && cg_own_run(&solver);
    solved = solved && !solver.oom && cg_own_record_transitions(&solver);
    cg_own_free_solver(&solver);
    if (!solved) {
        cg_own_solution_free(solution);
        return NULL;
    }
    solution->converged = true;
    return solution;
}

void cg_own_solution_free(cg_own_solution_t *solution) {
    if (solution == NULL) {
        return;
    }
    free(solution->facts);
    solution->facts = NULL;
    free(solution->transitions);
    solution->transitions = NULL;
    free(solution->transition_offsets);
    solution->transition_offsets = NULL;
    solution->transition_count = 0;
    free(solution);
}

/* --- Queries --- */

/* The facts of a resource at a program point, or NULL for invalid input. */
static const cg_own_facts_t *cg_own_facts_lookup(const cg_own_solution_t *solution,
                                                 size_t resource_index, size_t function,
                                                 size_t block) {
    if (solution == NULL || solution->facts == NULL || solution->resources == NULL ||
        resource_index >= solution->resources->resource_count || function >= solution->cfg_count) {
        return NULL;
    }
    const cg_cfg_t *cfg = solution->cfgs[function];
    if (cfg == NULL || block >= cfg->block_count) {
        return NULL;
    }
    size_t offset = 0;
    for (size_t idx = 0; idx < function; idx++) {
        offset += solution->cfgs[idx] != NULL ? solution->cfgs[idx]->block_count : 0;
    }
    size_t resources = solution->resources->resource_count;
    return &solution->facts[((offset + block) * resources) + resource_index];
}

cg_own_lifecycle_t cg_own_state_at(const cg_own_solution_t *solution, size_t resource_index,
                                   size_t function, size_t block) {
    const cg_own_facts_t *facts = cg_own_facts_lookup(solution, resource_index, function, block);
    return facts != NULL ? cg_own_lifecycle_of(facts) : CG_OWN_LIFECYCLE_UNKNOWN;
}

const cg_own_facts_t *cg_own_facts_at(const cg_own_solution_t *solution, size_t resource_index,
                                      size_t function, size_t block) {
    return cg_own_facts_lookup(solution, resource_index, function, block);
}

size_t cg_own_transition_count(const cg_own_solution_t *solution, size_t resource_index) {
    if (solution == NULL || solution->transition_offsets == NULL ||
        resource_index >= solution->resources->resource_count) {
        return 0;
    }
    return solution->transition_offsets[resource_index + 1] -
           solution->transition_offsets[resource_index];
}

const cg_own_transition_t *cg_own_transition_at(const cg_own_solution_t *solution,
                                                size_t resource_index, size_t position) {
    if (solution == NULL || solution->transitions == NULL ||
        resource_index >= solution->resources->resource_count) {
        return NULL;
    }
    size_t begin = solution->transition_offsets[resource_index];
    if (position >= solution->transition_offsets[resource_index + 1] - begin) {
        return NULL;
    }
    return &solution->transitions[begin + position];
}

/* Counts and collects the variable nodes of `function` whose points-to set
 * at `block` contains the resource's object (node order). */
static size_t cg_own_collect_holders(const cg_own_solution_t *solution,
                                     const cg_resource_t *resource, size_t function, size_t block,
                                     const cg_ir_variable_t **holders, size_t capacity) {
    const cg_cfg_t *cfg = solution->cfgs[function];
    const cg_pt_solution_t *base = &solution->points_to->base;
    size_t found = 0;
    for (size_t idx = 0; idx < base->node_count; idx++) {
        const cg_pt_node_t *node = &base->nodes[idx];
        if (node->kind != CG_PT_NODE_VARIABLE || node->function != cfg->function) {
            continue;
        }
        const cg_pt_set_t *set = cg_pt_flow_points_to_at(solution->points_to, node, block);
        if (set == NULL) {
            continue;
        }
        for (size_t item = 0; item < set->count; item++) {
            if (set->items[item] == resource->object_node) {
                if (holders != NULL && found < capacity) {
                    holders[found] = node->variable;
                }
                found++;
                break;
            }
        }
    }
    return found;
}

size_t cg_own_holder_count(const cg_own_solution_t *solution, size_t resource_index,
                           size_t function, size_t block) {
    if (solution == NULL || solution->cfgs == NULL || function >= solution->cfg_count ||
        solution->cfgs[function] == NULL) {
        return 0;
    }
    const cg_resource_t *resource = cg_resource_at(solution->resources, resource_index);
    if (resource == NULL) {
        return 0;
    }
    return cg_own_collect_holders(solution, resource, function, block, NULL, 0);
}

const cg_ir_variable_t *cg_own_holder_at(const cg_own_solution_t *solution, size_t resource_index,
                                         size_t function, size_t block, size_t position) {
    if (solution == NULL || solution->cfgs == NULL || function >= solution->cfg_count ||
        solution->cfgs[function] == NULL) {
        return NULL;
    }
    const cg_resource_t *resource = cg_resource_at(solution->resources, resource_index);
    if (resource == NULL) {
        return NULL;
    }
    /* Walk the variable nodes in node order and return the holder at
     * `position`; an out-of-range position simply exhausts the walk. */
    const cg_cfg_t *cfg = solution->cfgs[function];
    const cg_pt_solution_t *base = &solution->points_to->base;
    size_t seen = 0;
    for (size_t idx = 0; idx < base->node_count; idx++) {
        const cg_pt_node_t *node = &base->nodes[idx];
        if (node->kind != CG_PT_NODE_VARIABLE || node->function != cfg->function) {
            continue;
        }
        const cg_pt_set_t *set = cg_pt_flow_points_to_at(solution->points_to, node, block);
        if (set == NULL) {
            continue;
        }
        bool holds = false;
        for (size_t item = 0; item < set->count; item++) {
            if (set->items[item] == resource->object_node) {
                holds = true;
                break;
            }
        }
        if (!holds) {
            continue;
        }
        if (seen == position) {
            return node->variable;
        }
        seen++;
    }
    return NULL;
}

/* --- Explanations --- */

/* A growable text buffer for explanation building. */
typedef struct cg_own_buffer {
    char *items;
    size_t count;
    size_t capacity;
    bool oom;
} cg_own_buffer_t;

static bool cg_own_buffer_reserve(cg_own_buffer_t *buffer, size_t needed) {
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

static bool cg_own_buffer_append(cg_own_buffer_t *buffer, const char *text) {
    size_t length = strlen(text);
    if (!cg_own_buffer_reserve(buffer, buffer->count + length + 1)) {
        return false;
    }
    memcpy(buffer->items + buffer->count, text, length + 1);
    buffer->count += length;
    return true;
}

static bool cg_own_buffer_appendf(cg_own_buffer_t *buffer, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int needed = vsnprintf(NULL, 0, format, args);
    va_end(args);
    if (needed < 0 || !cg_own_buffer_reserve(buffer, buffer->count + (size_t)needed + 1)) {
        buffer->oom = true;
        return false;
    }
    va_start(args, format);
    (void)vsnprintf(buffer->items + buffer->count, (size_t)needed + 1, format, args);
    va_end(args);
    buffer->count += (size_t)needed;
    return true;
}

/* Appends a span's source location: "file:line:column" when the span
 * carries a file, else "line N". */
static void cg_own_append_location(cg_own_buffer_t *buffer, cg_ir_span_t span) {
    if (span.begin.file != NULL) {
        (void)cg_own_buffer_appendf(buffer, "%s:%u:%u", span.begin.file, span.begin.line,
                                    span.begin.column);
    } else {
        (void)cg_own_buffer_appendf(buffer, "line %u", span.begin.line);
    }
}

static const char *cg_own_alloc_kind_name(cg_resource_alloc_kind_t kind) {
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

/* The borrowed function name of an operation call, or NULL when the call is
 * not a plain function reference. */
static const char *cg_own_operation_name(const cg_ir_expr_t *call) {
    if (call == NULL || call->kind != CG_IR_EXPR_CALL) {
        return NULL;
    }
    const cg_ir_expr_t *callee = call->as.call.callee;
    if (callee == NULL || callee->kind != CG_IR_EXPR_FUNC_REF) {
        return NULL;
    }
    return callee->as.func_ref.func_name;
}

static void cg_own_append_state(cg_own_buffer_t *buffer, cg_own_lifecycle_t state) {
    switch (state) {
    case CG_OWN_LIFECYCLE_UNALLOCATED:
        (void)cg_own_buffer_append(buffer, " is not allocated on any path reaching this point");
        return;
    case CG_OWN_LIFECYCLE_LIVE:
        (void)cg_own_buffer_append(buffer, " is live");
        return;
    case CG_OWN_LIFECYCLE_POSSIBLY_FREED:
        (void)cg_own_buffer_append(buffer, " is possibly freed");
        return;
    case CG_OWN_LIFECYCLE_FREED:
        (void)cg_own_buffer_append(buffer, " is freed on all paths");
        return;
    case CG_OWN_LIFECYCLE_POSSIBLY_MOVED:
        (void)cg_own_buffer_append(buffer, " is possibly moved");
        return;
    case CG_OWN_LIFECYCLE_MOVED:
        (void)cg_own_buffer_append(buffer, " is moved on all paths");
        return;
    case CG_OWN_LIFECYCLE_UNKNOWN:
        break;
    }
    (void)cg_own_buffer_append(buffer, " is unknown");
}

/* True when `source_block` can reach `target_block` in `cfg` along forward
 * edges (a block reaches itself). An allocation failure keeps the
 * reachability positive so provenance clauses are never silently dropped. */
static bool cg_own_block_reaches(const cg_cfg_t *cfg, size_t source_block, size_t target_block) {
    if (source_block >= cfg->block_count || target_block >= cfg->block_count) {
        return false;
    }
    if (source_block == target_block) {
        return true;
    }
    bool *seen = (bool *)calloc(cfg->block_count, sizeof(*seen));
    if (seen == NULL) {
        return true;
    }
    seen[source_block] = true;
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
    bool reaches = seen[target_block];
    free(seen);
    return reaches;
}

/* Appends the recorded transitions as provenance clauses: what acted on the
 * resource, where, and with what path certainty. A transition is scoped to
 * the queried program point: only operations whose block can reach the
 * point are recorded, so an explanation never names a release or
 * replacement that no path to the point has executed. */
static void cg_own_append_transitions(cg_own_buffer_t *buffer, const cg_own_solution_t *solution,
                                      size_t resource_index, size_t function, size_t block,
                                      const cg_own_facts_t *facts, bool *clause_open) {
    size_t count = cg_own_transition_count(solution, resource_index);
    for (size_t idx = 0; idx < count; idx++) {
        const cg_own_transition_t *transition = cg_own_transition_at(solution, resource_index, idx);
        if (transition == NULL) {
            continue;
        }
        if (transition->function != function || function >= solution->cfg_count) {
            continue;
        }
        const cg_cfg_t *cfg = solution->cfgs[function];
        if (cfg == NULL || transition->block >= cfg->block_count ||
            !cg_own_block_reaches(cfg, transition->block, block)) {
            continue;
        }
        (void)cg_own_buffer_append(buffer, *clause_open ? "; " : ": ");
        *clause_open = true;
        bool released = transition->kind == CG_OWN_TRANSITION_RELEASED;
        const char *name = cg_own_operation_name(transition->operation);
        (void)cg_own_buffer_appendf(buffer, "%s by %s at ", released ? "released" : "replaced",
                                    name != NULL ? name : "operation");
        cg_own_append_location(buffer, transition->site);
        bool on_all = released ? facts->released_all : facts->moved_all;
        (void)cg_own_buffer_appendf(buffer, " on %s paths", on_all ? "all" : "some");
    }
}

/* Appends the alias-aware holder clause: every pointer that may reference
 * the resource at the point. */
static void cg_own_append_holders(cg_own_buffer_t *buffer, const cg_own_solution_t *solution,
                                  size_t resource_index, size_t function, size_t block,
                                  bool *clause_open) {
    size_t count = cg_own_holder_count(solution, resource_index, function, block);
    if (count == 0) {
        return;
    }
    (void)cg_own_buffer_append(buffer, *clause_open ? "; " : ": ");
    *clause_open = true;
    (void)cg_own_buffer_append(buffer, "referenced by ");
    for (size_t idx = 0; idx < count; idx++) {
        const cg_ir_variable_t *holder =
            cg_own_holder_at(solution, resource_index, function, block, idx);
        if (idx > 0) {
            (void)cg_own_buffer_append(buffer, ", ");
        }
        (void)cg_own_buffer_append(buffer,
                                   holder != NULL && holder->name != NULL ? holder->name : "?");
    }
}

char *cg_own_explain(const cg_own_solution_t *solution, size_t resource_index, size_t function,
                     size_t block) {
    const cg_own_facts_t *facts = cg_own_facts_lookup(solution, resource_index, function, block);
    if (facts == NULL) {
        return NULL;
    }
    const cg_resource_t *resource = cg_resource_at(solution->resources, resource_index);
    if (resource == NULL) {
        return NULL;
    }
    cg_own_buffer_t buffer;
    memset(&buffer, 0, sizeof(buffer));
    (void)cg_own_buffer_appendf(&buffer, "Resource %zu (%s at ", resource->index,
                                cg_own_alloc_kind_name(resource->alloc_kind));
    cg_own_append_location(&buffer, resource->site);
    (void)cg_own_buffer_append(&buffer, ")");
    cg_own_append_state(&buffer, cg_own_lifecycle_of(facts));
    bool clause_open = false;
    cg_own_append_transitions(&buffer, solution, resource_index, function, block, facts,
                              &clause_open);
    cg_own_append_holders(&buffer, solution, resource_index, function, block, &clause_open);
    (void)cg_own_buffer_append(&buffer, ".");
    if (buffer.oom) {
        free(buffer.items);
        return NULL;
    }
    return buffer.items;
}