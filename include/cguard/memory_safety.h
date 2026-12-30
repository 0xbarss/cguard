#ifndef CGUARD_MEMORY_SAFETY_H
#define CGUARD_MEMORY_SAFETY_H

#include "cguard/diagnostic.h"
#include "cguard/ownership.h"

/*
 * Memory-safety detection over the ownership inference: the first consumer
 * of the inferred resource facts. The scan turns the inference's path
 * facts, recorded transitions, and the points-to solution's resolved
 * effects and per-block states into classified diagnostics.
 *
 * The detectors:
 *
 *  - Use-after-free: a dereference of a pointer that may reference a
 *    resource after a release. Within one basic block the statement order
 *    decides (a release recorded before the use proves the finding); across
 *    blocks a release whose operation location reaches the use block makes
 *    the finding potential.
 *  - Double-free: a resource released more than once — the same rule:
 *    statement order within a block proves it, reachability of the second
 *    release from the first makes it potential.
 *  - Invalid free: a release acting on storage that is not a live heap
 *    allocation. Two sources: a release resolved against non-heap storage
 *    (the stack object of an addressed variable, a string-literal global —
 *    the effects are resolved against the running state, so they carry no
 *    block-granularity approximation), and a release of an allocation a
 *    replacement already moved (realloc semantics: the old allocation's
 *    lifetime transferred to its successor).
 *  - Use-after-invalidation (stale pointer): a dereference of a pointer
 *    that still references the old allocation after a replacement moved
 *    the allocation's lifetime — the realloc-success invalidation of
 *    aliases to the old allocation. A pointer referencing the replacement
 *    result is not stale.
 *  - Likely leak: a resource may-allocated at the end of its function and
 *    neither released nor moved there. May-allocation bounds the confidence
 *    at Potential; a path that skips the allocation masks nothing (the
 *    finding is a may-claim), while a release on some path masks the leak
 *    (may-release merges at the unified exit).
 *
 * Known limitations (documented boundaries of this layer):
 *
 *  - Per-function isolation (the points-to flow contract): a resource
 *    allocated in one function and released in another reads as leaked at
 *    the caller's exit until interprocedural flow arrives.
 *  - Block-granularity points-to: the sets a use is checked against are
 *    the block's exit states. A pointer reassigned later in the block
 *    reads at its exit value, which can miss a use (false negatives, e.g.,
 *    a dereference before a reassignment that introduces the resource) and
 *    is conservative in the release direction (a release's recorded object
 *    comes from the resolved effect, never re-resolved here).
 *  - Resource identities are per allocation call site: loop iterations of
 *    one site share the site's resource.
 *  - Unresolved releases are not diagnosed: a free whose argument does not
 *    resolve to modeled storage (an unmodeled parameter, a global-derived
 *    pointer, a non-value-position allocator result) produces no finding —
 *    diagnosing them would flag every forwarding wrapper. Library models
 *    cover them.
 *  - The realloc failure path (a NULL result keeping the old allocation
 *    valid) is a value-domain concern; the model tracks the successful
 *    replacement only.
 *  - Constructs hidden in CG_IR_STMT_UNKNOWN / CG_IR_EXPR_UNKNOWN nodes
 *    carry no visible operations (do-while loops and the like); the CFG
 *    marks their blocks opaque and no conclusion is drawn from them.
 */

/*
 * Scans `ownership` and returns the report of the findings it produced, in
 * deterministic emission order. Returns NULL when `ownership` is NULL or
 * memory allocation fails. An ownership solution without resources yields
 * a valid report with zero findings.
 */
cg_diag_report_t *cg_memory_safety_scan(const cg_own_solution_t *ownership);

#endif /* CGUARD_MEMORY_SAFETY_H */