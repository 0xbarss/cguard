#ifndef CGUARD_OWNERSHIP_H
#define CGUARD_OWNERSHIP_H

#include "cguard/analysis.h"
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
 * The allocation primitives the resource model recognizes. The recognized
 * set is fixed here; configurable allocators are a library-model concern.
 */
typedef enum cg_resource_alloc_kind {
    CG_RESOURCE_ALLOC_MALLOC = 0,
    CG_RESOURCE_ALLOC_CALLOC,
    CG_RESOURCE_ALLOC_REALLOC,
} cg_resource_alloc_kind_t;

/*
 * Recognizes `call` as one of the modeled allocation primitives. Recognition
 * requires a plain function-reference callee (casts and function pointers do
 * not resolve); the match is on the exact function name. Returns true and
 * writes the kind when `call` is a recognized allocation; false otherwise
 * (including invalid input).
 */
bool cg_resource_call_alloc_kind(const cg_ir_expr_t *call, cg_resource_alloc_kind_t *kind);

/* True when `call` is the modeled release primitive `free` (same recognition
 * rules as cg_resource_call_alloc_kind). */
bool cg_resource_call_is_release(const cg_ir_expr_t *call);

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
 * from the solution's free/realloc effects.
 *
 * Returns NULL when `points_to` is NULL or memory allocation fails.
 */
cg_resource_solution_t *cg_resource_solve(const cg_pt_flow_solution_t *points_to);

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

#endif /* CGUARD_OWNERSHIP_H */