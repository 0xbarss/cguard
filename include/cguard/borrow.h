#ifndef CGUARD_BORROW_H
#define CGUARD_BORROW_H

#include "cguard/diagnostic.h"
#include "cguard/ir.h"
#include "cguard/lifetime.h"
#include "cguard/ownership.h"

#include <stdbool.h>
#include <stddef.h>

/*
 * Borrow analysis: immutable and mutable borrow tracking over the modeled
 * resources, the overlapping-access pairs they produce, and the
 * policy-gated conflict reporting.
 *
 * The layer implements the borrowing policy (see the project
 * specification): multiple simultaneous immutable borrows may be permitted,
 * while an exclusive mutable borrow must not overlap with other conflicting
 * borrows of the same resource. These are CGuard policy rules, not native C
 * language rules, and the diagnostics keep the distinction explicit: a
 * borrow-policy finding is an ownership-policy violation, never a native
 * memory-safety defect.
 *
 * Analysis comes before policy: the solve records the borrow facts — the
 * events and the overlapping pairs — independent of any policy; the scan
 * applies the selected policy to those facts.
 *
 * A borrow event is a dereference-shaped access whose base variable may
 * reference a modeled resource:
 *  - a write access (an assignment whose target is dereference-shaped, such
 *    as `*p = v`, `p->f = v`, or `p[i] = v`) is a mutable borrow;
 *  - a read access (a dereference-shaped expression in value position, such
 *    as `x = *p`) is an immutable borrow.
 *
 * Known limitations (documented boundaries of this layer):
 *  - Borrow termination: with a lifetime solution (`cg_borrow_solve_with_
 *    lifetimes`), a borrow ends at the last use of its pointer variable —
 *    the non-lexical model: a same-block pair conflicts only when the
 *    earlier borrow's variable is still usable at the later access, and a
 *    cross-block pair is kept only when a CFG visit order permits the two
 *    borrows to be simultaneously live. Without one (`cg_borrow_solve`),
 *    liveness is lexical and conservative: a borrow is live from its access
 *    until the end of the function, so an overlap across blocks rests on
 *    block reachability (may semantics).
 *  - Block-granularity points-to: the sets an access is resolved against are
 *    the block's exit states (the same boundary the memory-safety detectors
 *    document); a pointer reassigned later in the block reads at its exit
 *    value.
 *  - Per-function isolation (the points-to flow contract): borrows are
 *    tracked over the resources visible in the function; a resource passed
 *    between functions is unlinked until interprocedural flow arrives.
 *  - Only accesses through named pointer variables are tracked: a
 *    dereference whose base is not a plain variable reference (a call
 *    result, an unresolved pointer) records no event, and a borrow through
 *    a call argument (a contract's borrowed parameter) is not modeled.
 *  - Only modeled heap resources carry borrows: accesses to stack, global,
 *    field, or unknown storage record no event.
 */

/* --- Borrow kinds --- */

typedef enum cg_borrow_kind {
    /* A read access through the pointer (an immutable borrow). */
    CG_BORROW_IMMUTABLE = 0,
    /* A write access through the pointer (a mutable borrow). */
    CG_BORROW_MUTABLE,
} cg_borrow_kind_t;

/* --- Borrow events --- */

/*
 * One borrow event: a dereference-shaped access through a pointer variable
 * that may reference a resource. `variable` is the borrowing pointer
 * variable (the access base resolved by the descent); `resource` is the
 * resource the access may reference; `function`/`block`/`stmt_index` locate
 * the access (the module function index, the block within its CFG, and the
 * statement position within the block's statement list); `site` is the
 * accessing expression's source span.
 */
typedef struct cg_borrow_event {
    cg_borrow_kind_t kind;
    size_t function;
    size_t block;
    size_t stmt_index;
    size_t resource;
    const cg_ir_variable_t *variable;
    cg_ir_span_t site;
} cg_borrow_event_t;

/* --- Overlap pairs --- */

/*
 * The evidence tiers of an overlap pair. Within one basic block the
 * statement order is exact (blocks carry no internal branching), so an
 * overlap recorded in one block's statement order is definite; across
 * blocks a pair rests on block reachability — the borrows may overlap along
 * some path, not provably on every one.
 */
typedef enum cg_borrow_overlap {
    /* Same block, statement order exact. */
    CG_BORROW_OVERLAP_PROVEN = 0,
    /* Different blocks, mutually reachable (a may-overlap). */
    CG_BORROW_OVERLAP_POTENTIAL,
} cg_borrow_overlap_t;

/*
 * A conflicting overlap pair: two borrow events of one resource through
 * different pointer variables where at least one access is a write — the
 * exclusive-borrow rule (a mutable borrow must not overlap with other
 * borrows of the same resource). Immutable-immutable overlaps are permitted
 * by the policy and recorded by nothing. `first`/`second` index into the
 * solution's event list; `second` is the later access in the enumeration
 * order (statement order within a block, block order across blocks).
 */
typedef struct cg_borrow_conflict {
    cg_borrow_overlap_t overlap;
    size_t resource;
    size_t function;
    size_t first;
    size_t second;
} cg_borrow_conflict_t;

/* --- Borrow solution --- */

