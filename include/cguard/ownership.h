#ifndef CGUARD_OWNERSHIP_H
#define CGUARD_OWNERSHIP_H

#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/contracts.h"
#include "cguard/ir.h"

#include <stdbool.h>
#include <stddef.h>

/*
 * Resource modeling: abstract resource identities over the points-to object
 * space, the allocation/release primitives that create and transition them,
 * and the pointer-resource relationship.
 *
 *  - The points-to engine models a call to a recognized allocation primitive
 *    in value position as a distinct CG_PT_OBJECT_HEAP object (one per
 *    allocation call site, keyed by the call expression); aliases, field
 *    slots, and flow states apply to heap objects like any other object.
 *  - Modeled release/replacement operations (free, realloc) are resolved by
 *    the flow-sensitive engine into effects naming the objects they may have
 *    acted upon at some program point (ordered within blocks, merged across
 *    paths with may semantics).
 *  - This layer turns those pieces into resources: one abstract resource per
 *    modeled allocation, a lifecycle state per resource (created, released,
 *    replaced), and pointer-resource queries over points-to sets.
 *
 * Ownership roles — who owns, borrows, or transfers a resource — are
 * inferred by a dedicated ownership-inference layer on top of this one;
 * this layer models resource identities and their lifecycle states.
 *
 * All solution data borrows the IR, the CFGs, and the points-to solution;
 * everything remains valid until cg_resource_solution_free is called.
 */

/* --- Allocation and release primitives --- */

/*
 * The allocation primitives the resource model recognizes. The three fixed
 * primitives carry dedicated recognition (their kinds drive engine semantics
 * — the realloc replacement); library models registered in the contract
 * registry (cguard/contracts.h) extend the recognized set: a contract whose
 * return is owned makes its call an allocation primitive of the OTHER kind.
 */
typedef enum cg_resource_alloc_kind {
    CG_RESOURCE_ALLOC_MALLOC = 0,
    CG_RESOURCE_ALLOC_CALLOC,
    CG_RESOURCE_ALLOC_REALLOC,
    /* An allocation primitive from a library model (an owned-return
     * contract); the contract identifies the function. */
    CG_RESOURCE_ALLOC_OTHER,
} cg_resource_alloc_kind_t;

/*
 * Recognizes `call` as one of the modeled allocation primitives: the fixed
 * primitives first, then a contract model with an owned return (a user
 * contract from `contracts` first, then the built-in models). Recognition
 * requires a plain function-reference callee (casts and function pointers do
 * not resolve); the match is on the exact function name. `contracts` may be
 * NULL, which consults the built-in models alone. Returns true and writes
 * the kind when `call` is a recognized allocation; false otherwise (including
 * invalid input).
 */
bool cg_resource_call_alloc_kind(const cg_ir_expr_t *call, cg_resource_alloc_kind_t *kind,
                                 const cg_contract_registry_t *contracts);

/*
 * True when `call` is a modeled release primitive: the fixed `free`, or a
 * contract model with a consumed parameter (a user contract from `contracts`
 * first, then the built-in models) — the callee takes ownership of the
 * argument, releasing the caller's resource. Same recognition rules as
 * cg_resource_call_alloc_kind (`contracts` may be NULL).
 */
bool cg_resource_call_is_release(const cg_ir_expr_t *call, const cg_contract_registry_t *contracts);

/* --- Ownership states --- */

/*
 * Resource lifecycle states. A modeled allocation creates the resource in
 * CG_RESOURCE_STATE_OWNED ("exists under management responsibility, not yet
 * released or transferred"); a free effect moves it to
 * CG_RESOURCE_STATE_FREED; a realloc replacement moves it to
 * CG_RESOURCE_STATE_MOVED (the allocation's lifetime transfers to its
 * successor — realloc is not modeled as a free followed by an allocation).
 * FREED and MOVED absorb in this layer (path-sensitive refinement belongs to
 * ownership inference). CG_RESOURCE_STATE_UNINITIALIZED,
 * CG_RESOURCE_STATE_BORROWED, and CG_RESOURCE_STATE_UNKNOWN complete the
 * state vocabulary and are reserved for ownership inference.
 */
