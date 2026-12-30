#include "cguard/analysis.h"

#include "cguard/cfg.h"

#include <stdlib.h>
#include <string.h>

/*
 * Generic CFG traversal and a monotone-framework worklist solver.
 *
 * Adjacency is materialized once per operation as CSR arrays (offsets plus
 * targets), for successors and predecessors alike, so forward and backward
 * analyses share the same machinery. The solver keeps one opaque OUT state
 * per block, computes each block's IN state by merging its input-side
 * neighbors, applies the transfer function, and re-enqueues neighbors when
 * a state changes. A block's first processing always stores its candidate
 * state and re-enqueues its neighbors, even when the transfer preserves the
 * stored state: bottom-initialized (growth) frameworks need that to seed
 * propagation, and top-initialized (meet) frameworks need it to refine
 * successors at all (a transfer that preserves the initial state must still
 * tell its neighbors so they can shrink). Blocks unreachable from the seed
 * are never enqueued and keep their initial state — bottom for growth
 * frameworks, the conservative no-information top for meet frameworks.
 * Iteration stops at a fixed point or when the optional step cap is
 * exhausted (reported via `converged`).
 */

typedef struct cg_df_adjacency {
    /* block_count + 1 offsets into targets. */
    size_t *offsets;
    size_t *targets;
} cg_df_adjacency_t;

typedef struct cg_df_worklist {
    size_t *items;
    size_t count;
    size_t capacity;
} cg_df_worklist_t;

static bool cg_df_build_adjacency(const cg_cfg_t *cfg, bool forward, cg_df_adjacency_t *adjacency) {
    size_t block_count = cfg->block_count;
    adjacency->offsets = (size_t *)calloc(block_count + 1, sizeof(*adjacency->offsets));
    if (adjacency->offsets == NULL) {
        return false;
    }
    size_t *degree = (size_t *)calloc(block_count, sizeof(*degree));
    if (degree == NULL) {
        free(adjacency->offsets);
        adjacency->offsets = NULL;
        return false;
    }
    for (size_t idx = 0; idx < block_count; idx++) {
        const cg_cfg_block_t *block = &cfg->blocks[idx];
        for (size_t edge_idx = 0; edge_idx < block->edge_count; edge_idx++) {
            size_t target = block->edges[edge_idx].target;
            if (target >= block_count) {
                free(degree);
                free(adjacency->offsets);
                adjacency->offsets = NULL;
                return false;
            }
            /* Forward adjacency lists successors of `idx`; backward
             * adjacency lists predecessors of `target`. */
            if (forward) {
                degree[idx]++;
            } else {
                degree[target]++;
            }
        }
    }
    size_t total = 0;
    for (size_t idx = 0; idx < block_count; idx++) {
        adjacency->offsets[idx] = total;
        total += degree[idx];
    }
    adjacency->offsets[block_count] = total;
    adjacency->targets = (size_t *)calloc(total > 0 ? total : 1, sizeof(*adjacency->targets));
    if (adjacency->targets == NULL) {
        free(degree);
        free(adjacency->offsets);
        adjacency->offsets = NULL;
        return false;
    }
    size_t *cursor = (size_t *)malloc(block_count * sizeof(*cursor));
    if (cursor == NULL && block_count > 0) {
        free(adjacency->targets);
        free(degree);
        free(adjacency->offsets);
        adjacency->offsets = NULL;
        adjacency->targets = NULL;
        return false;
    }
    for (size_t idx = 0; idx < block_count; idx++) {
        cursor[idx] = adjacency->offsets[idx];
    }
    for (size_t idx = 0; idx < block_count; idx++) {
        const cg_cfg_block_t *block = &cfg->blocks[idx];
        for (size_t edge_idx = 0; edge_idx < block->edge_count; edge_idx++) {
            size_t target = block->edges[edge_idx].target;
            if (forward) {
                adjacency->targets[cursor[idx]++] = target;
            } else {
                adjacency->targets[cursor[target]++] = idx;
            }
        }
    }
    free(cursor);
    free(degree);
    return true;
}

static void cg_df_free_adjacency(cg_df_adjacency_t *adjacency) {
    free(adjacency->offsets);
    free(adjacency->targets);
    adjacency->offsets = NULL;
    adjacency->targets = NULL;
}