/*
 * The borrow facts of one ownership inference: the borrow events in
 * enumeration order (function order, block order, statement order) and the
 * overlapping pairs in detection order. All solution data borrows the
 * ownership inference (and behind it the module, the resources, the
 * points-to solution, and the CFGs); everything remains valid until
 * cg_borrow_solution_free is called.
 */
typedef struct cg_borrow_solution {
    /* Borrowed ownership inference the facts were built from. */
    const cg_own_solution_t *ownership;
    /* Borrow events in enumeration order. */
    cg_borrow_event_t *events;
    size_t event_count;
    /* Overlapping pairs in detection order. */
    cg_borrow_conflict_t *conflicts;
    size_t conflict_count;
} cg_borrow_solution_t;

/*
 * Builds the borrow facts over `ownership`: every reachable block's
 * statements are walked in order, dereference-shaped accesses whose base
 * variable may reference a modeled resource record a borrow event, and the
 * events of one resource through different variables are paired when their
 * lifetimes overlap and at least one access is a write.
 *
 * The pairing uses the lexical-conservative lifetime model: a borrow is live
 * from its access until the end of the function, so a pair overlaps when the
 * blocks' mutual reachability permits it (see cg_borrow_solve_with_lifetimes
 * for the liveness-based refinement).
 *
 * Returns NULL when `ownership` is NULL, its points-to solution is NULL, or
 * memory allocation fails. An ownership solution without resources yields a
 * valid solution with zero events and zero conflicts.
 */
cg_borrow_solution_t *cg_borrow_solve(const cg_own_solution_t *ownership);

/*
 * Builds the borrow facts with liveness-based (non-lexical) borrow
 * termination: the same events, but a pair is recorded only when the two
 * borrows may still be simultaneously live at the later access, per the
 * last-use facts of `lifetimes`:
 *  - within one block, the earlier borrow's variable must be usable at the
 *    later access's statement or after the block (statement positions are
 *    exact; the any-occurrence liveness over-approximates true use sets, so
 *    a dropped pair was already unreachable on every path where the two
 *    borrows could overlap);
 *  - across blocks, the pair is kept only when a CFG visit order permits
 *    the overlap: forward reachability with the first borrow's variable
 *    usable at or after the later access, or backward reachability with the
 *    symmetric condition for the second borrow's variable.
 *
 * `lifetimes` must have been built from the same ownership solution (the
 * layer validates the linkage); NULL runs the lexical-conservative model of
 * cg_borrow_solve. Returns NULL when `ownership` is NULL, its points-to
 * solution is NULL, `lifetimes` is foreign to `ownership`, or memory
 * allocation fails.
 */
cg_borrow_solution_t *cg_borrow_solve_with_lifetimes(const cg_own_solution_t *ownership,
                                                     const cg_lifetime_solution_t *lifetimes);

/* Releases solution-owned storage; the ownership inference, points-to
 * solution, and CFGs stay owned by their creators. */
void cg_borrow_solution_free(cg_borrow_solution_t *solution);

/* Number of borrow events recorded. */
size_t cg_borrow_event_count(const cg_borrow_solution_t *solution);

/*
 * Returns the event at `index` (enumeration order), or NULL for invalid
 * input or an out-of-range index.
 */
const cg_borrow_event_t *cg_borrow_event_at(const cg_borrow_solution_t *solution, size_t index);

/* Number of overlapping pairs recorded. */
size_t cg_borrow_conflict_count(const cg_borrow_solution_t *solution);

/*
 * Returns the overlap pair at `index` (detection order), or NULL for invalid
 * input or an out-of-range index.
 */
const cg_borrow_conflict_t *cg_borrow_conflict_at(const cg_borrow_solution_t *solution,
                                                  size_t index);

/* --- Policy-gated reporting --- */

/*
 * The borrow-analysis policies — the analysis modes' borrowing stances. The
 * solve's facts are policy-independent; the policy decides which overlaps
 * become findings:
 *  - INFERENCE reconstructs the program's behavior without policy reporting
 *    (no findings — the facts stay available for onboarding);
 *  - CHECKED applies the supported borrowing rules at the definite tier
 *    (same-block overlaps proven by statement order);
 *  - STRICT is more restrictive and additionally reports the
 *    path-qualified overlaps (cross-block may-overlaps).
 */
typedef enum cg_borrow_policy {
    CG_BORROW_POLICY_INFERENCE = 0,
    CG_BORROW_POLICY_CHECKED,
    CG_BORROW_POLICY_STRICT,
} cg_borrow_policy_t;

/*
 * Scans `borrows` under `policy` and returns the report of the findings it
 * produced, in deterministic emission order. Every finding is a
 * borrow-policy violation (the ownership-policy category — never a native
 * memory-safety defect): kind CG_DIAG_CONFLICTING_BORROW, severity Warning,
 * confidence Proven under model for the definite tier and Potential for the
 * path-qualified tier. The report borrows the ownership inference behind
 * the solution (explanations render against it). Returns NULL when
 * `borrows` is NULL, `policy` is out of range, or memory allocation fails.
 * An INFERENCE scan, or a solution without conflicts, yields a valid report
 * with zero findings.
 */
cg_diag_report_t *cg_borrow_scan(const cg_borrow_solution_t *borrows, cg_borrow_policy_t policy);

#endif /* CGUARD_BORROW_H */