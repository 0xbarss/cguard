#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Tests for the generic CFG traversal and the monotone-framework worklist
 * solver. The graphs here are synthetic cg_cfg_t values assembled directly
 * (no IR needed: the solver only consumes block indices and edges), which
 * keeps the traversal and fixed-point logic under test in isolation.
 *
 * Dataflow tests use a uint64 bitmask lattice where every block carries a
 * unique bit: transfer ORs the block's own bit into the IN state, merge ORs
 * states, and init clears them. Final states therefore spell out exactly
 * which blocks contributed along every propagated path.
 *
 * Every test releases its CFG (and solution) before asserting: results are
 * computed into locals first, so a failing assertion cannot leak the
 * synthetic graphs and the failure output stays readable.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

typedef struct synth_builder {
    cg_cfg_t cfg;
} synth_builder_t;

static bool synth_init(synth_builder_t *builder, size_t block_count) {
    memset(builder, 0, sizeof(*builder));
    builder->cfg.block_count = block_count;
    builder->cfg.blocks = (cg_cfg_block_t *)calloc(block_count, sizeof(*builder->cfg.blocks));
    if (builder->cfg.blocks == NULL) {
        return false;
    }
    for (size_t idx = 0; idx < block_count; idx++) {
        builder->cfg.blocks[idx].index = idx;
    }
    builder->cfg.entry = 0;
    builder->cfg.exit = block_count > 0 ? block_count - 1 : 0;
    return true;
}

static bool synth_edge(synth_builder_t *builder, size_t source, size_t target,
                       cg_cfg_edge_kind_t kind) {
    cg_cfg_block_t *block = &builder->cfg.blocks[source];
    cg_cfg_edge_t *grown =
        (cg_cfg_edge_t *)realloc((void *)block->edges, (block->edge_count + 1) * sizeof(*grown));
    if (grown == NULL) {
        return false;
    }
    block->edges = grown;
    block->edges[block->edge_count].target = target;
    block->edges[block->edge_count].kind = kind;
    block->edge_count++;
    return true;
}

/* Releases partially built synthetic CFG storage after a failed build. */
static void synth_discard(synth_builder_t *builder) {
    for (size_t idx = 0; idx < builder->cfg.block_count; idx++) {
        free(builder->cfg.blocks[idx].edges);
    }
    free(builder->cfg.blocks);
    memset(&builder->cfg, 0, sizeof(builder->cfg));
}

/* Heap-copies the synthetic CFG so cg_cfg_free() can release it. */
static cg_cfg_t *synth_publish(synth_builder_t *builder) {
    cg_cfg_t *cfg = (cg_cfg_t *)malloc(sizeof(builder->cfg));
    if (cfg == NULL) {
        return NULL;
    }
    *cfg = builder->cfg;
    return cfg;
}

/* Linear chain 0 -> 1 -> ... -> count-1; entry 0, exit count-1. */
static cg_cfg_t *make_chain(size_t count, bool mark_opaque) {
    synth_builder_t builder;
    if (!synth_init(&builder, count)) {
        return NULL;
    }
    bool built = true;
    for (size_t idx = 0; idx + 1 < count && built; idx++) {
        built = synth_edge(&builder, idx, idx + 1, CG_CFG_EDGE_UNCOND);
    }
    if (built && mark_opaque && count > 1) {
        builder.cfg.blocks[1].is_opaque = true;
    }
    if (built) {
        builder.cfg.blocks[0].is_entry = true;
        builder.cfg.blocks[count - 1].is_exit = true;
    }
    cg_cfg_t *cfg = built ? synth_publish(&builder) : NULL;
    if (cfg == NULL) {
        synth_discard(&builder);
    }
    return cfg;
}