static bool cg_df_worklist_push(cg_df_worklist_t *worklist, size_t value) {
    if (worklist->count == worklist->capacity) {
        size_t new_capacity = worklist->capacity == 0 ? 16 : worklist->capacity * 2;
        size_t *grown = (size_t *)realloc((void *)worklist->items, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        worklist->items = grown;
        worklist->capacity = new_capacity;
    }
    worklist->items[worklist->count] = value;
    worklist->count++;
    return true;
}

static void cg_df_worklist_free(cg_df_worklist_t *worklist) {
    free(worklist->items);
    worklist->items = NULL;
    worklist->count = 0;
    worklist->capacity = 0;
}

size_t cg_cfg_walk(const cg_cfg_t *cfg, cg_df_direction_t direction, size_t start,
                   cg_cfg_visitor_fn visitor, void *user) {
    if (cfg == NULL || visitor == NULL || start >= cfg->block_count) {
        return 0;
    }
    cg_df_adjacency_t adjacency;
    memset(&adjacency, 0, sizeof(adjacency));
    if (!cg_df_build_adjacency(cfg, direction == CG_DF_FORWARD, &adjacency)) {
        return 0;
    }
    bool *visited = (bool *)calloc(cfg->block_count, sizeof(*visited));
    cg_df_worklist_t worklist;
    memset(&worklist, 0, sizeof(worklist));
    size_t visits = 0;
    bool complete = visited != NULL && cg_df_worklist_push(&worklist, start);
    if (complete) {
        visited[start] = true;
    }
    while (complete && worklist.count > 0) {
        size_t block_idx = worklist.items[--worklist.count];
        if (!visitor(block_idx, user)) {
            break;
        }
        visits++;
        for (size_t offset = adjacency.offsets[block_idx];
             offset < adjacency.offsets[block_idx + 1] && complete; offset++) {
            size_t neighbor = adjacency.targets[offset];
            if (!visited[neighbor]) {
                visited[neighbor] = true;
                complete = cg_df_worklist_push(&worklist, neighbor);
            }
        }
    }
    cg_df_worklist_free(&worklist);
    free(visited);
    cg_df_free_adjacency(&adjacency);
    return visits;
}

static bool cg_df_default_merge(void *dst_state, const void *src_state, size_t state_size) {
    if (memcmp(dst_state, src_state, state_size) == 0) {
        return false;
    }
    memcpy(dst_state, src_state, state_size);
    return true;
}

static void *cg_df_state_at(void *states, size_t state_size, size_t block_idx) {
    return (void *)((char *)states + (block_idx * state_size));
}

/* Solver run context: everything the fixed-point iteration needs. */
typedef struct cg_df_solver {
    const cg_cfg_t *cfg;
    const cg_df_analysis_t *analysis;
    cg_df_solution_t *solution;
    /* Neighbors a block's IN state is computed from (predecessors forward,
     * successors backward). */
    cg_df_adjacency_t input_adjacency;
    /* Neighbors re-enqueued when a block's OUT state changes. */
    cg_df_adjacency_t output_adjacency;
    bool *in_queue;
    /* Blocks whose first processing already stored a state and re-enqueued
     * their neighbors. */
    bool *seen;
    cg_df_worklist_t worklist;
    void *in_state;
    void *out_state;
} cg_df_solver_t;

static bool cg_df_init_all_states(cg_df_solver_t *solver) {
    for (size_t idx = 0; idx < solver->cfg->block_count; idx++) {
        if (!solver->analysis->init(
                cg_df_state_at(solver->solution->states, solver->analysis->state_size, idx),
                solver->analysis->user)) {
            return false;
        }
    }
    return true;
}

/* Computes the IN state of `block_idx` into the solver's scratch buffer. */
static bool cg_df_compute_in(cg_df_solver_t *solver, size_t block_idx) {
    /*
     * The merge result is intentionally unused: the IN state is scratch
     * storage recomputed from scratch on every visit, and only the stored
     * OUT states drive the fixed point.
     */
    if (!solver->analysis->init(solver->in_state, solver->analysis->user)) {
        return false;
    }
    const cg_df_adjacency_t *adjacency = &solver->input_adjacency;
    for (size_t offset = adjacency->offsets[block_idx]; offset < adjacency->offsets[block_idx + 1];
         offset++) {
        size_t neighbor = adjacency->targets[offset];
        const void *neighbor_state =
            cg_df_state_at(solver->solution->states, solver->analysis->state_size, neighbor);
        if (solver->analysis->merge != NULL) {
            (void)solver->analysis->merge(solver->in_state, neighbor_state, solver->analysis->user);
        } else {
            (void)cg_df_default_merge(solver->in_state, neighbor_state,
                                      solver->analysis->state_size);
        }
    }
    return true;
}

/*
 * Pops one block, applies the transfer function, stores the candidate when
 * it is the block's first processing or when it changes the OUT state, and
 * re-enqueues the output-side neighbors. Returns false on callback failure
 * or worklist allocation failure.
 */
static bool cg_df_process_block(cg_df_solver_t *solver) {
    const cg_df_analysis_t *analysis = solver->analysis;
    size_t block_idx = solver->worklist.items[--solver->worklist.count];
    solver->in_queue[block_idx] = false;
    if (!cg_df_compute_in(solver, block_idx)) {
        return false;
    }
    /*
     * The candidate OUT state lands in `out_state`; the solver owns change
     * detection (byte comparison against the stored OUT state) so a
     * transfer function cannot corrupt the fixed point by misreporting
     * changes. The first processing of a block always counts as a change:
     * growth frameworks need the initial propagation pass even when a
     * transfer preserves the initial state, and meet frameworks need it to
     * shrink successors (their initial state is the conservative top).
     */
    analysis->transfer(solver->in_state, solver->out_state, &solver->cfg->blocks[block_idx],
                       analysis->user);
    solver->solution->iterations++;
    void *stored_state = cg_df_state_at(solver->solution->states, analysis->state_size, block_idx);
    bool changed = memcmp(solver->out_state, stored_state, analysis->state_size) != 0;
    if (!changed && solver->seen[block_idx]) {
        return true;
    }
    memcpy(stored_state, solver->out_state, analysis->state_size);
    solver->seen[block_idx] = true;
    const cg_df_adjacency_t *adjacency = &solver->output_adjacency;
    for (size_t offset = adjacency->offsets[block_idx]; offset < adjacency->offsets[block_idx + 1];
         offset++) {
        size_t neighbor = adjacency->targets[offset];
        if (!solver->in_queue[neighbor]) {
            solver->in_queue[neighbor] = true;
            if (!cg_df_worklist_push(&solver->worklist, neighbor)) {
                return false;
            }
        }
    }
    return true;
}

cg_df_solution_t *cg_df_solve(const cg_cfg_t *cfg, const cg_df_analysis_t *analysis) {
    if (cfg == NULL || analysis == NULL || analysis->state_size == 0 || analysis->init == NULL ||
        analysis->transfer == NULL || cfg->block_count == 0 || cfg->entry >= cfg->block_count ||
        cfg->exit >= cfg->block_count) {
        return NULL;
    }
    cg_df_solution_t *solution = (cg_df_solution_t *)calloc(1, sizeof(*solution));
    if (solution == NULL) {
        return NULL;
    }
    solution->cfg = cfg;
    solution->state_size = analysis->state_size;
    solution->states = calloc(cfg->block_count, analysis->state_size);
    if (solution->states == NULL) {
        free(solution);
        return NULL;
    }

    cg_df_solver_t solver;
    memset(&solver, 0, sizeof(solver));
    solver.cfg = cfg;
    solver.analysis = analysis;
    solver.solution = solution;
    bool forward = analysis->direction == CG_DF_FORWARD;
    size_t seed = forward ? cfg->entry : cfg->exit;

    bool run_ok = cg_df_init_all_states(&solver) &&
                  cg_df_build_adjacency(cfg, !forward, &solver.input_adjacency) &&
                  cg_df_build_adjacency(cfg, forward, &solver.output_adjacency);
    solver.in_queue = (bool *)calloc(cfg->block_count, sizeof(*solver.in_queue));
    solver.seen = (bool *)calloc(cfg->block_count, sizeof(*solver.seen));
    solver.in_state = calloc(1, analysis->state_size);
    solver.out_state = calloc(1, analysis->state_size);
    run_ok = run_ok && solver.in_queue != NULL && solver.seen != NULL && solver.in_state != NULL &&
             solver.out_state != NULL && cg_df_worklist_push(&solver.worklist, seed);
    if (run_ok) {
        solver.in_queue[seed] = true;
    }

    while (run_ok && solver.worklist.count > 0) {
        if (analysis->max_steps > 0 && solution->iterations >= analysis->max_steps) {
            break;
        }
        run_ok = cg_df_process_block(&solver);
    }
    solution->converged = run_ok && solver.worklist.count == 0;

    cg_df_worklist_free(&solver.worklist);
    free(solver.in_queue);
    free(solver.seen);
    free(solver.in_state);
    free(solver.out_state);
    cg_df_free_adjacency(&solver.input_adjacency);
    cg_df_free_adjacency(&solver.output_adjacency);
    if (!run_ok) {
        free(solution->states);
        free(solution);
        return NULL;
    }
    return solution;
}

void cg_df_solution_free(cg_df_solution_t *solution) {
    if (solution == NULL) {
        return;
    }
    free(solution->states);
    free(solution);
}