typedef enum cg_resource_state {
    /* Resource or pointer has not received a valid value. */
    CG_RESOURCE_STATE_UNINITIALIZED = 0,
    /* Current component is responsible for managing the resource. */
    CG_RESOURCE_STATE_OWNED,
    /* Current component references a resource owned elsewhere. */
    CG_RESOURCE_STATE_BORROWED,
    /* Ownership has been transferred away (e.g., by a realloc replacement). */
    CG_RESOURCE_STATE_MOVED,
    /* Resource has been released. */
    CG_RESOURCE_STATE_FREED,
    /* Available information is insufficient. */
    CG_RESOURCE_STATE_UNKNOWN,
} cg_resource_state_t;

/* --- Resources --- */

/*
 * An abstract resource: one per modeled allocation operation. A resource
 * identity represents an abstract allocation at a call site; it does not
 * necessarily correspond to one concrete runtime allocation across every
 * execution path (loop iterations of one site share the site's resource —
 * per-path identities come with CFG path tracking).
 */
typedef struct cg_resource {
    /* Abstract resource identity (index into the solution's resource list). */
    size_t index;
    cg_resource_alloc_kind_t alloc_kind;
    cg_resource_state_t state;
    /* Points-to object node of the allocation (CG_PT_NODE_OBJECT with
     * CG_PT_OBJECT_HEAP; borrowed from the points-to solution). */
    size_t object_node;
    /* Borrowed allocation call expression the identity is keyed by. */
    const cg_ir_expr_t *call;
    /* Source-location span of the allocation site. */
    cg_ir_span_t site;
} cg_resource_t;

/*
 * A resource solution: the modeled resources of the points-to flow solution
 * it was built from, with lifecycle states resolved from the solution's
 * effects. `points_to` is borrowed and must outlive the solution; resources
 * appear in heap-object node order.
 *
 * Known limitations (documented boundaries of this layer):
 *  - Release/replacement modeling requires program order: only the
 *    flow-sensitive points-to solution resolves effects (the
 *    flow-insensitive solution does not model releases).
 *  - Each function is analyzed in isolation (the points-to flow contract):
 *    a resource allocated in one function and released in another is not
 *    linked until interprocedural flow arrives.
 *  - An allocator call that is not in value position (e.g., passed directly
 *    as a call argument) produces no resource: its result flows into an
 *    unmodeled context and only the points-to unknown object covers it.
 *  - Releases of values that are not resources (stack/global/unknown
 *    objects, unresolved pointers) produce no state transition; the effect
 *    still names the object, and surfacing such releases as diagnostics
 *    comes with the memory-safety analysis.
 *  - realloc: the C standard keeps the old allocation valid when a nonzero
 *    realloc fails; the summary transition to MOVED reflects the successful
 *    replacement (and the invalidation of aliases to the old allocation),
 *    with failure-path refinement belonging to path-sensitive inference.
 *  - free(NULL) is a valid no-op (a NULL value contributes nothing, so no
 *    effect names any object) and is never diagnosed here.
 */
typedef struct cg_resource_solution {
    /* Borrowed module the resources were modeled from. */
    const cg_ir_module_t *module;
    /* Borrowed flow-sensitive points-to solution the resources were built
     * from (node space and effects). */
    const cg_pt_flow_solution_t *points_to;
    /* Resources in heap-object node order. */
    cg_resource_t *resources;
    size_t resource_count;
    /* Always true for successfully solved instances: effects are finite and
     * transitions are applied once, deterministically. */
    bool converged;
} cg_resource_solution_t;

