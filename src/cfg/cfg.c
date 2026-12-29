#include "cguard/cfg.h"

#include "cguard/ir.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * CFG construction over IR functions.
 *
 * The builder walks the statement tree once, appending statements into the
 * block that is currently being filled ("current"). Structural statements
 * (if/while/for/switch) close the current block with their branch edges,
 * allocate the blocks they need, and recurse. Break/continue context is
 * tracked on a frame stack (loop and switch frames); goto labels are
 * resolved in a second pass so forward jumps work.
 *
 * All storage is growable arrays owned by the builder or, once published
 * into cg_cfg_t, by the CFG itself. IR nodes are only referenced.
 */

#define CG_CFG_NO_BLOCK ((size_t)-1)

typedef enum cg_cfg_frame_kind {
    CG_CFG_FRAME_LOOP = 0,
    CG_CFG_FRAME_SWITCH,
} cg_cfg_frame_kind_t;

/*
 * Break/continue context. Loop frames answer both break and continue;
 * switch frames only answer break (a break inside a switch leaves the
 * switch), so continue searches downward for the nearest loop frame.
 */
typedef struct cg_cfg_frame {
    cg_cfg_frame_kind_t kind;
    size_t break_target;
    size_t continue_target;
} cg_cfg_frame_t;

typedef struct cg_cfg_pending_goto {
    size_t block;
    const char *label;
} cg_cfg_pending_goto_t;

typedef struct cg_cfg_label_ref {
    const char *label;
    size_t block;
} cg_cfg_label_ref_t;

/* Per-block storage capacities, kept outside the public block struct. */
typedef struct cg_cfg_block_meta {
    size_t stmt_cap;
    size_t edge_cap;
} cg_cfg_block_meta_t;

typedef struct cg_cfg_builder {
    cg_cfg_t *cfg;
    cg_cfg_block_meta_t *meta;
    size_t meta_cap;
    cg_cfg_frame_t *frames;
    size_t frame_count;
    size_t frame_cap;
    cg_cfg_pending_goto_t *pending_gotos;
    size_t pending_count;
    size_t pending_cap;
    cg_cfg_label_ref_t *labels;
    size_t label_count;
    size_t label_cap;
    size_t block_cap;
    size_t current;
    bool current_open;
    bool oom;
} cg_cfg_builder_t;

static bool cg_cfg_emit_stmt(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt);
static bool cg_cfg_emit_if(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt);
static bool cg_cfg_emit_while(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt);
static bool cg_cfg_emit_for(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt);
static bool cg_cfg_emit_switch(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt);

/* Doubles `*capacity` until it fits `needed` items; NULL on failure. */
static void *cg_cfg_grow_array(void *array, size_t *capacity, size_t needed, size_t item_size) {
    if (needed <= *capacity) {
        return array;
    }
    size_t new_cap = *capacity;
    while (new_cap < needed) {
        if (new_cap == 0) {
            new_cap = 4;
        } else if (new_cap > SIZE_MAX / 2) {
            return NULL;
        } else {
            new_cap *= 2;
        }
    }
    if (item_size != 0 && new_cap > SIZE_MAX / item_size) {
        return NULL;
    }
    void *grown = realloc(array, new_cap * item_size);
    if (grown == NULL) {
        return NULL;
    }
    *capacity = new_cap;
    return grown;
}

static void cg_cfg_builder_free(cg_cfg_builder_t *builder) {
    free(builder->meta);
    free(builder->frames);
    free(builder->pending_gotos);
    free(builder->labels);
    builder->meta = NULL;
    builder->frames = NULL;
    builder->pending_gotos = NULL;
    builder->labels = NULL;
}