/* Diamond: 0 -TRUE-> 1, 0 -FALSE-> 2, 1 -> 3, 2 -> 3; entry 0, exit 3. */
static cg_cfg_t *make_diamond(void) {
    synth_builder_t builder;
    if (!synth_init(&builder, 4)) {
        return NULL;
    }
    bool built_ok = synth_edge(&builder, 0, 1, CG_CFG_EDGE_TRUE) &&
                    synth_edge(&builder, 0, 2, CG_CFG_EDGE_FALSE) &&
                    synth_edge(&builder, 1, 3, CG_CFG_EDGE_UNCOND) &&
                    synth_edge(&builder, 2, 3, CG_CFG_EDGE_UNCOND);
    if (built_ok) {
        builder.cfg.blocks[0].is_entry = true;
        builder.cfg.blocks[3].is_exit = true;
    }
    cg_cfg_t *cfg = built_ok ? synth_publish(&builder) : NULL;
    if (cfg == NULL) {
        synth_discard(&builder);
    }
    return cfg;
}

/* Loop: 0 -> 1 (header); 1 -TRUE-> 2 (body); 1 -FALSE-> 3 (exit); 2 -> 1. */
static cg_cfg_t *make_loop(void) {
    synth_builder_t builder;
    if (!synth_init(&builder, 4)) {
        return NULL;
    }
    bool built_ok = synth_edge(&builder, 0, 1, CG_CFG_EDGE_UNCOND) &&
                    synth_edge(&builder, 1, 2, CG_CFG_EDGE_TRUE) &&
                    synth_edge(&builder, 1, 3, CG_CFG_EDGE_FALSE) &&
                    synth_edge(&builder, 2, 1, CG_CFG_EDGE_UNCOND);
    if (built_ok) {
        builder.cfg.blocks[0].is_entry = true;
        builder.cfg.blocks[3].is_exit = true;
    }
    cg_cfg_t *cfg = built_ok ? synth_publish(&builder) : NULL;
    if (cfg == NULL) {
        synth_discard(&builder);
    }
    return cfg;
}

/* Self-looping block: 0 -> 1; 1 -> 1; 1 -> 2 (exit). */
static cg_cfg_t *make_self_loop(void) {
    synth_builder_t builder;
    if (!synth_init(&builder, 3)) {
        return NULL;
    }
    bool built_ok = synth_edge(&builder, 0, 1, CG_CFG_EDGE_UNCOND) &&
                    synth_edge(&builder, 1, 1, CG_CFG_EDGE_UNCOND) &&
                    synth_edge(&builder, 1, 2, CG_CFG_EDGE_UNCOND);
    if (built_ok) {
        builder.cfg.blocks[0].is_entry = true;
        builder.cfg.blocks[2].is_exit = true;
    }
    cg_cfg_t *cfg = built_ok ? synth_publish(&builder) : NULL;
    if (cfg == NULL) {
        synth_discard(&builder);
    }
    return cfg;
}

/* Nested loops: 0 -> 1 (outer header); 1 -TRUE-> 2 (outer body);
 * 1 -FALSE-> 6 (exit); 2 -> 3 (inner header); 3 -TRUE-> 4 (inner body);
 * 3 -FALSE-> 5 (inner exit); 4 -> 3 (inner back edge); 5 -> 1 (outer back
 * edge). Entry 0, exit 6. */
static cg_cfg_t *make_nested_loops(void) {
    synth_builder_t builder;
    if (!synth_init(&builder, 7)) {
        return NULL;
    }
    bool built_ok = synth_edge(&builder, 0, 1, CG_CFG_EDGE_UNCOND) &&
                    synth_edge(&builder, 1, 2, CG_CFG_EDGE_TRUE) &&
                    synth_edge(&builder, 1, 6, CG_CFG_EDGE_FALSE) &&
                    synth_edge(&builder, 2, 3, CG_CFG_EDGE_UNCOND) &&
                    synth_edge(&builder, 3, 4, CG_CFG_EDGE_TRUE) &&
                    synth_edge(&builder, 3, 5, CG_CFG_EDGE_FALSE) &&
                    synth_edge(&builder, 4, 3, CG_CFG_EDGE_UNCOND) &&
                    synth_edge(&builder, 5, 1, CG_CFG_EDGE_UNCOND);
    if (built_ok) {
        builder.cfg.blocks[0].is_entry = true;
        builder.cfg.blocks[6].is_exit = true;
    }
    cg_cfg_t *cfg = built_ok ? synth_publish(&builder) : NULL;
    if (cfg == NULL) {
        synth_discard(&builder);
    }
    return cfg;
}

/* --- Bitmask lattice helpers --- */