/*
 * Builds the resource model over `points_to`: one resource per modeled heap
 * object (allocator call in value position), with lifecycle states resolved
 * from the solution's free/realloc effects. `contracts` is the user contract
 * registry the allocation kinds are re-recognized under — it must be the same
 * registry `points_to` was solved with (NULL consults the built-in models
 * alone); a mismatch would misclassify the contract-registered allocators.
 *
 * Returns NULL when `points_to` is NULL or memory allocation fails.
 */
cg_resource_solution_t *cg_resource_solve(const cg_pt_flow_solution_t *points_to,
                                          const cg_contract_registry_t *contracts);

/* Releases solution-owned storage; the module, CFGs, and points-to solution
 * stay owned by their creators. */
void cg_resource_solution_free(cg_resource_solution_t *solution);

/* Returns the resource at `index`, or NULL when `solution` is NULL or
 * `index` is out of range. */
const cg_resource_t *cg_resource_at(const cg_resource_solution_t *solution, size_t index);

/* Returns the lifecycle state of the resource at `index`, or
 * CG_RESOURCE_STATE_UNKNOWN for invalid input. */
cg_resource_state_t cg_resource_state(const cg_resource_solution_t *solution, size_t index);

/*
 * Number of resources `variable` may reference: the resources whose object
 * nodes appear in the variable's points-to set. The set is the union over
 * block-exit states (the solution's summary view); point-precise queries come
 * with CFG path tracking. Variables without a node (or invalid input)
 * reference no resources.
 */
size_t cg_resource_variable_count(const cg_resource_solution_t *solution,
                                  const cg_ir_variable_t *variable);

/*
 * Returns the resource at `position` among the resources `variable` may
 * reference (same iteration order as cg_resource_variable_count), or NULL
 * when `solution` or `variable` is NULL, the variable has no node, or
 * `position` is out of range.
 */
const cg_resource_t *cg_resource_variable_at(const cg_resource_solution_t *solution,
                                             const cg_ir_variable_t *variable, size_t position);

/* --- Ownership inference --- */

/*
 * The lifecycle state of a resource at a program point, inferred over CFG
 * paths. The inference tracks may-facts (some path) and all-paths facts as
 * separate dimensions, so a release on one branch does not collapse into a
 * release on every path: a resource released on one conditional path and
 * live on another is POSSIBLY_FREED at their join, while a resource every
 * path released is FREED.
 *
 * Pointer assignment is not ownership transfer: copying a pointer creates an
 * alias (both pointers reference the resource), never a MOVED state. The
 * modeled ownership transfer is the realloc replacement, which moves the
 * allocation's lifetime to its successor.
 */
typedef enum cg_own_lifecycle {
    /* Not analyzed: invalid input, or the function has no CFG. */
    CG_OWN_LIFECYCLE_UNKNOWN = 0,
    /* No path reaching the point passed the allocation. */
    CG_OWN_LIFECYCLE_UNALLOCATED,
    /* Allocated on some path; not released or moved on any path. */
    CG_OWN_LIFECYCLE_LIVE,
    /* Released on some, not all, paths (a conditional free). */
    CG_OWN_LIFECYCLE_POSSIBLY_FREED,
    /* Released on every path reaching the point. */
    CG_OWN_LIFECYCLE_FREED,
    /* Replaced on some, not all, paths (a conditional realloc). */
    CG_OWN_LIFECYCLE_POSSIBLY_MOVED,
    /* Replaced on every path reaching the point. */
    CG_OWN_LIFECYCLE_MOVED,
} cg_own_lifecycle_t;

/*
 * The path facts behind a resource's lifecycle state at one program point.
 * May-dimensions (`allocated`, `released`, `moved`) accumulate over merged
 * paths with OR semantics; all-paths dimensions (`released_all`,
 * `moved_all`) accumulate with AND semantics over a block's predecessors,
 * so a path that skipped a release keeps the all-paths dimension clear.
 * A skipped release survives every merge because all predecessor chains
 * reach the CFG entry, whose facts carry no release before it: a loop back
 * edge cannot launder the skipped path's release into a definite one.
 */