static size_t cg_cfg_add_block(cg_cfg_builder_t *builder) {
    cg_cfg_t *cfg = builder->cfg;
    size_t needed = cfg->block_count + 1;
    void *grown_blocks =
        cg_cfg_grow_array((void *)cfg->blocks, &builder->block_cap, needed, sizeof(*cfg->blocks));
    if (grown_blocks == NULL) {
        builder->oom = true;
        return CG_CFG_NO_BLOCK;
    }
    cfg->blocks = grown_blocks;
    void *grown_meta = cg_cfg_grow_array((void *)builder->meta, &builder->meta_cap, needed,
                                         sizeof(*builder->meta));
    if (grown_meta == NULL) {
        builder->oom = true;
        return CG_CFG_NO_BLOCK;
    }
    builder->meta = grown_meta;

    cg_cfg_block_t *block = &cfg->blocks[cfg->block_count];
    memset(block, 0, sizeof(*block));
    block->index = cfg->block_count;
    /* Realloc'd meta slots hold garbage until initialized. */
    builder->meta[cfg->block_count].stmt_cap = 0;
    builder->meta[cfg->block_count].edge_cap = 0;
    cfg->block_count++;
    return block->index;
}

static bool cg_cfg_add_edge(cg_cfg_builder_t *builder, size_t block_index, size_t target,
                            cg_cfg_edge_kind_t kind) {
    cg_cfg_block_t *block = &builder->cfg->blocks[block_index];
    cg_cfg_block_meta_t *meta = &builder->meta[block_index];
    if (block->edge_count == meta->edge_cap) {
        void *grown = cg_cfg_grow_array((void *)block->edges, &meta->edge_cap,
                                        block->edge_count + 1, sizeof(*block->edges));
        if (grown == NULL) {
            builder->oom = true;
            return false;
        }
        block->edges = grown;
    }
    block->edges[block->edge_count].target = target;
    block->edges[block->edge_count].kind = kind;
    block->edge_count++;
    return true;
}

static bool cg_cfg_add_stmt(cg_cfg_builder_t *builder, size_t block_index, cg_ir_stmt_t *stmt) {
    cg_cfg_block_t *block = &builder->cfg->blocks[block_index];
    cg_cfg_block_meta_t *meta = &builder->meta[block_index];
    if (block->stmt_count == meta->stmt_cap) {
        void *grown = cg_cfg_grow_array((void *)block->stmts, &meta->stmt_cap,
                                        block->stmt_count + 1, sizeof(*block->stmts));
        if (grown == NULL) {
            builder->oom = true;
            return false;
        }
        block->stmts = (cg_ir_stmt_t **)grown;
    }
    block->stmts[block->stmt_count++] = stmt;
    if (block->stmt_count == 1) {
        block->span = stmt->span;
    } else {
        block->span.end = stmt->span.end;
    }
    return true;
}

/* Returns the unified exit block, creating it on first use. */
static size_t cg_cfg_get_exit(cg_cfg_builder_t *builder) {
    if (builder->cfg->exit != CG_CFG_NO_BLOCK) {
        return builder->cfg->exit;
    }
    size_t block = cg_cfg_add_block(builder);
    if (block == CG_CFG_NO_BLOCK) {
        return CG_CFG_NO_BLOCK;
    }
    builder->cfg->blocks[block].is_exit = true;
    builder->cfg->exit = block;
    return block;
}

static bool cg_cfg_push_frame(cg_cfg_builder_t *builder, cg_cfg_frame_kind_t kind,
                              size_t break_target, size_t continue_target) {
    if (builder->frame_count == builder->frame_cap) {
        void *grown = cg_cfg_grow_array((void *)builder->frames, &builder->frame_cap,
                                        builder->frame_count + 1, sizeof(*builder->frames));
        if (grown == NULL) {
            builder->oom = true;
            return false;
        }
        builder->frames = grown;
    }
    builder->frames[builder->frame_count].kind = kind;
    builder->frames[builder->frame_count].break_target = break_target;
    builder->frames[builder->frame_count].continue_target = continue_target;
    builder->frame_count++;
    return true;
}

