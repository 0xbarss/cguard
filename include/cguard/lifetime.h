#ifndef CGUARD_LIFETIME_H
#define CGUARD_LIFETIME_H

#include "cguard/diagnostic.h"
#include "cguard/ir.h"
#include "cguard/ownership.h"

#include <stdbool.h>
#include <stddef.h>

/*
 * Reference lifetime analysis: the liveness facts that terminate borrows at
 * their last use (non-lexical lifetimes) and the dangling-reference facts
 * where a returned pointer references storage whose lifetime ends with the
 * function.
 *
 * The layer implements the lifetime policy (see the project specification):
 * a borrow's lifetime follows actual use rather than lexical scope, and a
 * pointer must not outlive the storage it references.
 *
 * Liveness facts. Every variable occurrence in every expression position of
 * a reachable block is recorded (an occurrence conservatively extends a
 * borrow region rather than killing it — a reassignment ending a borrow
 * early is a documented refinement). From the occurrences, per-variable
 * block liveness is computed: a variable is live-in at a block when some
 * path starting at the block contains an occurrence of it (a backward
 * worklist over the CFG; occurrences in all positions — reads, writes,
 * address-of operands — count as uses, so the liveness over-approximates
 * the true use sets and every termination it justifies is sound). The
 * borrow layer consumes these facts to end borrows at their last use.
 *
 * Dangling facts. A return statement whose value resolves to local storage
 * records a dangling reference: the returned pointer references the storage
 * of a local variable or parameter, whose lifetime ends when the function
 * returns. Two resolutions are recognized:
 *  - direct: `return &v;` — the address-of of a variable references that
 *    variable's stack object (the points-to layer models address-taken
 *    variables as stack objects carrying the subject variable);
 *  - via set: the returned value's base variable points-to set (block-exit
 *    state — the documented block-granularity boundary shared with the
 *    detectors) contains a stack object whose subject is a local or
 *    parameter of the returned-from function.
 *
 * Known limitations (documented boundaries of this layer):
 *  - A return of a freed heap resource is not diagnosed here: the dangling
 *    check covers storage whose lifetime ends at function exit; release-
 *    based dangling overlaps the use-after-free detector's territory.
 *  - Interprocedural dangling (a caller using a pointer the callee
 *    returned) is escape/summary territory, not this layer.
 *  - Field-slot returns (`return &s.f;` for a local struct) record nothing:
 *    only the direct stack object of a local or parameter is resolved.
 *  - Reassignment-kill is not modeled: an occurrence extends a borrow
 *    region even when it overwrites the pointer (conservative direction).
 *  - Block-exit points-to granularity applies to the set-based resolution
 *    (the same boundary the detectors document); the direct address-of
 *    resolution carries no approximation.
 *  - Per-function isolation (the points-to flow contract): liveness and
 *    dangling facts never cross function boundaries.
 */

/* --- Dangling kinds --- */

typedef enum cg_lifetime_dangling_kind {
    /* The returned pointer references the storage of a local variable or
     * parameter of the returned-from function: its lifetime ends at the
     * function's exit. */
    CG_LIFETIME_DANGLING_LOCAL = 0,
} cg_lifetime_dangling_kind_t;

/*
 * One dangling-reference fact: a return statement whose value resolves to
 * local storage. `variable` is the subject of the referenced storage (the
 * local or parameter whose stack object the returned pointer references);
 * `function`/`block`/`stmt_index` locate the return; `site` is the return
 * statement's source span.
 */
typedef struct cg_lifetime_dangling {
    cg_lifetime_dangling_kind_t kind;
    size_t function;
    size_t block;
    size_t stmt_index;
    const cg_ir_variable_t *variable;
    cg_ir_span_t site;
} cg_lifetime_dangling_t;

/* Per-function liveness data (occurrence positions and live-in sets);
 * opaque to consumers. */
typedef struct lt_function lt_function_t;

/*
 * The lifetime facts of one ownership inference: the per-function liveness
 * data and the dangling-reference facts in detection order (function order,
 * block order, statement order, resolution order). All solution data
 * borrows the ownership inference (and behind it the module and the
 * points-to solution); everything remains valid until
 * cg_lifetime_solution_free is called.
 */
typedef struct cg_lifetime_solution {
    /* Borrowed ownership inference the facts were built from. */
    const cg_own_solution_t *ownership;
    /* Per-function liveness data, indexed like module functions (NULL when
     * the function has no CFG or no occurrences). */
    lt_function_t **functions;
    size_t function_count;
    /* Dangling-reference facts in detection order. */
    cg_lifetime_dangling_t *dangling;
    size_t dangling_count;
} cg_lifetime_solution_t;

/*
 * Builds the lifetime facts over `ownership`: every reachable block's
 * statements are walked, every variable occurrence is recorded, the
 * per-variable liveness is computed by backward propagation over each
 * function's CFG, and every return resolving to local storage records a
 * dangling-reference fact.
 *
 * Returns NULL when `ownership` is NULL, its points-to solution is NULL, or
 * memory allocation fails.
 */
cg_lifetime_solution_t *cg_lifetime_solve(const cg_own_solution_t *ownership);

/* Releases solution-owned storage; the ownership inference, points-to
 * solution, and CFGs stay owned by their creators. */
void cg_lifetime_solution_free(cg_lifetime_solution_t *solution);

/*
 * Liveness queries over the occurrence facts (the non-lexical termination
 * evidence):
 *  - `cg_lifetime_used_at_or_after` — `variable` occurs in an expression at
 *    statement `stmt_index` or later of `block` (the statement positions
 *    within a block are exact);
 *  - `cg_lifetime_used_after_block` — some path from a successor of `block`
 *    contains an occurrence of `variable` (the variable is used after the
 *    block completes; loop back-edges are covered by the fixed point).
 * Both return false for invalid input, an unknown variable, or a variable
 * the function never mentions.
 */
bool cg_lifetime_used_at_or_after(const cg_lifetime_solution_t *lifetimes, size_t function,
                                  const cg_ir_variable_t *variable, size_t block,
                                  size_t stmt_index);

bool cg_lifetime_used_after_block(const cg_lifetime_solution_t *lifetimes, size_t function,
                                  const cg_ir_variable_t *variable, size_t block);

/* Number of dangling-reference facts recorded. */
size_t cg_lifetime_dangling_count(const cg_lifetime_solution_t *lifetimes);

/*
 * Returns the dangling fact at `index` (detection order), or NULL for
 * invalid input or an out-of-range index.
 */
const cg_lifetime_dangling_t *cg_lifetime_dangling_at(const cg_lifetime_solution_t *lifetimes,
                                                      size_t index);

/*
 * Scans `lifetimes` and returns the report of the findings it produced, in
 * deterministic emission order. Every finding is a native C lifetime
 * defect (the returned pointer references storage that ends at the
 * function's exit): kind CG_DIAG_DANGLING_REFERENCE, severity Error,
 * category CG_DIAG_CATEGORY_NATIVE, confidence Proven under model. The
 * report borrows the ownership inference behind the solution. Returns NULL
 * when `lifetimes` is NULL or memory allocation fails. A solution without
 * dangling facts yields a valid report with zero findings.
 */
cg_diag_report_t *cg_lifetime_scan(const cg_lifetime_solution_t *lifetimes);

#endif /* CGUARD_LIFETIME_H */