typedef struct cg_own_facts {
    /* Some path reaching the point passed the allocation. */
    bool allocated;
    /* Some path released the resource (free). */
    bool released;
    /* Every path reaching the point released the resource. */
    bool released_all;
    /* Some path replaced the allocation (realloc). */
    bool moved;
    /* Every path reaching the point replaced the allocation. */
    bool moved_all;
} cg_own_facts_t;

/*
 * Joins `src` into `dst`, making `dst` the least upper bound of the two
 * fact sets in the path-fact lattice. The may-dimensions join with OR (a
 * dimension holds when any incoming path establishes it); the all-paths
 * dimensions join with AND — the meet in the Boolean order, and the
 * conservative join for definite properties: the merged point asserts a
 * property on all paths only when every incoming path does. The join is
 * commutative, associative, and idempotent; all-false facts are the
 * lattice bottom. The inference applies it at every block-entry merge,
 * branch joins and loop back edges included; diagnostics may use it to
 * combine facts over analyzed paths.
 */
void cg_own_facts_join(cg_own_facts_t *dst, const cg_own_facts_t *src);

/*
 * A recorded ownership transition: the provenance of a resource's release
 * or replacement — which modeled operation acted on it and where. Recorded
 * once per (operation, resource) from the points-to solution's resolved
 * effects; effects over non-resource objects record nothing.
 */
typedef enum cg_own_transition_kind {
    /* The operation released the resource (free). */
    CG_OWN_TRANSITION_RELEASED = 0,
    /* The operation replaced the allocation (realloc). */
    CG_OWN_TRANSITION_REPLACED,
} cg_own_transition_kind_t;

typedef struct cg_own_transition {
    cg_own_transition_kind_t kind;
    /* Borrowed call expression of the modeled operation. */
    const cg_ir_expr_t *operation;
    /* Source-location span of the operation site. */
    cg_ir_span_t site;
    /* Module function index the operation was resolved in and the block
     * index within it: the operation's program location. Explanations use
     * it to scope the recorded transitions to the operations that can
     * reach the queried program point. */
    size_t function;
    size_t block;
} cg_own_transition_t;

/*
 * The ownership inference over one resource solution's CFGs: per-program-point
 * path facts for every resource, the recorded transitions, and the queries
 * and explanations built from them.
 *
 * All solution data borrows the resource solution, the points-to solution,
 * and the CFGs; everything remains valid until cg_own_solution_free is
 * called. `facts` holds one cg_own_facts_t per (block, resource), flat
 * indexed as facts[(function_block_offset + block) * resource_count +
 * resource_index], in function order like the points-to flow states.
 *
 * Known limitations (documented boundaries of this layer):
 *  - States answer at block granularity: the facts of a block describe its
 *    exit (the state after the block's statements). Statement-precise
 *    queries come with per-statement path tracking.
 *  - Resource identities are per allocation call site: loop iterations of
 *    one site share the site's resource, so a per-iteration lifecycle is not
 *    distinguished.
 *  - The all-paths dimensions summarize the block-resolved may-effects: an
 *    operation recorded at a block promotes the all-paths dimension. When an
 *    operation's action depends on merged path states within a block (an
 *    exotic loop pattern), the all-paths dimension can overclaim definite
 *    release; diagnostics should treat may-release as the conservative
 *    direction.
 *  - Releases of values that are not resources change no facts (the effect
 *    still names the object; the resource model documents the boundary).
 *  - Each function is analyzed in isolation (the points-to flow contract):
 *    a resource allocated in one function and released in another is unlinked
 *    until interprocedural flow arrives.
 *  - Unreachable code (blocks no path reaches) keeps the bottom facts plus
 *    whatever its own statements contribute; no path-based conclusion is
 *    drawn for it.
 */