static void cg_cfg_pop_frame(cg_cfg_builder_t *builder) {
    if (builder->frame_count > 0) {
        builder->frame_count--;
    }
}

/* Nearest enclosing loop frame's continue target, or CG_CFG_NO_BLOCK when
 * the innermost frames are switches only. */
static size_t cg_cfg_find_continue_target(const cg_cfg_builder_t *builder) {
    for (size_t idx = builder->frame_count; idx > 0; idx--) {
        const cg_cfg_frame_t *frame = &builder->frames[idx - 1];
        if (frame->kind == CG_CFG_FRAME_LOOP) {
            return frame->continue_target;
        }
    }
    return CG_CFG_NO_BLOCK;
}

static bool cg_cfg_remember_label(cg_cfg_builder_t *builder, const char *label, size_t block) {
    if (label == NULL) {
        return true;
    }
    if (builder->label_count == builder->label_cap) {
        void *grown = cg_cfg_grow_array((void *)builder->labels, &builder->label_cap,
                                        builder->label_count + 1, sizeof(*builder->labels));
        if (grown == NULL) {
            builder->oom = true;
            return false;
        }
        builder->labels = grown;
    }
    builder->labels[builder->label_count].label = label;
    builder->labels[builder->label_count].block = block;
    builder->label_count++;
    return true;
}

static size_t cg_cfg_find_label(const cg_cfg_builder_t *builder, const char *label) {
    if (label == NULL) {
        return CG_CFG_NO_BLOCK;
    }
    for (size_t idx = 0; idx < builder->label_count; idx++) {
        if (strcmp(builder->labels[idx].label, label) == 0) {
            return builder->labels[idx].block;
        }
    }
    return CG_CFG_NO_BLOCK;
}

static bool cg_cfg_remember_goto(cg_cfg_builder_t *builder, size_t block, const char *label) {
    if (builder->pending_count == builder->pending_cap) {
        void *grown =
            cg_cfg_grow_array((void *)builder->pending_gotos, &builder->pending_cap,
                              builder->pending_count + 1, sizeof(*builder->pending_gotos));
        if (grown == NULL) {
            builder->oom = true;
            return false;
        }
        builder->pending_gotos = grown;
    }
    builder->pending_gotos[builder->pending_count].block = block;
    builder->pending_gotos[builder->pending_count].label = label;
    builder->pending_count++;
    return true;
}

/* --- Statement emission --- */

/* Opens a fresh block when the current one cannot accept more statements. */
static bool cg_cfg_ensure_open(cg_cfg_builder_t *builder) {
    if (builder->current_open) {
        return true;
    }
    size_t block = cg_cfg_add_block(builder);
    if (block == CG_CFG_NO_BLOCK) {
        return false;
    }
    builder->current = block;
    builder->current_open = true;
    return true;
}

static bool cg_cfg_emit_linear(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt) {
    if (!cg_cfg_ensure_open(builder)) {
        builder->oom = true;
        return false;
    }
    if (!cg_cfg_add_stmt(builder, builder->current, stmt)) {
        return false;
    }
    return true;
}

static bool cg_cfg_emit_return(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt) {
    if (!cg_cfg_emit_linear(builder, stmt)) {
        return false;
    }
    size_t exit_block = cg_cfg_get_exit(builder);
    if (exit_block == CG_CFG_NO_BLOCK) {
        builder->oom = true;
        return false;
    }
    if (!cg_cfg_add_edge(builder, builder->current, exit_block, CG_CFG_EDGE_UNCOND)) {
        return false;
    }
    builder->current_open = false;
    return true;
}

static bool cg_cfg_emit_break(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt) {
    if (!cg_cfg_emit_linear(builder, stmt)) {
        return false;
    }
    if (builder->frame_count > 0) {
        size_t target = builder->frames[builder->frame_count - 1].break_target;
        if (!cg_cfg_add_edge(builder, builder->current, target, CG_CFG_EDGE_UNCOND)) {
            return false;
        }
    } else {
        /* break outside any loop or switch: target unknown, keep the block
         * explicit instead of guessing. */
        builder->cfg->blocks[builder->current].is_opaque = true;
        builder->cfg->unresolved_jump_count++;
    }
    builder->current_open = false;
    return true;
}

