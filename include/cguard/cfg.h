#ifndef CGUARD_CFG_H
#define CGUARD_CFG_H

#include "cguard/ir.h"

#include <stdbool.h>
#include <stddef.h>

/*
 * Per-function control-flow graphs (CFGs) built over the IR.
 *
 * cg_cfg_build() lowers one cg_ir_function_t into basic blocks with explicit
 * successor edges. The CFG borrows IR nodes (the function and its statements)
 * and owns only its own block and edge storage; everything remains valid
 * until cg_cfg_free() is called.
 *
 * Graph model:
 *  - blocks[0] is the entry block (is_entry).
 *  - A function with a body has exactly one unified exit block (is_exit);
 *    every return and every fall-off-the-end flows into it.
 *  - Blocks ending in a conditional statement (if, loop headers, switch)
 *    carry TRUE/FALSE or CASE/DEFAULT edges; every other block carries at
 *    most one UNCOND edge.
 *  - Statements that follow a terminated block (unreachable code after a
 *    return, for example) are placed into fresh blocks with no incoming
 *    edges, which keeps unreachable code visible instead of dropping it.
 *
 * Explicit uncertainty:
 *  - Blocks containing a CG_IR_STMT_UNKNOWN statement (unsupported syntax
 *    such as do-while loops or computed goto) are marked is_opaque: their
 *    internal control flow is not modeled. An opaque block keeps a single
 *    UNCOND fall-through edge so downstream analyses do not silently drop
 *    the path; analyses must treat opaque blocks conservatively.
 *  - Jumps that cannot be resolved to a target block (a goto whose label is
 *    never defined, or break/continue outside any loop in hand-built IR)
 *    terminate their block as opaque with no outgoing edges and increment
 *    unresolved_jump_count.
 *  - Non-local jumps such as setjmp/longjmp appear as ordinary calls in the
 *    IR and are not detectable at this layer; library models handle them in
 *    a later phase.
 */

typedef enum cg_cfg_edge_kind {
    CG_CFG_EDGE_UNCOND = 0,
    CG_CFG_EDGE_TRUE,
    CG_CFG_EDGE_FALSE,
    CG_CFG_EDGE_CASE,
    CG_CFG_EDGE_DEFAULT,
} cg_cfg_edge_kind_t;

typedef struct cg_cfg_edge {
    size_t target;
    cg_cfg_edge_kind_t kind;
} cg_cfg_edge_t;

typedef struct cg_cfg_block {
    size_t index;
    cg_ir_stmt_t **stmts;
    size_t stmt_count;
    /* Span from the first to the last statement; zeroed when empty. */
    cg_ir_span_t span;
    cg_cfg_edge_t *edges;
    size_t edge_count;
    bool is_entry;
    bool is_exit;
    bool is_opaque;
} cg_cfg_block_t;

typedef struct cg_cfg {
    /* Borrowed function the CFG was built from. */
    const cg_ir_function_t *function;
    cg_cfg_block_t *blocks;
    size_t block_count;
    size_t entry;
    size_t exit;
    size_t unresolved_jump_count;
} cg_cfg_t;

/*
 * Builds the CFG for `function`. Returns NULL when `function` is NULL or
 * memory allocation fails. Functions without a body (declarations) produce
 * a single block that is both entry and exit.
 */
cg_cfg_t *cg_cfg_build(const cg_ir_function_t *function);

/* Releases all CFG-owned storage; IR nodes remain owned by the IR module. */
void cg_cfg_free(cg_cfg_t *cfg);

#endif /* CGUARD_CFG_H */