static bool mask_init(void *state, void *user) {
    (void)user;
    memset(state, 0, sizeof(uint64_t));
    return true;
}

static bool failing_init(void *state, void *user) {
    (void)state;
    (void)user;
    return false;
}

/* OUT = IN | (1 << block_index): every block contributes its own bit. */
static void mask_transfer(const void *in_state, void *out_state, const cg_cfg_block_t *block,
                          void *user) {
    (void)user;
    uint64_t in_mask;
    uint64_t out_mask;
    memcpy(&in_mask, in_state, sizeof(in_mask));
    out_mask = in_mask | ((uint64_t)1 << (block->index % 64));
    memcpy(out_state, &out_mask, sizeof(out_mask));
}

static bool mask_merge(void *dst_state, const void *src_state, void *user) {
    (void)user;
    uint64_t dst_mask;
    uint64_t src_mask;
    memcpy(&dst_mask, dst_state, sizeof(dst_mask));
    memcpy(&src_mask, src_state, sizeof(src_mask));
    uint64_t merged = dst_mask | src_mask;
    memcpy(dst_state, &merged, sizeof(merged));
    return merged != dst_mask;
}

static uint64_t state_mask(const cg_df_solution_t *solution, size_t block_idx) {
    uint64_t mask = 0;
    memcpy(&mask, (const char *)solution->states + (block_idx * solution->state_size),
           sizeof(mask));
    return mask;
}

/* --- Meet (top-initialized) lattice helpers --- */

/* Top of the two-bit universe: every bit present. */
#define MEET_TOP ((uint64_t)0x3)

static bool meet_init(void *state, void *user) {
    (void)user;
    uint64_t top = MEET_TOP;
    memcpy(state, &top, sizeof(top));
    return true;
}

/* The body block (index 2) kills bit 1; every other block preserves its
 * input state unchanged. */
static void meet_transfer(const void *in_state, void *out_state, const cg_cfg_block_t *block,
                          void *user) {
    (void)user;
    uint64_t mask;
    memcpy(&mask, in_state, sizeof(mask));
    if (block->index == 2) {
        mask &= ~(uint64_t)0x2;
    }
    memcpy(out_state, &mask, sizeof(mask));
}

static bool meet_merge(void *dst_state, const void *src_state, void *user) {
    (void)user;
    uint64_t dst_mask;
    uint64_t src_mask;
    memcpy(&dst_mask, dst_state, sizeof(dst_mask));
    memcpy(&src_mask, src_state, sizeof(src_mask));
    uint64_t merged = dst_mask & src_mask;
    memcpy(dst_state, &merged, sizeof(merged));
    return merged != dst_mask;
}

static void fill_meet_analysis(cg_df_analysis_t *analysis) {
    memset(analysis, 0, sizeof(*analysis));
    analysis->direction = CG_DF_FORWARD;
    analysis->state_size = sizeof(uint64_t);
    analysis->init = meet_init;
    analysis->transfer = meet_transfer;
    analysis->merge = meet_merge;
}

/* --- Walk tests --- */

typedef struct visit_log {
    size_t items[16];
    size_t count;
} visit_log_t;

static bool log_visitor(size_t block, void *user) {
    visit_log_t *log = (visit_log_t *)user;
    if (log->count < 16) {
        log->items[log->count] = block;
    }
    log->count++;
    return true;
}

static bool reject_visitor(size_t block, void *user) {
    (void)block;
    (void)user;
    return false;
}

static int test_walk_invalid_inputs(cg_test_runner_t *runner) {
    cg_cfg_t *cfg = make_chain(4, false);
    visit_log_t log;
    memset(&log, 0, sizeof(log));
    bool cfg_ok = cfg != NULL;
    bool null_cfg_rejected = cfg_ok && cg_cfg_walk(NULL, CG_DF_FORWARD, 0, log_visitor, &log) == 0;
    bool null_visitor_rejected = cfg_ok && cg_cfg_walk(cfg, CG_DF_FORWARD, 0, NULL, &log) == 0;
    bool oob_start_rejected =
        cfg_ok && cg_cfg_walk(cfg, CG_DF_FORWARD, cfg->block_count, log_visitor, &log) == 0;
    cg_cfg_free(cfg);

    CG_TEST_ASSERT(runner, cfg_ok);
    CG_TEST_ASSERT(runner, null_cfg_rejected);
    CG_TEST_ASSERT(runner, null_visitor_rejected);
    CG_TEST_ASSERT(runner, oob_start_rejected);
    return 0;
}