static bool cg_cfg_emit_continue(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt) {
    if (!cg_cfg_emit_linear(builder, stmt)) {
        return false;
    }
    size_t target = cg_cfg_find_continue_target(builder);
    if (target != CG_CFG_NO_BLOCK) {
        if (!cg_cfg_add_edge(builder, builder->current, target, CG_CFG_EDGE_UNCOND)) {
            return false;
        }
    } else {
        /* continue without an enclosing loop (possibly across a switch):
         * keep the block explicit instead of guessing. */
        builder->cfg->blocks[builder->current].is_opaque = true;
        builder->cfg->unresolved_jump_count++;
    }
    builder->current_open = false;
    return true;
}

static bool cg_cfg_emit_goto(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt) {
    if (!cg_cfg_emit_linear(builder, stmt)) {
        return false;
    }
    const char *label = stmt->as.goto_stmt.label;
    if (label == NULL) {
        /* Computed goto reaches the IR as an unknown statement; a NULL
         * label here can only come from hand-built IR. */
        builder->cfg->blocks[builder->current].is_opaque = true;
        builder->cfg->unresolved_jump_count++;
        builder->current_open = false;
        return true;
    }
    if (!cg_cfg_remember_goto(builder, builder->current, label)) {
        return false;
    }
    builder->current_open = false;
    return true;
}

static bool cg_cfg_emit_label(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt) {
    size_t label_block = cg_cfg_add_block(builder);
    if (label_block == CG_CFG_NO_BLOCK) {
        return false;
    }
    if (builder->current_open &&
        !cg_cfg_add_edge(builder, builder->current, label_block, CG_CFG_EDGE_UNCOND)) {
        return false;
    }
    if (!cg_cfg_remember_label(builder, stmt->as.label_stmt.label, label_block)) {
        return false;
    }
    builder->current = label_block;
    builder->current_open = true;
    if (!cg_cfg_add_stmt(builder, label_block, stmt)) {
        return false;
    }
    return true;
}

static bool cg_cfg_emit_unknown(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt) {
    if (!cg_cfg_emit_linear(builder, stmt)) {
        return false;
    }
    builder->cfg->blocks[builder->current].is_opaque = true;
    size_t next = cg_cfg_add_block(builder);
    if (next == CG_CFG_NO_BLOCK) {
        return false;
    }
    if (!cg_cfg_add_edge(builder, builder->current, next, CG_CFG_EDGE_UNCOND)) {
        return false;
    }
    builder->current = next;
    builder->current_open = true;
    return true;
}

static bool cg_cfg_emit_stmts(cg_cfg_builder_t *builder, cg_ir_stmt_t *const *stmts, size_t count) {
    for (size_t idx = 0; idx < count && !builder->oom; idx++) {
        if (!cg_cfg_emit_stmt(builder, stmts[idx])) {
            return false;
        }
    }
    return !builder->oom;
}

static bool cg_cfg_emit_block(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt) {
    return cg_cfg_emit_stmts(builder, stmt->as.block.stmts, stmt->as.block.count);
}