typedef struct cg_own_solution {
    /* Borrowed module the inference was built from. */
    const cg_ir_module_t *module;
    /* Borrowed resource solution the inference was built from. */
    const cg_resource_solution_t *resources;
    /* Borrowed flow-sensitive points-to solution behind the resources. */
    const cg_pt_flow_solution_t *points_to;
    /* Borrowed per-function CFGs, indexed like module functions (NULL
     * entries allowed for functions without a CFG). */
    const cg_cfg_t *const *cfgs;
    size_t cfg_count;
    /* Per-program-point path facts (flat layout above); NULL when there are
     * no resources or no blocks. */
    cg_own_facts_t *facts;
    /* Recorded transitions in effect order, grouped by the resource they
     * act upon: resource `i` owns transitions
     * [transition_offsets[i], transition_offsets[i + 1]). */
    cg_own_transition_t *transitions;
    size_t *transition_offsets;
    size_t transition_count;
    /* Always true for successfully solved instances: the fact lattice is
     * finite and the transfer monotone, so the fixed point is always
     * reached. */
    bool converged;
} cg_own_solution_t;

/*
 * Builds the ownership inference over `resources`: a forward worklist over
 * each function's CFG computes per-block path facts for every resource from
 * the block's statements (allocation sites) and the points-to solution's
 * resolved effects (releases and replacements), merging predecessors at
 * branch joins.
 *
 * Returns NULL when `resources` is NULL, its points-to solution is NULL, or
 * memory allocation fails.
 */
cg_own_solution_t *cg_own_solve(const cg_resource_solution_t *resources);

/* Releases solution-owned storage; the resource solution, points-to
 * solution, and CFGs stay owned by their creators. */
void cg_own_solution_free(cg_own_solution_t *solution);

/*
 * The lifecycle state of the resource at `resource_index` at the end of
 * `block` in function `function` (a module function index): the state after
 * the block's statements. Returns CG_OWN_LIFECYCLE_UNKNOWN for invalid
 * input, an out-of-range identity, or a function without a CFG.
 */
cg_own_lifecycle_t cg_own_state_at(const cg_own_solution_t *solution, size_t resource_index,
                                   size_t function, size_t block);

/* The path facts of the resource at `resource_index` at the end of `block`
 * in function `function`, or NULL for invalid input. */
const cg_own_facts_t *cg_own_facts_at(const cg_own_solution_t *solution, size_t resource_index,
                                      size_t function, size_t block);

/* Number of recorded transitions of the resource at `resource_index`. */
size_t cg_own_transition_count(const cg_own_solution_t *solution, size_t resource_index);

/*
 * Returns the transition at `position` among the resource's recorded
 * transitions (in effect order), or NULL for invalid input or an
 * out-of-range position.
 */
const cg_own_transition_t *cg_own_transition_at(const cg_own_solution_t *solution,
                                                size_t resource_index, size_t position);

/*
 * Number of pointer variables that may reference the resource at `resource_index`
 * at the end of `block` in function `function`: every variable whose
 * points-to set at the point contains the resource's object (alias-aware —
 * every holder of the resource counts, the allocation receiver and its
 * aliases alike).
 */
size_t cg_own_holder_count(const cg_own_solution_t *solution, size_t resource_index,
                           size_t function, size_t block);

/*
 * Returns the variable at `position` among the resource's holders at the
 * program point (node order), or NULL for invalid input or an out-of-range
 * position.
 */
const cg_ir_variable_t *cg_own_holder_at(const cg_own_solution_t *solution, size_t resource_index,
                                         size_t function, size_t block, size_t position);

/*
 * A human-readable explanation of the inferred relationship between the
 * resource at `resource_index` and the program point (`function`/`block`):
 * the allocation site, the lifecycle state with its path certainty, the
 * recorded transitions with their operation sites, and the pointers that
 * may reference the resource.
 *
 * Returns the owned explanation string (free with free()), or NULL for
 * invalid input or memory allocation failure.
 */
char *cg_own_explain(const cg_own_solution_t *solution, size_t resource_index, size_t function,
                     size_t block);

#endif /* CGUARD_OWNERSHIP_H */