static int test_walk_forward_and_backward(cg_test_runner_t *runner) {
    cg_cfg_t *cfg = make_chain(4, false);
    visit_log_t forward;
    visit_log_t backward;
    memset(&forward, 0, sizeof(forward));
    memset(&backward, 0, sizeof(backward));
    bool cfg_ok = cfg != NULL;
    size_t forward_visits =
        cfg_ok ? cg_cfg_walk(cfg, CG_DF_FORWARD, cfg->entry, log_visitor, &forward) : 0;
    size_t backward_visits =
        cfg_ok ? cg_cfg_walk(cfg, CG_DF_BACKWARD, cfg->exit, log_visitor, &backward) : 0;
    bool forward_ok =
        forward_visits == 4 && forward.count == 4 && forward.items[0] == 0 && forward.items[3] == 3;
    bool backward_ok = backward_visits == 4 && backward.count == 4 && backward.items[0] == 3 &&
                       backward.items[3] == 0;
    cg_cfg_free(cfg);

    CG_TEST_ASSERT(runner, cfg_ok);
    CG_TEST_ASSERT(runner, forward_ok);
    CG_TEST_ASSERT(runner, backward_ok);
    return 0;
}

/* A join block is visited once even when two edges lead into it. */
static int test_walk_diamond_joins_once(cg_test_runner_t *runner) {
    cg_cfg_t *cfg = make_diamond();
    visit_log_t log;
    memset(&log, 0, sizeof(log));
    bool cfg_ok = cfg != NULL;
    size_t visits = cfg_ok ? cg_cfg_walk(cfg, CG_DF_FORWARD, cfg->entry, log_visitor, &log) : 0;
    size_t join_visits = 0;
    for (size_t idx = 0; idx < log.count; idx++) {
        join_visits += log.items[idx] == 3;
    }
    bool joined_once = visits == 4 && log.count == 4 && join_visits == 1;
    cg_cfg_free(cfg);

    CG_TEST_ASSERT(runner, cfg_ok);
    CG_TEST_ASSERT(runner, joined_once);
    return 0;
}

static int test_walk_unreachable_and_early_stop(cg_test_runner_t *runner) {
    /* Chain of 3 plus an isolated block 3 that no edge reaches. */
    synth_builder_t builder;
    bool init_ok = synth_init(&builder, 4);
    bool built_ok = init_ok && synth_edge(&builder, 0, 1, CG_CFG_EDGE_UNCOND) &&
                    synth_edge(&builder, 1, 2, CG_CFG_EDGE_UNCOND);
    if (built_ok) {
        builder.cfg.blocks[0].is_entry = true;
        builder.cfg.blocks[2].is_exit = true;
    }
    cg_cfg_t *cfg = built_ok ? synth_publish(&builder) : NULL;
    if (cfg == NULL) {
        synth_discard(&builder);
    }

    visit_log_t log;
    memset(&log, 0, sizeof(log));
    bool cfg_ok = cfg != NULL;
    size_t visits = cfg_ok ? cg_cfg_walk(cfg, CG_DF_FORWARD, cfg->entry, log_visitor, &log) : 0;
    size_t saw_isolated = 0;
    for (size_t idx = 0; idx < log.count; idx++) {
        saw_isolated += log.items[idx] == 3;
    }
    bool skipped_isolated = visits == 3 && log.count == 3 && saw_isolated == 0;
    size_t stopped_visits =
        cfg_ok ? cg_cfg_walk(cfg, CG_DF_FORWARD, cfg->entry, reject_visitor, NULL) : 0;
    cg_cfg_free(cfg);

    CG_TEST_ASSERT(runner, cfg_ok);
    CG_TEST_ASSERT(runner, skipped_isolated);
    CG_TEST_ASSERT(runner, stopped_visits == 0);
    return 0;
}

/* --- Solver tests --- */