static bool cg_cfg_emit_stmt(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt) {
    switch (stmt->kind) {
    case CG_IR_STMT_EMPTY:
        return true;
    case CG_IR_STMT_BLOCK:
        return cg_cfg_emit_block(builder, stmt);
    case CG_IR_STMT_DECL:
    case CG_IR_STMT_ASSIGN:
    case CG_IR_STMT_EXPR:
        return cg_cfg_emit_linear(builder, stmt);
    case CG_IR_STMT_RETURN:
        return cg_cfg_emit_return(builder, stmt);
    case CG_IR_STMT_IF:
        return cg_cfg_emit_if(builder, stmt);
    case CG_IR_STMT_WHILE:
        return cg_cfg_emit_while(builder, stmt);
    case CG_IR_STMT_FOR:
        return cg_cfg_emit_for(builder, stmt);
    case CG_IR_STMT_BREAK:
        return cg_cfg_emit_break(builder, stmt);
    case CG_IR_STMT_CONTINUE:
        return cg_cfg_emit_continue(builder, stmt);
    case CG_IR_STMT_SWITCH:
        return cg_cfg_emit_switch(builder, stmt);
    case CG_IR_STMT_GOTO:
        return cg_cfg_emit_goto(builder, stmt);
    case CG_IR_STMT_LABEL:
        return cg_cfg_emit_label(builder, stmt);
    case CG_IR_STMT_UNKNOWN:
        return cg_cfg_emit_unknown(builder, stmt);
    }
    return true;
}

static bool cg_cfg_emit_if(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt) {
    if (!cg_cfg_emit_linear(builder, stmt)) {
        return false;
    }
    size_t cond_block = builder->current;
    size_t then_block = cg_cfg_add_block(builder);
    if (then_block == CG_CFG_NO_BLOCK) {
        return false;
    }
    cg_ir_stmt_t *else_stmt = stmt->as.if_stmt.else_branch;
    size_t else_block = CG_CFG_NO_BLOCK;
    if (else_stmt != NULL) {
        else_block = cg_cfg_add_block(builder);
        if (else_block == CG_CFG_NO_BLOCK) {
            return false;
        }
    }
    size_t join = cg_cfg_add_block(builder);
    if (join == CG_CFG_NO_BLOCK) {
        return false;
    }
    if (!cg_cfg_add_edge(builder, cond_block, then_block, CG_CFG_EDGE_TRUE) ||
        !cg_cfg_add_edge(builder, cond_block, else_block != CG_CFG_NO_BLOCK ? else_block : join,
                         CG_CFG_EDGE_FALSE)) {
        return false;
    }

    builder->current = then_block;
    builder->current_open = true;
    if (!cg_cfg_emit_stmt(builder, stmt->as.if_stmt.then_branch)) {
        return false;
    }
    bool then_flowed = builder->current_open;
    if (then_flowed && !cg_cfg_add_edge(builder, builder->current, join, CG_CFG_EDGE_UNCOND)) {
        return false;
    }

    bool else_flowed = false;
    if (else_block != CG_CFG_NO_BLOCK) {
        builder->current = else_block;
        builder->current_open = true;
        if (!cg_cfg_emit_stmt(builder, else_stmt)) {
            return false;
        }
        else_flowed = builder->current_open;
        if (else_flowed && !cg_cfg_add_edge(builder, builder->current, join, CG_CFG_EDGE_UNCOND)) {
            return false;
        }
    }

    builder->current = join;
    /* Without an else, the false edge always reaches the join. With one,
     * the join only accepts follow-up statements when a branch flows into
     * it; otherwise the follow-up code is unreachable. */
    builder->current_open = else_block == CG_CFG_NO_BLOCK || then_flowed || else_flowed;
    return true;
}

