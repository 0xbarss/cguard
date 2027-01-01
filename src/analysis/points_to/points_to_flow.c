#include "cguard/analysis.h"

#include "points_to_internal.h"

#include "cguard/cfg.h"
#include "cguard/contracts.h"
#include "cguard/ir.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * Flow-sensitive points-to analysis over per-function CFGs.
 *
 * Constraint generation is shared with the flow-insensitive engine (see
 * points_to_build.c); the difference is the solve. Each CFG block carries an
 * OUT state (a points-to set per node). A block's IN state merges its
 * predecessors' OUT states (union); its OUT state applies the block's
 * statements' constraints in order with assignment-kill semantics (`p = v`
 * replaces pts(p)), so reassignments on different paths stay separated and a
 * load only sees stores that precede it on the paths reaching it. A block
 * worklist iterates to a least fixed point; the lattice is finite and the
 * transfer monotone, so the fixed point is unique and runs are deterministic.
 *
 * Structural statements contribute only their condition/initializer
 * constraints to their own block — branch bodies, loop bodies, for steps, and
 * switch cases live in separate blocks (the CFG layer places them), so every
 * pointer operation is generated exactly once.
 *
 * Modeled pointer operations (free, realloc replacement) are recorded as
 * events during generation and resolved during the transfer: the running
 * state at an event's position gives the objects it may have acted upon,
 * recorded as monotonically accumulating effects on the solution (see
 * cg_pt_effect_t). Effects do not feed the points-to lattice, so they leave
 * the fixed point untouched.
 *
 * Scope: each function is analyzed in isolation. Abstract objects shared
 * across functions (string-literal globals, the unknown object) carry
 * per-function state: a function's stores into a shared object are not
 * propagated to other functions. That is sound within the documented
 * no-interprocedural-flow boundary (parameters start empty, so no function
 * receives another's pointers), and the flow-insensitive solution (cg_pt_solve)
 * remains the module-wide conservative view; cross-function propagation
 * arrives with interprocedural summaries.
 *
 * Iteration safety: the node array never reallocs while solving (field-slot
 * capacity is reserved up front, as in points_to.c); state slot arrays are
 * sized to the reserved bound because field slots appear while solving; set
 * item arrays are re-read through their set pointer after every growth.
 */

/* Per-function solve state: the borrowed CFG, CSR predecessor lists over
 * flat block indices, each block's constraint range in the flat constraint
 * list, and each block's range in the builder's modeled-operation events. */
typedef struct cg_pt_flow_function {
    const cg_cfg_t *cfg;
    /* Borrowed function the CFG was built from (NULL without a CFG); the
     * program location effects resolved in this function carry it. */
    const cg_ir_function_t *function;
    /* Offset of this function's blocks in the flat block indexing. */
    size_t block_offset;
    /* [block_count + 1] offsets into pred_items. */
    size_t *pred_offsets;
    size_t *pred_items;
    /* [block_count + 1] offsets into the solution's constraint list. */
    size_t *constraint_offsets;
    /* [block_count + 1] offsets into the builder's event list. */
    size_t *event_offsets;
} cg_pt_flow_function_t;

/* One recorded (event, object) pair: the deduplication key for effects. */
typedef struct cg_pt_effect_key {
    size_t event;
    size_t object;
} cg_pt_effect_key_t;

typedef struct cg_pt_flow_solver {
    cg_pt_flow_solution_t *solution;
    cg_pt_builder_t *builder;
    cg_pt_flow_function_t *functions;
    /* Element count `functions` was allocated for (the validated function
     * count; the allocation holds one entry more). */
    size_t functions_capacity;
    size_t total_blocks;
    /* Sets allocated per state: the node count at setup plus the reserved
     * field-slot capacity (field slots appear while solving). */
    size_t slot_count;
    /* Reused scratch states: block entry, candidate block exit, the current
     * value contribution, and a modeled operation's contribution. */
    cg_pt_set_t *in_state;
    cg_pt_set_t *out_state;
    cg_pt_set_t *value_scratch;
    cg_pt_set_t *event_scratch;
    /* Effect deduplication keys, grown in lockstep with the solution's
     * effect list (one capacity counter covers both). */
    cg_pt_effect_key_t *effect_keys;
    size_t effect_key_count;
    size_t effect_capacity;
    /* FIFO worklist of (function, block) pairs. */
    size_t *queue_function;
    size_t *queue_block;
    size_t queue_head;
    size_t queue_count;
    size_t queue_capacity;
    bool *in_queue;
    bool oom;
} cg_pt_flow_solver_t;

/* --- Points-to set helpers --- */

static bool cg_pt_flow_set_reserve(cg_pt_set_t *set, size_t needed) {
    if (needed <= set->capacity) {
        return true;
    }
    size_t new_capacity = set->capacity == 0 ? 4 : set->capacity;
    while (new_capacity < needed) {
        if (new_capacity > SIZE_MAX / 2) {
            return false;
        }
        new_capacity *= 2;
    }
    if (needed > SIZE_MAX / sizeof(*set->items)) {
        return false;
    }
    size_t *grown = (size_t *)realloc(set->items, new_capacity * sizeof(*grown));
    if (grown == NULL) {
        return false;
    }
    set->items = grown;
    set->capacity = new_capacity;
    return true;
}

static bool cg_pt_flow_set_add(cg_pt_set_t *set, size_t value) {
    for (size_t idx = 0; idx < set->count; idx++) {
        if (set->items[idx] == value) {
            return true;
        }
    }
    if (!cg_pt_flow_set_reserve(set, set->count + 1)) {
        return false;
    }
    set->items[set->count++] = value;
    return true;
}

/* Unions `src` into `dst` (the block-entry merge). */
static bool cg_pt_flow_set_add_all(cg_pt_set_t *dst, const cg_pt_set_t *src) {
    for (size_t idx = 0; idx < src->count; idx++) {
        if (!cg_pt_flow_set_add(dst, src->items[idx])) {
            return false;
        }
    }
    return true;
}

/* Replaces `dst` with `src` (assignment kill and stored-OUT update). */
static bool cg_pt_flow_set_copy(cg_pt_set_t *dst, const cg_pt_set_t *src) {
    if ((dst->count != src->count || dst->capacity < src->count) &&
        !cg_pt_flow_set_reserve(dst, src->count)) {
        return false;
    }
    if (src->count > 0) {
        /* Items may be NULL only when the set is empty; memcpy of NULL is
         * undefined even at size 0. */
        memcpy(dst->items, src->items, src->count * sizeof(*dst->items));
    }
    dst->count = src->count;
    return true;
}

static bool cg_pt_flow_set_equal(const cg_pt_set_t *left, const cg_pt_set_t *right) {
    if (left->count != right->count) {
        return false;
    }
    for (size_t idx = 0; idx < left->count; idx++) {
        if (left->items[idx] != right->items[idx]) {
            return false;
        }
    }
    return true;
}

static void cg_pt_flow_set_clear(cg_pt_set_t *set) {
    /* Items stay allocated for reuse; the set is empty. */
    set->count = 0;
}

static void cg_pt_flow_set_free(cg_pt_set_t *set) {
    free(set->items);
    set->items = NULL;
    set->count = 0;
    set->capacity = 0;
}

/* --- Constraint generation over CFG blocks --- */

/* The condition of a structural statement; NULL for everything else. */
static const cg_ir_expr_t *cg_pt_flow_stmt_cond(const cg_ir_stmt_t *stmt) {
    switch (stmt->kind) {
    case CG_IR_STMT_IF:
        return stmt->as.if_stmt.cond;
    case CG_IR_STMT_WHILE:
        return stmt->as.while_stmt.cond;
    case CG_IR_STMT_FOR:
        return stmt->as.for_stmt.cond;
    default:
        return NULL;
    }
}

/* Collects the address-taken storage inside a switch's case values (the
 * case statements themselves live in separate blocks). */
static bool cg_pt_flow_collect_case_values(cg_pt_scan_t *scan, const cg_ir_stmt_t *stmt) {
    const cg_ir_case_t *cases = stmt->as.switch_stmt.cases;
    for (size_t case_idx = 0; case_idx < stmt->as.switch_stmt.case_count && !scan->builder->oom;
         case_idx++) {
        for (size_t value_idx = 0; value_idx < cases[case_idx].value_count && !scan->builder->oom;
             value_idx++) {
            if (!cg_pt_collect_expr(scan, cases[case_idx].values[value_idx])) {
                return false;
            }
        }
    }
    return !scan->builder->oom;
}

static bool cg_pt_flow_emit_block_stmt(cg_pt_scan_t *scan, const cg_ir_stmt_t *stmt) {
    if (stmt == NULL) {
        return true;
    }
    switch (stmt->kind) {
    case CG_IR_STMT_DECL:
        return stmt->as.decl.variable != NULL && cg_pt_emit_decl(scan, stmt->as.decl.variable);
    case CG_IR_STMT_ASSIGN: {
        if (stmt->as.assign.target == NULL || stmt->as.assign.value == NULL) {
            return true;
        }
        /* Collect (recording modeled operations) before emitting the
         * statement's constraints: the operations apply to the state its
         * assignments have not yet replaced. */
        if (!cg_pt_collect_expr(scan, stmt->as.assign.target) ||
            !cg_pt_collect_expr(scan, stmt->as.assign.value)) {
            return false;
        }
        return cg_pt_emit_assign(scan, stmt->as.assign.target, stmt->as.assign.value, stmt->span);
    }
    case CG_IR_STMT_EXPR:
        return cg_pt_collect_expr(scan, stmt->as.expr_stmt.expr);
    case CG_IR_STMT_RETURN:
        return cg_pt_collect_expr(scan, stmt->as.ret.value);
    case CG_IR_STMT_IF:
    case CG_IR_STMT_WHILE:
    case CG_IR_STMT_FOR:
        /* Structural statements contribute only their condition: bodies,
         * steps, and initialization live in separate blocks. */
        return cg_pt_collect_expr(scan, cg_pt_flow_stmt_cond(stmt));
    case CG_IR_STMT_SWITCH:
        return cg_pt_collect_expr(scan, stmt->as.switch_stmt.cond) &&
               cg_pt_flow_collect_case_values(scan, stmt);
    case CG_IR_STMT_BLOCK: {
        /* The CFG layer flattens blocks; recurse defensively so a misplaced
         * block cannot silently drop pointer operations. */
        cg_ir_stmt_t *const *stmts = stmt->as.block.stmts;
        for (size_t idx = 0; idx < stmt->as.block.count && !scan->builder->oom; idx++) {
            if (!cg_pt_flow_emit_block_stmt(scan, stmts[idx])) {
                return false;
            }
        }
        return !scan->builder->oom;
    }
    default:
        /* Empty, jumps, break/continue, and UNKNOWN statements carry no
         * visible pointer operations at this layer (documented). */
        return true;
    }
}

static bool cg_pt_flow_generate(cg_pt_flow_solver_t *solver, size_t function_index) {
    cg_pt_flow_solution_t *solution = solver->solution;
    cg_pt_flow_function_t *flow_func = &solver->functions[function_index];
    cg_ir_function_t *function = cg_ir_module_function_at(solution->base.module, function_index);
    if (function == NULL) {
        solver->oom = true;
        return false;
    }
    if (!cg_pt_create_variables(solver->builder, function)) {
        return false;
    }
    const cg_cfg_t *cfg = flow_func->cfg;
    size_t block_count = cfg != NULL ? cfg->block_count : 0;
    flow_func->constraint_offsets =
        (size_t *)calloc(block_count + 1, sizeof(*flow_func->constraint_offsets));
    if (flow_func->constraint_offsets == NULL) {
        solver->oom = true;
        return false;
    }
    flow_func->event_offsets = (size_t *)calloc(block_count + 1, sizeof(*flow_func->event_offsets));
    if (flow_func->event_offsets == NULL) {
        solver->oom = true;
        return false;
    }
    if (cfg == NULL) {
        return true;
    }
    cg_pt_scan_t scan;
    memset(&scan, 0, sizeof(scan));
    scan.builder = solver->builder;
    scan.function = function;
    flow_func->constraint_offsets[0] = solution->base.constraint_count;
    flow_func->event_offsets[0] = solver->builder->event_count;
    for (size_t block = 0; block < block_count && !solver->builder->oom; block++) {
        cg_ir_stmt_t *const *stmts = cfg->blocks[block].stmts;
        for (size_t idx = 0; idx < cfg->blocks[block].stmt_count && !solver->builder->oom; idx++) {
            if (!cg_pt_flow_emit_block_stmt(&scan, stmts[idx])) {
                return false;
            }
        }
        flow_func->constraint_offsets[block + 1] = solution->base.constraint_count;
        flow_func->event_offsets[block + 1] = solver->builder->event_count;
    }
    return !solver->builder->oom;
}

/* --- Predecessor lists (reverse CFG edges) --- */

static bool cg_pt_flow_build_preds(cg_pt_flow_solver_t *solver, size_t function_index) {
    cg_pt_flow_function_t *flow_func = &solver->functions[function_index];
    const cg_cfg_t *cfg = flow_func->cfg;
    size_t block_count = cfg != NULL ? cfg->block_count : 0;
    flow_func->pred_offsets = (size_t *)calloc(block_count + 1, sizeof(*flow_func->pred_offsets));
    if (flow_func->pred_offsets == NULL) {
        solver->oom = true;
        return false;
    }
    if (cfg == NULL) {
        return true;
    }
    size_t *counts = (size_t *)calloc(block_count, sizeof(*counts));
    if (counts == NULL && block_count > 0) {
        solver->oom = true;
        return false;
    }
    for (size_t block = 0; block < block_count; block++) {
        for (size_t idx = 0; idx < cfg->blocks[block].edge_count; idx++) {
            counts[cfg->blocks[block].edges[idx].target]++;
        }
    }
    size_t total = 0;
    for (size_t block = 0; block < block_count; block++) {
        flow_func->pred_offsets[block] = total;
        total += counts[block];
    }
    flow_func->pred_offsets[block_count] = total;
    free(counts);
    if (total > 0) {
        flow_func->pred_items = (size_t *)calloc(total, sizeof(*flow_func->pred_items));
        if (flow_func->pred_items == NULL) {
            solver->oom = true;
            return false;
        }
        size_t *cursor = (size_t *)malloc((block_count + 1) * sizeof(*cursor));
        if (cursor == NULL) {
            solver->oom = true;
            return false;
        }
        memcpy(cursor, flow_func->pred_offsets, (block_count + 1) * sizeof(*cursor));
        for (size_t block = 0; block < block_count; block++) {
            for (size_t idx = 0; idx < cfg->blocks[block].edge_count; idx++) {
                size_t target = cfg->blocks[block].edges[idx].target;
                flow_func->pred_items[cursor[target]++] = block;
            }
        }
        free(cursor);
    }
    return true;
}

/* --- States --- */

/* The OUT state of (function, block): one state per flat block, each holding
 * `slot_count` sets indexed by node. */
static cg_pt_set_t *cg_pt_flow_state(cg_pt_flow_solver_t *solver, size_t function_index,
                                     size_t block) {
    size_t flat = solver->functions[function_index].block_offset + block;
    return &solver->solution->out_states[flat * solver->slot_count];
}

static bool cg_pt_flow_alloc_states(cg_pt_flow_solver_t *solver) {
    cg_pt_flow_solution_t *solution = solver->solution;
    solution->state_slot_count = solver->slot_count;
    solution->total_state_blocks = solver->total_blocks;
    if (solver->total_blocks == 0) {
        solution->out_states = NULL;
        return true;
    }
    /* With no nodes there are no set slots, but the state region still has
     * to exist so state indexing stays defined; allocate one placeholder set
     * per block. */
    size_t slot_eff = solver->slot_count == 0 ? 1 : solver->slot_count;
    if (solver->total_blocks > SIZE_MAX / sizeof(*solution->out_states) / slot_eff) {
        solver->oom = true;
        return false;
    }
    solution->out_states =
        (cg_pt_set_t *)calloc(solver->total_blocks * slot_eff, sizeof(*solution->out_states));
    if (solution->out_states == NULL) {
        solver->oom = true;
        return false;
    }
    return true;
}

/* --- Block transfer --- */

static bool cg_pt_flow_enqueue(cg_pt_flow_solver_t *solver, size_t function_index, size_t block);

/*
 * Fills `out` with a FIELD_LOAD / FIELD_ADDR value contribution: the field
 * slots of the operand's bases (an object operand is a single fixed base; a
 * variable operand contributes its set). Bases iterate with a captured
 * count: contributing only reads the state, so the bases' sets cannot grow
 * underneath.
 */
static bool cg_pt_flow_contribute_field(cg_pt_flow_solver_t *solver, cg_pt_set_t *state,
                                        const cg_pt_constraint_t *constraint, size_t value_field,
                                        cg_pt_set_t *out) {
    bool fixed_base = solver->solution->base.nodes[constraint->operand].kind == CG_PT_NODE_OBJECT;
    size_t base_count = fixed_base ? 1 : state[constraint->operand].count;
    for (size_t idx = 0; idx < base_count; idx++) {
        size_t base = fixed_base ? constraint->operand : state[constraint->operand].items[idx];
        bool failed = false;
        size_t slot = cg_pt_field_slot(solver->builder, base, value_field, &failed);
        if (slot == CG_PT_NO_INDEX || failed) {
            solver->oom = true;
            return false;
        }
        if (constraint->value == CG_PT_VALUE_FIELD_ADDR) {
            if (!cg_pt_flow_set_add(out, slot)) {
                return false;
            }
            continue;
        }
        const cg_pt_set_t *slot_set = &state[slot];
        for (size_t inner = 0; inner < slot_set->count; inner++) {
            if (!cg_pt_flow_set_add(out, slot_set->items[inner])) {
                return false;
            }
        }
    }
    return true;
}

/*
 * Fills `out` with the constraint's value contribution, reading the state.
 * `value_field` is the field a FIELD_LOAD / FIELD_ADDR value reads (the
 * assignment's own field, or a store's `value_field_index`).
 */
static bool cg_pt_flow_contribute(cg_pt_flow_solver_t *solver, cg_pt_set_t *state,
                                  const cg_pt_constraint_t *constraint, size_t value_field,
                                  cg_pt_set_t *out) {
    switch (constraint->value) {
    case CG_PT_VALUE_OBJECT:
        return cg_pt_flow_set_add(out, constraint->object);
    case CG_PT_VALUE_NODE: {
        const cg_pt_set_t *operand = &state[constraint->operand];
        for (size_t idx = 0; idx < operand->count; idx++) {
            if (!cg_pt_flow_set_add(out, operand->items[idx])) {
                return false;
            }
        }
        return true;
    }
    case CG_PT_VALUE_LOAD: {
        const cg_pt_set_t *operand = &state[constraint->operand];
        for (size_t idx = 0; idx < operand->count; idx++) {
            const cg_pt_set_t *pointee = &state[operand->items[idx]];
            for (size_t inner = 0; inner < pointee->count; inner++) {
                if (!cg_pt_flow_set_add(out, pointee->items[inner])) {
                    return false;
                }
            }
        }
        return true;
    }
    case CG_PT_VALUE_FIELD_LOAD:
    case CG_PT_VALUE_FIELD_ADDR:
        return cg_pt_flow_contribute_field(solver, state, constraint, value_field, out);
    }
    return true;
}

/* Applies a STORE_FIELD constraint: the value lands in the field slot of
 * every base (an object `left` is a single fixed base; a variable `left`
 * contributes its points-to set). */
static bool cg_pt_flow_apply_store_field(cg_pt_flow_solver_t *solver, cg_pt_set_t *state,
                                         const cg_pt_constraint_t *constraint) {
    bool fixed_base = solver->solution->base.nodes[constraint->left].kind == CG_PT_NODE_OBJECT;
    size_t base_count = fixed_base ? 1 : state[constraint->left].count;
    for (size_t idx = 0; idx < base_count; idx++) {
        size_t base = fixed_base ? constraint->left : state[constraint->left].items[idx];
        bool failed = false;
        size_t slot = cg_pt_field_slot(solver->builder, base, constraint->field_index, &failed);
        if (slot == CG_PT_NO_INDEX || failed) {
            solver->oom = true;
            return false;
        }
        cg_pt_flow_set_clear(solver->value_scratch);
        if (!cg_pt_flow_contribute(solver, state, constraint, constraint->value_field_index,
                                   solver->value_scratch)) {
            return false;
        }
        if (!cg_pt_flow_set_add_all(&state[slot], solver->value_scratch)) {
            return false;
        }
    }
    return true;
}

/* Applies one constraint to `state` with flow semantics: assignments kill,
 * stores and field stores add into their targets. */
static bool cg_pt_flow_apply(cg_pt_flow_solver_t *solver, cg_pt_set_t *state,
                             const cg_pt_constraint_t *constraint) {
    switch (constraint->kind) {
    case CG_PT_CONST_ASSIGN: {
        cg_pt_flow_set_clear(solver->value_scratch);
        if (!cg_pt_flow_contribute(solver, state, constraint, constraint->field_index,
                                   solver->value_scratch)) {
            return false;
        }
        return cg_pt_flow_set_copy(&state[constraint->left], solver->value_scratch);
    }
    case CG_PT_CONST_STORE: {
        /* Adds into the pointees; the pointer's own set cannot grow here
         * (pointees are object nodes, distinct from the variable node). */
        size_t left = constraint->left;
        for (size_t idx = 0; idx < state[left].count; idx++) {
            size_t target = state[left].items[idx];
            cg_pt_flow_set_clear(solver->value_scratch);
            if (!cg_pt_flow_contribute(solver, state, constraint, constraint->value_field_index,
                                       solver->value_scratch)) {
                return false;
            }
            if (!cg_pt_flow_set_add_all(&state[target], solver->value_scratch)) {
                return false;
            }
        }
        return true;
    }
    case CG_PT_CONST_STORE_FIELD:
        return cg_pt_flow_apply_store_field(solver, state, constraint);
    }
    return true;
}

/* The new allocation of a replacement event: the call's heap object when it
 * was classified as a value (a call outside value position has none).
 * Generation may classify the call after the event is recorded, so the
 * lookup happens at use time. */
static size_t cg_pt_flow_event_result(cg_pt_flow_solver_t *solver, const cg_ir_expr_t *call) {
    for (size_t idx = 0; idx < solver->builder->heap_site_count; idx++) {
        if (solver->builder->heap_sites[idx].call == call) {
            return solver->builder->heap_sites[idx].node;
        }
    }
    return CG_PT_NO_INDEX;
}

/* Records one effect (operation -> object), deduplicated by event and
 * object: a block's re-transfer must not duplicate facts. The effect
 * carries the resolving transfer's program location (function and block). */
static bool cg_pt_flow_record_effect(cg_pt_flow_solver_t *solver,
                                     const cg_pt_flow_function_t *flow_func, size_t block,
                                     size_t event_index, const cg_pt_event_t *event,
                                     size_t object) {
    for (size_t idx = 0; idx < solver->effect_key_count; idx++) {
        if (solver->effect_keys[idx].event == event_index &&
            solver->effect_keys[idx].object == object) {
            return true;
        }
    }
    cg_pt_flow_solution_t *solution = solver->solution;
    if (solution->effect_count == solver->effect_capacity) {
        size_t new_capacity = solver->effect_capacity == 0 ? 4 : solver->effect_capacity * 2;
        cg_pt_effect_t *grown_effects =
            (cg_pt_effect_t *)realloc(solution->effects, new_capacity * sizeof(*grown_effects));
        if (grown_effects == NULL) {
            solver->oom = true;
            return false;
        }
        solution->effects = grown_effects;
        cg_pt_effect_key_t *grown_keys =
            (cg_pt_effect_key_t *)realloc(solver->effect_keys, new_capacity * sizeof(*grown_keys));
        if (grown_keys == NULL) {
            solver->oom = true;
            return false;
        }
        solver->effect_keys = grown_keys;
        solver->effect_capacity = new_capacity;
    }
    /* realloc does not zero the new slot: initialize every field. */
    cg_pt_effect_t *effect = &solution->effects[solution->effect_count];
    effect->kind = event->kind == CG_PT_EVENT_FREE ? CG_PT_EFFECT_FREE : CG_PT_EFFECT_REPLACE;
    effect->object = object;
    effect->result_object = event->kind == CG_PT_EVENT_FREE
                                ? CG_PT_NO_INDEX
                                : cg_pt_flow_event_result(solver, event->call);
    effect->site = event->site;
    effect->call = event->call;
    effect->function = flow_func->function;
    effect->block = block;
    solution->effect_count++;
    solver->effect_keys[solution->effect_count - 1] = (cg_pt_effect_key_t){event_index, object};
    solver->effect_key_count = solution->effect_count;
    return true;
}

/*
 * Resolves one modeled operation against the block's running state: the
 * objects its value source contributes are the objects it may have acted
 * upon at this point; record one effect per object. The value source is
 * lowered into a probe constraint so the contribution shares the constraint
 * evaluation path.
 */
static bool cg_pt_flow_apply_event(cg_pt_flow_solver_t *solver,
                                   const cg_pt_flow_function_t *flow_func, size_t block,
                                   size_t event_index) {
    const cg_pt_event_t *event = &solver->builder->events[event_index];
    cg_pt_constraint_t probe;
    memset(&probe, 0, sizeof(probe));
    probe.kind = CG_PT_CONST_ASSIGN;
    switch (event->value.kind) {
    case CG_PT_VALUE_SOURCE_NONE:
        /* Acts on nothing (an operation without a usable argument). */
        return true;
    case CG_PT_VALUE_SOURCE_NODE:
        probe.value = CG_PT_VALUE_NODE;
        probe.operand = event->value.node;
        break;
    case CG_PT_VALUE_SOURCE_OBJECT:
        probe.value = CG_PT_VALUE_OBJECT;
        probe.object = event->value.object;
        break;
    case CG_PT_VALUE_SOURCE_LOAD:
        probe.value = CG_PT_VALUE_LOAD;
        probe.operand = event->value.node;
        break;
    case CG_PT_VALUE_SOURCE_FIELD_LOAD:
        probe.value = CG_PT_VALUE_FIELD_LOAD;
        probe.operand = event->value.node;
        probe.field_index = event->value.field_index;
        break;
    case CG_PT_VALUE_SOURCE_FIELD_ADDR:
        probe.value = CG_PT_VALUE_FIELD_ADDR;
        probe.operand = event->value.node;
        probe.field_index = event->value.field_index;
        break;
    }
    cg_pt_flow_set_clear(solver->event_scratch);
    if (!cg_pt_flow_contribute(solver, solver->out_state, &probe, probe.field_index,
                               solver->event_scratch)) {
        return false;
    }
    for (size_t idx = 0; idx < solver->event_scratch->count; idx++) {
        if (!cg_pt_flow_record_effect(solver, flow_func, block, event_index, event,
                                      solver->event_scratch->items[idx])) {
            return false;
        }
    }
    return true;
}

/*
 * Applies one block's constraints and modeled operations in order: an event
 * applies at its constraint-stream position, after all constraints with a
 * lower index. The running state is the block's candidate OUT state, so an
 * operation only sees the pointers its position actually holds.
 */
static bool cg_pt_flow_apply_block(cg_pt_flow_solver_t *solver,
                                   const cg_pt_flow_function_t *flow_func, size_t block) {
    cg_pt_flow_solution_t *solution = solver->solution;
    size_t event = flow_func->event_offsets[block];
    size_t event_end = flow_func->event_offsets[block + 1];
    for (size_t idx = flow_func->constraint_offsets[block];
         idx < flow_func->constraint_offsets[block + 1]; idx++) {
        while (event < event_end && solver->builder->events[event].mark <= idx) {
            if (!cg_pt_flow_apply_event(solver, flow_func, block, event)) {
                return false;
            }
            event++;
        }
        if (!cg_pt_flow_apply(solver, solver->out_state, &solution->base.constraints[idx])) {
            return false;
        }
    }
    /* Events recorded after the block's last constraint. */
    while (event < event_end) {
        if (!cg_pt_flow_apply_event(solver, flow_func, block, event)) {
            return false;
        }
        event++;
    }
    return true;
}

/* Merges the predecessors' OUT states into the entry scratch state. */
static bool cg_pt_flow_merge_in(cg_pt_flow_solver_t *solver, size_t function_index, size_t block) {
    for (size_t idx = 0; idx < solver->slot_count; idx++) {
        cg_pt_flow_set_clear(&solver->in_state[idx]);
    }
    const cg_pt_flow_function_t *flow_func = &solver->functions[function_index];
    /* Defensive: the predecessor lists exist once cg_pt_flow_build_preds ran
     * for the function (the solve chain guarantees it). */
    if (flow_func->pred_offsets == NULL) {
        return false;
    }
    for (size_t idx = flow_func->pred_offsets[block]; idx < flow_func->pred_offsets[block + 1];
         idx++) {
        cg_pt_set_t *pred_out =
            cg_pt_flow_state(solver, function_index, flow_func->pred_items[idx]);
        for (size_t slot = 0; slot < solver->slot_count; slot++) {
            if (!cg_pt_flow_set_add_all(&solver->in_state[slot], &pred_out[slot])) {
                return false;
            }
        }
    }
    return true;
}

static bool cg_pt_flow_transfer(cg_pt_flow_solver_t *solver, size_t function_index, size_t block) {
    if (!cg_pt_flow_merge_in(solver, function_index, block)) {
        return false;
    }
    for (size_t idx = 0; idx < solver->slot_count; idx++) {
        if (!cg_pt_flow_set_copy(&solver->out_state[idx], &solver->in_state[idx])) {
            return false;
        }
    }
    const cg_pt_flow_function_t *flow_func = &solver->functions[function_index];
    if (!cg_pt_flow_apply_block(solver, flow_func, block)) {
        return false;
    }
    solver->solution->iterations++;
    bool changed = false;
    cg_pt_set_t *stored = cg_pt_flow_state(solver, function_index, block);
    for (size_t idx = 0; idx < solver->slot_count; idx++) {
        if (!cg_pt_flow_set_equal(&solver->out_state[idx], &stored[idx])) {
            changed = true;
            break;
        }
    }
    if (!changed) {
        return true;
    }
    for (size_t idx = 0; idx < solver->slot_count; idx++) {
        if (!cg_pt_flow_set_copy(&stored[idx], &solver->out_state[idx])) {
            return false;
        }
    }
    const cg_cfg_t *cfg = flow_func->cfg;
    for (size_t idx = 0; idx < cfg->blocks[block].edge_count; idx++) {
        if (!cg_pt_flow_enqueue(solver, function_index, cfg->blocks[block].edges[idx].target)) {
            return false;
        }
    }
    return true;
}

/* --- Worklist --- */

static bool cg_pt_flow_enqueue(cg_pt_flow_solver_t *solver, size_t function_index, size_t block) {
    /* Defensive: function indices come from the run loop and successor
     * edges, so they stay within the allocated functions array. */
    if (function_index > solver->functions_capacity) {
        solver->oom = true;
        return false;
    }
    size_t flat = solver->functions[function_index].block_offset + block;
    /* Defensive: enqueued blocks always come from the CFGs, so `flat` is
     * within the flat block indexing. */
    if (flat >= solver->total_blocks) {
        solver->oom = true;
        return false;
    }
    if (solver->in_queue[flat]) {
        return true;
    }
    solver->in_queue[flat] = true;
    /* The queue is full when the live items reach the array end; the head
     * offset matters — a compacted queue with head > 0 still fills the
     * array before `queue_count` alone reaches the capacity. */
    if (solver->queue_head + solver->queue_count == solver->queue_capacity) {
        if (solver->queue_head > 0) {
            memmove(solver->queue_function, solver->queue_function + solver->queue_head,
                    solver->queue_count * sizeof(*solver->queue_function));
            memmove(solver->queue_block, solver->queue_block + solver->queue_head,
                    solver->queue_count * sizeof(*solver->queue_block));
            solver->queue_head = 0;
        } else {
            size_t new_capacity = solver->queue_capacity == 0 ? 16 : solver->queue_capacity * 2;
            size_t *grown_functions =
                (size_t *)realloc(solver->queue_function, new_capacity * sizeof(*grown_functions));
            if (grown_functions == NULL) {
                solver->oom = true;
                return false;
            }
            solver->queue_function = grown_functions;
            size_t *grown_blocks =
                (size_t *)realloc(solver->queue_block, new_capacity * sizeof(*grown_blocks));
            if (grown_blocks == NULL) {
                solver->oom = true;
                return false;
            }
            solver->queue_block = grown_blocks;
            solver->queue_capacity = new_capacity;
        }
    }
    size_t position = solver->queue_head + solver->queue_count;
    solver->queue_function[position] = function_index;
    solver->queue_block[position] = block;
    solver->queue_count++;
    return true;
}

static bool cg_pt_flow_run(cg_pt_flow_solver_t *solver) {
    for (size_t function_index = 0; function_index < solver->solution->cfg_count;
         function_index++) {
        const cg_cfg_t *cfg = solver->solution->cfgs[function_index];
        if (cfg == NULL) {
            continue;
        }
        for (size_t block = 0; block < cfg->block_count; block++) {
            if (!cg_pt_flow_enqueue(solver, function_index, block)) {
                return false;
            }
        }
    }
    while (solver->queue_count > 0) {
        size_t head = solver->queue_head;
        size_t function_index = solver->queue_function[head];
        size_t block = solver->queue_block[head];
        solver->queue_head++;
        solver->queue_count--;
        if (solver->queue_count == 0) {
            solver->queue_head = 0;
        }
        solver->in_queue[solver->functions[function_index].block_offset + block] = false;
        if (!cg_pt_flow_transfer(solver, function_index, block)) {
            solver->oom = true;
            return false;
        }
    }
    return true;
}

/* --- Post-solve summary --- */

static bool cg_pt_flow_node_add(cg_pt_node_t *node, size_t object) {
    for (size_t idx = 0; idx < node->point_to_count; idx++) {
        if (node->points_to[idx] == object) {
            return true;
        }
    }
    if (node->point_to_count == node->point_to_capacity) {
        size_t new_capacity = node->point_to_capacity == 0 ? 4 : node->point_to_capacity * 2;
        if (new_capacity > SIZE_MAX / sizeof(*node->points_to)) {
            return false;
        }
        size_t *grown = (size_t *)realloc(node->points_to, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        node->points_to = grown;
        node->point_to_capacity = new_capacity;
    }
    node->points_to[node->point_to_count++] = object;
    return true;
}

/* Fills each node's points_to with the union over all block-exit states: a
 * diagnostics convenience (the flow-insensitive solution remains the
 * conservative any-point view). */
static bool cg_pt_flow_fill_node_sets(cg_pt_flow_solver_t *solver) {
    cg_pt_flow_solution_t *solution = solver->solution;
    for (size_t node = 0; node < solution->base.node_count; node++) {
        cg_pt_node_t *node_ptr = &solution->base.nodes[node];
        for (size_t block = 0; block < solver->total_blocks; block++) {
            const cg_pt_set_t *set = &solution->out_states[(block * solver->slot_count) + node];
            for (size_t idx = 0; idx < set->count; idx++) {
                if (!cg_pt_flow_node_add(node_ptr, set->items[idx])) {
                    return false;
                }
            }
        }
    }
    return true;
}

/* `function_count` is the validated local count the functions array was
 * allocated for (one entry more than the count). */
static void cg_pt_flow_free_solver(cg_pt_flow_solver_t *solver, size_t function_count) {
    if (solver->functions != NULL) {
        for (size_t idx = 0; idx < function_count; idx++) {
            cg_pt_flow_function_t *flow_func = &solver->functions[idx];
            free(flow_func->pred_offsets);
            free(flow_func->pred_items);
            free(flow_func->constraint_offsets);
            free(flow_func->event_offsets);
        }
        free(solver->functions);
        solver->functions = NULL;
    }
    if (solver->in_state != NULL) {
        for (size_t idx = 0; idx < solver->slot_count; idx++) {
            cg_pt_flow_set_free(&solver->in_state[idx]);
        }
        free(solver->in_state);
        solver->in_state = NULL;
    }
    if (solver->out_state != NULL) {
        for (size_t idx = 0; idx < solver->slot_count; idx++) {
            cg_pt_flow_set_free(&solver->out_state[idx]);
        }
        free(solver->out_state);
        solver->out_state = NULL;
    }
    if (solver->value_scratch != NULL) {
        cg_pt_flow_set_free(solver->value_scratch);
        free(solver->value_scratch);
        solver->value_scratch = NULL;
    }
    if (solver->event_scratch != NULL) {
        cg_pt_flow_set_free(solver->event_scratch);
        free(solver->event_scratch);
        solver->event_scratch = NULL;
    }
    /* The solution owns the effect list; the solver owns the dedup keys
     * grown alongside it. */
    free(solver->effect_keys);
    solver->effect_keys = NULL;
    free(solver->queue_function);
    solver->queue_function = NULL;
    free(solver->queue_block);
    solver->queue_block = NULL;
    free(solver->in_queue);
    solver->in_queue = NULL;
}

/*
 * Pre-solve steps: flat block offsets, constraint generation, field-slot
 * capacity reservation, predecessor lists, OUT states, and the scratch
 * states. Returns false when any step failed (the oom flags carry the
 * detail).
 */
static bool cg_pt_flow_prepare(cg_pt_flow_solver_t *solver) {
    cg_pt_flow_solution_t *solution = solver->solution;
    cg_pt_builder_t *builder = solver->builder;
    size_t function_count = solution->cfg_count;
    bool solved = true;

    /* Block offsets for flat worklist indexing. */
    size_t offset = 0;
    for (size_t idx = 0; idx < function_count; idx++) {
        const cg_cfg_t *cfg = solution->cfgs != NULL ? solution->cfgs[idx] : NULL;
        solver->functions[idx].cfg = cfg;
        solver->functions[idx].function = cfg != NULL ? cfg->function : NULL;
        solver->functions[idx].block_offset = offset;
        offset += cfg != NULL ? cfg->block_count : 0;
    }
    solver->total_blocks = offset;

    /* Generation: variables, then per-block constraints. */
    for (size_t idx = 0; idx < function_count && !solver->oom && !builder->oom; idx++) {
        solved = cg_pt_flow_generate(solver, idx);
        if (!solved) {
            break;
        }
    }
    /* Reserve the field-slot capacity so solving never reallocs the node
     * array. */
    solved = solved && !builder->oom && cg_pt_reserve_field_nodes(builder);
    /* Predecessor lists and per-block OUT states. */
    solver->slot_count = solution->base.node_count + builder->field_node_reserve;
    solved = solved && !builder->oom;
    for (size_t idx = 0; idx < function_count && solved; idx++) {
        solved = cg_pt_flow_build_preds(solver, idx);
    }
    solved = solved && cg_pt_flow_alloc_states(solver);
    /* Scratch states for the worklist. */
    solver->in_queue = (bool *)calloc(solver->total_blocks > 0 ? solver->total_blocks : 1,
                                      sizeof(*solver->in_queue));
    solver->in_state = (cg_pt_set_t *)calloc(solver->slot_count > 0 ? solver->slot_count : 1,
                                             sizeof(*solver->in_state));
    solver->out_state = (cg_pt_set_t *)calloc(solver->slot_count > 0 ? solver->slot_count : 1,
                                              sizeof(*solver->out_state));
    solver->value_scratch = (cg_pt_set_t *)calloc(1, sizeof(*solver->value_scratch));
    solver->event_scratch = (cg_pt_set_t *)calloc(1, sizeof(*solver->event_scratch));
    solved = solved && solver->in_queue != NULL && solver->in_state != NULL &&
             solver->out_state != NULL && solver->value_scratch != NULL &&
             solver->event_scratch != NULL;
    return solved;
}

/* --- Public API --- */

cg_pt_flow_solution_t *cg_pt_solve_flow(const cg_ir_module_t *module, const cg_cfg_t *const *cfgs,
                                        size_t cfg_count, const cg_contract_registry_t *contracts) {
    if (module == NULL) {
        return NULL;
    }
    size_t function_count = cg_ir_module_function_count(module);
    if (cfg_count != function_count || (cfgs == NULL && cfg_count > 0)) {
        return NULL;
    }
    /* Index alignment makes duplicates impossible: every CFG must be built
     * from the function at its own index, and module functions are unique. */
    for (size_t idx = 0; idx < cfg_count; idx++) {
        const cg_cfg_t *cfg = cfgs[idx];
        if (cfg != NULL && cfg->function != cg_ir_module_function_at(module, idx)) {
            return NULL;
        }
    }

    cg_pt_flow_solution_t *solution = (cg_pt_flow_solution_t *)calloc(1, sizeof(*solution));
    if (solution == NULL) {
        return NULL;
    }
    solution->base.module = module;
    solution->cfgs = cfgs;
    solution->cfg_count = cfg_count;

    cg_pt_builder_t builder;
    memset(&builder, 0, sizeof(builder));
    builder.solution = &solution->base;
    builder.unknown_object = CG_PT_NO_INDEX;
    builder.contracts = contracts;

    cg_pt_flow_solver_t solver;
    memset(&solver, 0, sizeof(solver));
    solver.solution = solution;
    solver.builder = &builder;
    /* One entry per function plus one: the extra slot keeps the indexing
     * bounds provable while freeing and enqueueing. */
    solver.functions_capacity = function_count;
    solver.functions =
        (cg_pt_flow_function_t *)calloc(function_count + 1, sizeof(*solver.functions));
    if (solver.functions == NULL) {
        solver.oom = true;
    }

    bool solved = !solver.oom && cg_pt_flow_prepare(&solver);
    /* Block worklist to the least fixed point. */
    solved = solved && cg_pt_flow_run(&solver);
    /* Block-exit union summary on the nodes. */
    solved = solved && !solver.oom && cg_pt_flow_fill_node_sets(&solver);
    solved = solved && !solver.oom && !builder.oom;

    cg_pt_flow_free_solver(&solver, function_count);
    free(builder.field_indices);
    builder.field_indices = NULL;
    free(builder.events);
    builder.events = NULL;
    free(builder.heap_sites);
    builder.heap_sites = NULL;
    if (!solved) {
        cg_pt_flow_solution_free(solution);
        return NULL;
    }
    solution->base.converged = true;
    return solution;
}

void cg_pt_flow_solution_free(cg_pt_flow_solution_t *solution) {
    if (solution == NULL) {
        return;
    }
    /* Flat state region: freeing depends only on the retained totals, not on
     * the borrowed CFGs. */
    if (solution->out_states != NULL) {
        for (size_t block = 0; block < solution->total_state_blocks; block++) {
            cg_pt_set_t *state = &solution->out_states[block * solution->state_slot_count];
            for (size_t slot = 0; slot < solution->state_slot_count; slot++) {
                free(state[slot].items);
            }
        }
        free(solution->out_states);
        solution->out_states = NULL;
    }
    for (size_t idx = 0; idx < solution->base.node_count; idx++) {
        free((void *)solution->base.nodes[idx].points_to);
    }
    free(solution->base.nodes);
    free(solution->base.constraints);
    free(solution->effects);
    solution->effects = NULL;
    free(solution);
}

const cg_pt_node_t *cg_pt_flow_find_variable_node(const cg_pt_flow_solution_t *solution,
                                                  const cg_ir_variable_t *variable) {
    if (solution == NULL || variable == NULL) {
        return NULL;
    }
    for (size_t idx = 0; idx < solution->base.node_count; idx++) {
        const cg_pt_node_t *node = &solution->base.nodes[idx];
        if (node->kind == CG_PT_NODE_VARIABLE && node->variable == variable) {
            return node;
        }
    }
    return NULL;
}

const cg_pt_set_t *cg_pt_flow_points_to_at(const cg_pt_flow_solution_t *solution,
                                           const cg_pt_node_t *node, size_t block) {
    if (solution == NULL || node == NULL || solution->out_states == NULL) {
        return NULL;
    }
    /* The flat state offset of the node's function comes from the borrowed
     * CFGs (query-time use; freeing does not depend on them). */
    size_t offset = 0;
    for (size_t idx = 0; idx < solution->cfg_count; idx++) {
        const cg_cfg_t *cfg = solution->cfgs[idx];
        size_t count = cfg != NULL ? cfg->block_count : 0;
        if (cfg != NULL && cfg->function == node->function) {
            if (block >= count) {
                return NULL;
            }
            return &solution
                        ->out_states[((offset + block) * solution->state_slot_count) + node->index];
        }
        offset += count;
    }
    return NULL;
}