static void fill_analysis(cg_df_analysis_t *analysis, cg_df_direction_t direction) {
    memset(analysis, 0, sizeof(*analysis));
    analysis->direction = direction;
    analysis->state_size = sizeof(uint64_t);
    analysis->init = mask_init;
    analysis->transfer = mask_transfer;
    analysis->merge = mask_merge;
}

static int test_solve_invalid_inputs(cg_test_runner_t *runner) {
    cg_cfg_t *cfg = make_chain(3, false);
    cg_cfg_t *bad_entry = make_chain(3, false);
    cg_df_analysis_t analysis;
    fill_analysis(&analysis, CG_DF_FORWARD);
    bool cfgs_ok = cfg != NULL && bad_entry != NULL;
    if (cfgs_ok) {
        bad_entry->entry = bad_entry->block_count;
    }

    bool null_cfg_rejected = cg_df_solve(NULL, &analysis) == NULL;
    bool null_analysis_rejected = cfgs_ok && cg_df_solve(cfg, NULL) == NULL;
    cg_df_analysis_t broken = analysis;
    broken.state_size = 0;
    bool zero_size_rejected = cfgs_ok && cg_df_solve(cfg, &broken) == NULL;
    broken = analysis;
    broken.init = NULL;
    bool missing_init_rejected = cfgs_ok && cg_df_solve(cfg, &broken) == NULL;
    broken = analysis;
    broken.transfer = NULL;
    bool missing_transfer_rejected = cfgs_ok && cg_df_solve(cfg, &broken) == NULL;
    broken = analysis;
    broken.init = failing_init;
    bool failing_init_rejected = cfgs_ok && cg_df_solve(cfg, &broken) == NULL;
    bool bad_entry_rejected = cfgs_ok && cg_df_solve(bad_entry, &analysis) == NULL;

    cg_cfg_free(cfg);
    cg_cfg_free(bad_entry);

    CG_TEST_ASSERT(runner, cfgs_ok);
    CG_TEST_ASSERT(runner, null_cfg_rejected);
    CG_TEST_ASSERT(runner, null_analysis_rejected);
    CG_TEST_ASSERT(runner, zero_size_rejected);
    CG_TEST_ASSERT(runner, missing_init_rejected);
    CG_TEST_ASSERT(runner, missing_transfer_rejected);
    CG_TEST_ASSERT(runner, failing_init_rejected);
    CG_TEST_ASSERT(runner, bad_entry_rejected);
    return 0;
}

static int test_solve_forward_diamond(cg_test_runner_t *runner) {
    cg_cfg_t *cfg = make_diamond();
    cg_df_analysis_t analysis;
    fill_analysis(&analysis, CG_DF_FORWARD);
    bool cfg_ok = cfg != NULL;
    cg_df_solution_t *solution = cfg_ok ? cg_df_solve(cfg, &analysis) : NULL;

    bool converged = solution != NULL && solution->converged && solution->iterations > 0;
    /* Every block on a path from the entry contributes its bit downstream. */
    bool masks_ok = converged && state_mask(solution, 0) == 0x1 && state_mask(solution, 1) == 0x3 &&
                    state_mask(solution, 2) == 0x5 && state_mask(solution, 3) == 0xF;
    cg_df_solution_free(solution);
    cg_cfg_free(cfg);

    CG_TEST_ASSERT(runner, cfg_ok);
    CG_TEST_ASSERT(runner, converged);
    CG_TEST_ASSERT(runner, masks_ok);
    return 0;
}

/*
 * Backward from the exit: block bits flow against the edges, so block 0's
 * bit never reaches block 1 (0 is not a successor of 1), while everything
 * after block 1 does.
 */
static int test_solve_backward_loop(cg_test_runner_t *runner) {
    cg_cfg_t *cfg = make_loop();
    cg_df_analysis_t analysis;
    fill_analysis(&analysis, CG_DF_BACKWARD);
    bool cfg_ok = cfg != NULL;
    cg_df_solution_t *solution = cfg_ok ? cg_df_solve(cfg, &analysis) : NULL;

    bool converged = solution != NULL && solution->converged;
    bool masks_ok = converged && state_mask(solution, 3) == 0x8 && state_mask(solution, 2) == 0xE &&
                    state_mask(solution, 1) == 0xE && state_mask(solution, 0) == 0xF;
    cg_df_solution_free(solution);
    cg_cfg_free(cfg);

    CG_TEST_ASSERT(runner, cfg_ok);
    CG_TEST_ASSERT(runner, converged);
    CG_TEST_ASSERT(runner, masks_ok);
    return 0;
}