static bool cg_cfg_emit_while(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt) {
    size_t header = cg_cfg_add_block(builder);
    if (header == CG_CFG_NO_BLOCK) {
        return false;
    }
    if (builder->current_open &&
        !cg_cfg_add_edge(builder, builder->current, header, CG_CFG_EDGE_UNCOND)) {
        return false;
    }
    builder->current = header;
    builder->current_open = true;
    if (!cg_cfg_add_stmt(builder, header, stmt)) {
        return false;
    }
    size_t body = cg_cfg_add_block(builder);
    size_t after = cg_cfg_add_block(builder);
    if (body == CG_CFG_NO_BLOCK || after == CG_CFG_NO_BLOCK) {
        return false;
    }
    if (!cg_cfg_add_edge(builder, header, body, CG_CFG_EDGE_TRUE) ||
        !cg_cfg_add_edge(builder, header, after, CG_CFG_EDGE_FALSE)) {
        return false;
    }
    if (!cg_cfg_push_frame(builder, CG_CFG_FRAME_LOOP, after, header)) {
        return false;
    }
    builder->current = body;
    builder->current_open = true;
    if (!cg_cfg_emit_stmt(builder, stmt->as.while_stmt.body)) {
        return false;
    }
    cg_cfg_pop_frame(builder);
    if (builder->current_open &&
        !cg_cfg_add_edge(builder, builder->current, header, CG_CFG_EDGE_UNCOND)) {
        return false;
    }
    builder->current = after;
    builder->current_open = true;
    return true;
}

/*
 * Links the end of the loop body back toward the header: through the step
 * block when the for statement has one, directly otherwise. The body's end
 * block is whatever `builder->current` points at on entry.
 */
static bool cg_cfg_emit_for_tail(cg_cfg_builder_t *builder, cg_ir_stmt_t *step, size_t header,
                                 size_t step_block) {
    if (step_block == CG_CFG_NO_BLOCK) {
        if (builder->current_open &&
            !cg_cfg_add_edge(builder, builder->current, header, CG_CFG_EDGE_UNCOND)) {
            return false;
        }
        return true;
    }
    if (builder->current_open &&
        !cg_cfg_add_edge(builder, builder->current, step_block, CG_CFG_EDGE_UNCOND)) {
        return false;
    }
    builder->current = step_block;
    builder->current_open = true;
    if (!cg_cfg_emit_stmt(builder, step)) {
        return false;
    }
    if (builder->current_open &&
        !cg_cfg_add_edge(builder, builder->current, header, CG_CFG_EDGE_UNCOND)) {
        return false;
    }
    return true;
}

static bool cg_cfg_emit_for(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt) {
    cg_ir_stmt_t *init = stmt->as.for_stmt.init;
    cg_ir_stmt_t *step = stmt->as.for_stmt.step;
    if (init != NULL && !cg_cfg_emit_stmt(builder, init)) {
        return false;
    }
    size_t header = cg_cfg_add_block(builder);
    if (header == CG_CFG_NO_BLOCK) {
        return false;
    }
    if (builder->current_open &&
        !cg_cfg_add_edge(builder, builder->current, header, CG_CFG_EDGE_UNCOND)) {
        return false;
    }
    builder->current = header;
    builder->current_open = true;
    if (!cg_cfg_add_stmt(builder, header, stmt)) {
        return false;
    }
    size_t body = cg_cfg_add_block(builder);
    size_t step_block = CG_CFG_NO_BLOCK;
    if (step != NULL) {
        step_block = cg_cfg_add_block(builder);
    }
    size_t after = cg_cfg_add_block(builder);
    if (body == CG_CFG_NO_BLOCK || after == CG_CFG_NO_BLOCK ||
        (step != NULL && step_block == CG_CFG_NO_BLOCK)) {
        return false;
    }
    if (!cg_cfg_add_edge(builder, header, body, CG_CFG_EDGE_TRUE) ||
        !cg_cfg_add_edge(builder, header, after, CG_CFG_EDGE_FALSE)) {
        return false;
    }
    if (!cg_cfg_push_frame(builder, CG_CFG_FRAME_LOOP, after,
                           step_block != CG_CFG_NO_BLOCK ? step_block : header)) {
        return false;
    }
    builder->current = body;
    builder->current_open = true;
    if (!cg_cfg_emit_stmt(builder, stmt->as.for_stmt.body)) {
        return false;
    }
    cg_cfg_pop_frame(builder);
    if (!cg_cfg_emit_for_tail(builder, step, header, step_block)) {
        return false;
    }
    builder->current = after;
    builder->current_open = true;
    return true;
}