static int test_solve_default_merge_and_opaque(cg_test_runner_t *runner) {
    /* Chain with an opaque middle block; no merge callback (default). */
    cg_cfg_t *cfg = make_chain(4, true);
    cg_df_analysis_t analysis;
    fill_analysis(&analysis, CG_DF_FORWARD);
    analysis.merge = NULL;
    bool cfg_ok = cfg != NULL && cfg->blocks[1].is_opaque;
    cg_df_solution_t *solution = cfg_ok ? cg_df_solve(cfg, &analysis) : NULL;

    bool converged = solution != NULL && solution->converged;
    /* The opaque block keeps its fall-through edge, so bits flow through. */
    bool masks_ok = converged && state_mask(solution, 0) == 0x1 && state_mask(solution, 1) == 0x3 &&
                    state_mask(solution, 2) == 0x7 && state_mask(solution, 3) == 0xF;
    cg_df_solution_free(solution);
    cg_cfg_free(cfg);

    CG_TEST_ASSERT(runner, cfg_ok);
    CG_TEST_ASSERT(runner, converged);
    CG_TEST_ASSERT(runner, masks_ok);
    return 0;
}

static int test_solve_max_steps_cap(cg_test_runner_t *runner) {
    cg_cfg_t *cfg = make_loop();
    cg_df_analysis_t analysis;
    fill_analysis(&analysis, CG_DF_FORWARD);
    analysis.max_steps = 1;
    bool cfg_ok = cfg != NULL;

    cg_df_solution_t *capped = cfg_ok ? cg_df_solve(cfg, &analysis) : NULL;
    bool cap_respected = capped != NULL && !capped->converged && capped->iterations == 1;
    cg_df_solution_free(capped);

    /* The uncapped run converges and needs more steps than the cap allows. */
    analysis.max_steps = 0;
    cg_df_solution_t *full = cfg_ok ? cg_df_solve(cfg, &analysis) : NULL;
    bool uncapped_ok = full != NULL && full->converged && full->iterations > 1;
    cg_df_solution_free(full);
    cg_cfg_free(cfg);

    CG_TEST_ASSERT(runner, cfg_ok);
    CG_TEST_ASSERT(runner, cap_respected);
    CG_TEST_ASSERT(runner, uncapped_ok);
    return 0;
}

/* Cyclic fixed points terminate deterministically: a self-looping block
 * converges, two runs agree exactly, and the loop's own bit joins the
 * input side at the header. */
static int test_solve_self_loop(cg_test_runner_t *runner) {
    cg_cfg_t *cfg = make_self_loop();
    cg_df_analysis_t analysis;
    fill_analysis(&analysis, CG_DF_FORWARD);
    bool cfg_ok = cfg != NULL;

    cg_df_solution_t *first = cfg_ok ? cg_df_solve(cfg, &analysis) : NULL;
    cg_df_solution_t *second = cfg_ok ? cg_df_solve(cfg, &analysis) : NULL;
    bool converged = first != NULL && first->converged && second != NULL && second->converged;
    bool identical = converged && first->iterations == second->iterations;
    for (size_t block = 0; block < cfg->block_count && identical; block++) {
        identical = state_mask(first, block) == state_mask(second, block);
    }
    /* The self-loop feeds block 1's own bit back into its input. */
    bool masks_ok = identical && state_mask(first, 0) == 0x1 && state_mask(first, 1) == 0x3 &&
                    state_mask(first, 2) == 0x7;
    cg_df_solution_free(second);
    cg_df_solution_free(first);
    cg_cfg_free(cfg);

    CG_TEST_ASSERT(runner, cfg_ok);
    CG_TEST_ASSERT(runner, converged);
    CG_TEST_ASSERT(runner, identical);
    CG_TEST_ASSERT(runner, masks_ok);
    return 0;
}