/*
 * Adds the dispatch edges from the switch condition block to every case
 * block, plus the no-match edge to the block after the switch when the
 * switch has no default case.
 */
static bool cg_cfg_switch_dispatch_edges(cg_cfg_builder_t *builder, size_t cond_block,
                                         const cg_ir_case_t *cases, size_t case_count,
                                         const size_t *case_blocks, size_t after,
                                         bool has_default) {
    for (size_t idx = 0; idx < case_count && !builder->oom; idx++) {
        cg_cfg_edge_kind_t kind =
            cases[idx].value_count == 0 ? CG_CFG_EDGE_DEFAULT : CG_CFG_EDGE_CASE;
        if (!cg_cfg_add_edge(builder, cond_block, case_blocks[idx], kind)) {
            return false;
        }
    }
    if (!builder->oom && !has_default &&
        !cg_cfg_add_edge(builder, cond_block, after, CG_CFG_EDGE_UNCOND)) {
        return false;
    }
    return !builder->oom;
}

/*
 * Fills the case blocks in source order. An unterminated case falls through
 * into the next case block, and the last one into the block after the
 * switch, matching C semantics. *last_flowed records whether the last case
 * fell out of the switch.
 */
static bool cg_cfg_fill_switch_cases(cg_cfg_builder_t *builder, const cg_ir_case_t *cases,
                                     size_t case_count, const size_t *case_blocks, size_t after,
                                     bool *last_flowed) {
    *last_flowed = false;
    for (size_t idx = 0; idx < case_count && !builder->oom; idx++) {
        builder->current = case_blocks[idx];
        builder->current_open = true;
        if (cases[idx].stmt != NULL && !cg_cfg_emit_stmt(builder, cases[idx].stmt)) {
            return false;
        }
        if (builder->current_open) {
            bool is_last = idx + 1 == case_count;
            size_t fallthrough = is_last ? after : case_blocks[idx + 1];
            *last_flowed = is_last;
            if (!cg_cfg_add_edge(builder, builder->current, fallthrough, CG_CFG_EDGE_UNCOND)) {
                return false;
            }
        }
    }
    return !builder->oom;
}

static bool cg_cfg_emit_switch(cg_cfg_builder_t *builder, cg_ir_stmt_t *stmt) {
    if (!cg_cfg_emit_linear(builder, stmt)) {
        return false;
    }
    size_t cond_block = builder->current;
    const cg_ir_case_t *cases = stmt->as.switch_stmt.cases;
    size_t case_count = stmt->as.switch_stmt.case_count;

    size_t *case_blocks = (size_t *)calloc(case_count > 0 ? case_count : 1, sizeof(*case_blocks));
    if (case_blocks == NULL) {
        builder->oom = true;
        return false;
    }
    bool has_default = false;
    for (size_t idx = 0; idx < case_count && !builder->oom; idx++) {
        case_blocks[idx] = cg_cfg_add_block(builder);
        if (case_blocks[idx] == CG_CFG_NO_BLOCK) {
            break;
        }
        if (cases[idx].value_count == 0) {
            has_default = true;
        }
    }
    size_t after = cg_cfg_add_block(builder);
    if (after == CG_CFG_NO_BLOCK || builder->oom) {
        free((void *)case_blocks);
        return false;
    }

    builder->current_open = false;
    bool filled = cg_cfg_switch_dispatch_edges(builder, cond_block, cases, case_count, case_blocks,
                                               after, has_default);
    bool frame_pushed = false;
    if (filled) {
        /* Breaks inside the cases leave the switch, not any enclosing loop. */
        frame_pushed = cg_cfg_push_frame(builder, CG_CFG_FRAME_SWITCH, after, CG_CFG_NO_BLOCK);
        filled = frame_pushed;
    }
    bool last_flowed = false;
    if (filled) {
        filled =
            cg_cfg_fill_switch_cases(builder, cases, case_count, case_blocks, after, &last_flowed);
    }
    if (frame_pushed) {
        cg_cfg_pop_frame(builder);
    }
    free((void *)case_blocks);
    if (!filled || builder->oom) {
        return false;
    }
    builder->current = after;
    /* The block after the switch is reachable when some path leaves it:
     * either no case matched (no default) or the last case fell through. */
    builder->current_open = !has_default || last_flowed;
    return true;
}

/* Links recorded goto sites to their label blocks once the whole body has
 * been walked, so forward jumps resolve as well as backward ones. */
static bool cg_cfg_resolve_gotos(cg_cfg_builder_t *builder) {
    for (size_t idx = 0; idx < builder->pending_count && !builder->oom; idx++) {
        size_t target = cg_cfg_find_label(builder, builder->pending_gotos[idx].label);
        if (target != CG_CFG_NO_BLOCK) {
            if (!cg_cfg_add_edge(builder, builder->pending_gotos[idx].block, target,
                                 CG_CFG_EDGE_UNCOND)) {
                return false;
            }
        } else {
            builder->cfg->blocks[builder->pending_gotos[idx].block].is_opaque = true;
            builder->cfg->unresolved_jump_count++;
        }
    }
    return !builder->oom;
}

static bool cg_cfg_run(cg_cfg_builder_t *builder) {
    cg_cfg_t *cfg = builder->cfg;
    const cg_ir_function_t *function = cfg->function;

    if (function->body == NULL) {
        /* Declaration: a single block that is both entry and exit. */
        size_t block = cg_cfg_add_block(builder);
        if (block == CG_CFG_NO_BLOCK) {
            return false;
        }
        cfg->blocks[block].is_entry = true;
        cfg->blocks[block].is_exit = true;
        cfg->entry = block;
        cfg->exit = block;
        return true;
    }

    cfg->entry = cg_cfg_add_block(builder);
    if (cfg->entry == CG_CFG_NO_BLOCK) {
        return false;
    }
    cfg->blocks[cfg->entry].is_entry = true;
    builder->current = cfg->entry;
    builder->current_open = true;

    if (!cg_cfg_emit_stmt(builder, function->body)) {
        return false;
    }
    if (!cg_cfg_resolve_gotos(builder)) {
        return false;
    }
    if (builder->current_open) {
        size_t exit_block = cg_cfg_get_exit(builder);
        if (exit_block == CG_CFG_NO_BLOCK) {
            return false;
        }
        if (!cg_cfg_add_edge(builder, builder->current, exit_block, CG_CFG_EDGE_UNCOND)) {
            return false;
        }
    }
    if (cfg->exit == CG_CFG_NO_BLOCK) {
        /* Every terminated path (e.g., a stray break): the exit still
         * exists, possibly without incoming edges. */
        if (cg_cfg_get_exit(builder) == CG_CFG_NO_BLOCK) {
            return false;
        }
    }
    return true;
}

cg_cfg_t *cg_cfg_build(const cg_ir_function_t *function) {
    if (function == NULL) {
        return NULL;
    }
    cg_cfg_t *cfg = (cg_cfg_t *)calloc(1, sizeof(*cfg));
    if (cfg == NULL) {
        return NULL;
    }
    cfg->function = function;
    cfg->exit = CG_CFG_NO_BLOCK;

    cg_cfg_builder_t builder;
    memset(&builder, 0, sizeof(builder));
    builder.cfg = cfg;

    bool build_ok = cg_cfg_run(&builder);
    cg_cfg_builder_free(&builder);
    if (!build_ok) {
        cg_cfg_free(cfg);
        return NULL;
    }
    return cfg;
}

void cg_cfg_free(cg_cfg_t *cfg) {
    if (cfg == NULL) {
        return;
    }
    for (size_t idx = 0; idx < cfg->block_count; idx++) {
        free((void *)cfg->blocks[idx].stmts);
        free(cfg->blocks[idx].edges);
    }
    free(cfg->blocks);
    free(cfg);
}