/* Nested loops converge to the same states on every run, and every block's
 * bit reaches the exit: the back edges feed the headers, so no block is cut
 * off from the exit by the loop structure. */
static int test_solve_nested_loops_deterministic(cg_test_runner_t *runner) {
    cg_cfg_t *cfg = make_nested_loops();
    cg_df_analysis_t analysis;
    fill_analysis(&analysis, CG_DF_FORWARD);
    bool cfg_ok = cfg != NULL;

    cg_df_solution_t *first = cfg_ok ? cg_df_solve(cfg, &analysis) : NULL;
    cg_df_solution_t *second = cfg_ok ? cg_df_solve(cfg, &analysis) : NULL;
    bool converged = first != NULL && first->converged && second != NULL && second->converged;
    bool identical = converged && first->iterations == second->iterations;
    for (size_t block = 0; block < cfg->block_count && identical; block++) {
        identical = state_mask(first, block) == state_mask(second, block);
    }
    bool masks_ok = identical && state_mask(first, 0) == 0x1 && state_mask(first, 6) == 0x7F;
    cg_df_solution_free(second);
    cg_df_solution_free(first);
    cg_cfg_free(cfg);

    CG_TEST_ASSERT(runner, cfg_ok);
    CG_TEST_ASSERT(runner, converged);
    CG_TEST_ASSERT(runner, identical);
    CG_TEST_ASSERT(runner, masks_ok);
    return 0;
}

/* A top-initialized meet analysis over the loop: the body kills bit 1, and
 * the meet at the header's back-edge join removes it there — a bit survives
 * only where every incoming path preserves it. The first processing pass
 * propagates even where transfers preserve the initial state; without it a
 * meet analysis never refines its successors and every block stays at top. */
static int test_solve_meet_merge_loop(cg_test_runner_t *runner) {
    cg_cfg_t *cfg = make_loop();
    cg_df_analysis_t analysis;
    fill_meet_analysis(&analysis);
    bool cfg_ok = cfg != NULL;

    cg_df_solution_t *first = cfg_ok ? cg_df_solve(cfg, &analysis) : NULL;
    cg_df_solution_t *second = cfg_ok ? cg_df_solve(cfg, &analysis) : NULL;
    bool converged = first != NULL && first->converged && second != NULL && second->converged;
    /* The entry preserves both bits; the header meets the entry's top with
     * the back edge's killed state, so bit 1 dies at the header and
     * everywhere downstream. */
    bool masks_ok = converged && state_mask(first, 0) == MEET_TOP && state_mask(first, 1) == 0x1 &&
                    state_mask(first, 2) == 0x1 && state_mask(first, 3) == 0x1;
    bool identical = converged && state_mask(first, 1) == state_mask(second, 1) &&
                     state_mask(first, 3) == state_mask(second, 3);
    cg_df_solution_free(second);
    cg_df_solution_free(first);
    cg_cfg_free(cfg);

    CG_TEST_ASSERT(runner, cfg_ok);
    CG_TEST_ASSERT(runner, converged);
    CG_TEST_ASSERT(runner, masks_ok);
    CG_TEST_ASSERT(runner, identical);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0};
    CG_TEST_RUN(&runner, test_walk_invalid_inputs);
    CG_TEST_RUN(&runner, test_walk_forward_and_backward);
    CG_TEST_RUN(&runner, test_walk_diamond_joins_once);
    CG_TEST_RUN(&runner, test_walk_unreachable_and_early_stop);
    CG_TEST_RUN(&runner, test_solve_invalid_inputs);
    CG_TEST_RUN(&runner, test_solve_forward_diamond);
    CG_TEST_RUN(&runner, test_solve_backward_loop);
    CG_TEST_RUN(&runner, test_solve_default_merge_and_opaque);
    CG_TEST_RUN(&runner, test_solve_max_steps_cap);
    CG_TEST_RUN(&runner, test_solve_self_loop);
    CG_TEST_RUN(&runner, test_solve_nested_loops_deterministic);
    CG_TEST_RUN(&runner, test_solve_meet_merge_loop);

    (void)fprintf(stdout, "unit_worklist: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}

// NOLINTEND(readability-function-cognitive-complexity)