#ifndef CGUARD_ANALYSIS_H
#define CGUARD_ANALYSIS_H

#include "cguard/cfg.h"
#include "cguard/ir.h"

#include <stdbool.h>
#include <stddef.h>

/*
 * Analysis infrastructure built on top of the IR and CFG layers:
 *
 *  1. A project-level call graph over the functions of one IR module and
 *     their CFGs, distinguishing direct, external, and unresolved
 *     (indirect) call sites.
 *  2. Generic CFG traversal and a monotone-framework worklist solver
 *     (forward or backward) reusable by later dataflow analyses.
 *  3. A flow-insensitive points-to analysis over the pointer operations of
 *     an IR module, producing abstract memory objects and points-to sets.
 *
 * All subsystems borrow IR and CFG nodes and own only their own storage;
 * everything remains valid until the corresponding free function is called.
 */

/* --- Call graph --- */

/*
 * Call graph nodes come in two flavors:
 *  - Function nodes: one per function of the IR module, in module order.
 *    `function` borrows the IR function and `is_definition` reports whether
 *    it has a body (declarations are nodes without outgoing edges).
 *  - External nodes: one per distinct callee name that no module function
 *    defines; `function` is NULL and `is_definition` is false. These mark
 *    calls the module cannot resolve on its own.
 */

#define CG_CALL_GRAPH_NO_NODE ((size_t)-1)

typedef enum cg_call_graph_edge_kind {
    /* Call to a function declared in the module (target node index set). */
    CG_CALL_GRAPH_EDGE_DIRECT = 0,
    /* Call to a name no module function defines (external node index set). */
    CG_CALL_GRAPH_EDGE_EXTERNAL,
    /*
     * Call through an expression that is not a plain function reference
     * (function pointers, casts around references, ...). The target is
     * CG_CALL_GRAPH_NO_NODE: the call is kept visible but unresolved.
     */
    CG_CALL_GRAPH_EDGE_UNRESOLVED,
} cg_call_graph_edge_kind_t;

typedef struct cg_call_graph_edge {
    cg_call_graph_edge_kind_t kind;
    /* Target node index for DIRECT/EXTERNAL edges, CG_CALL_GRAPH_NO_NODE otherwise. */
    size_t target;
    /* Source-location span of the call site. */
    cg_ir_span_t site;
} cg_call_graph_edge_t;

typedef struct cg_call_graph_node {
    size_t index;
    /* Borrowed IR function; NULL for external nodes. */
    const cg_ir_function_t *function;
    /* Borrowed function name (module-interned for IR functions). */
    const char *name;
    bool is_definition;
    /* Outgoing call edges from this node (in call-site discovery order). */
    cg_call_graph_edge_t *edges;
    size_t edge_count;
} cg_call_graph_node_t;

typedef struct cg_call_graph {
    cg_call_graph_node_t *nodes;
    size_t node_count;
    /* Number of nodes whose `function` is NULL (external names). */
    size_t external_count;
    /* Total number of unresolved (indirect) call edges. */
    size_t unresolved_call_count;
} cg_call_graph_t;

/*
 * Builds the call graph for `module`. `cfgs` holds one CFG per analyzed
 * function and may be NULL or contain NULL entries for functions without a
 * CFG (typically declarations); such functions become nodes without
 * outgoing edges. Every non-NULL CFG must be built from a function of
 * `module`, and no function may appear twice.
 *
 * Call sites are discovered by walking the expressions of every statement
 * in every block (including switch case values and declaration
 * initializers). A callee that is a plain function reference resolves to a
 * module function when the names match and otherwise produces an external
 * edge; any other callee produces an unresolved edge. Calls hidden inside
 * CG_IR_STMT_UNKNOWN / CG_IR_EXPR_UNKNOWN nodes are not visible at this
 * layer and are conservatively ignored here; library models handle them in
 * a later phase.
 *
 * Returns NULL when `module` is NULL, a CFG does not belong to the module,
 * a function has duplicate CFGs, or memory allocation fails.
 */
cg_call_graph_t *cg_call_graph_build(const cg_ir_module_t *module, const cg_cfg_t *const *cfgs,
                                     size_t cfg_count);

/* Releases all call-graph-owned storage; IR and CFG nodes stay owned elsewhere. */
void cg_call_graph_free(cg_call_graph_t *graph);

/* --- Dataflow infrastructure --- */

typedef enum cg_df_direction {
    /* Propagate along successor edges, seeded at the entry block. */
    CG_DF_FORWARD = 0,
    /* Propagate along predecessor edges, seeded at the exit block. */
    CG_DF_BACKWARD,
} cg_df_direction_t;

/*
 * Visits every block reachable from `start` by following successor edges
 * (CG_DF_FORWARD) or predecessor edges (CG_DF_BACKWARD), each at most once,
 * in nondeterministic worklist order. Returns the number of visits; stops
 * early when `visitor` returns false. Returns 0 for invalid input
 * (`cfg`/`visitor` NULL or `start` out of range).
 */
typedef bool (*cg_cfg_visitor_fn)(size_t block, void *user);

size_t cg_cfg_walk(const cg_cfg_t *cfg, cg_df_direction_t direction, size_t start,
                   cg_cfg_visitor_fn visitor, void *user);

/*
 * Monotone-framework worklist solver over a CFG.
 *
 * The solver keeps one opaque state of `state_size` bytes per block (the
 * block's OUT state) and iterates:
 *   1. compute a block's IN state as the merge of its predecessors' OUT
 *      states (INIT state when it has no predecessor yet),
 *   2. apply `transfer` to produce a candidate OUT state,
 *   3. if the candidate differs from the stored OUT state, store it and
 *      re-enqueue the block's neighbors (successors forward, predecessors
 *      backward).
 *
 * Callback contracts:
 *  - `init` writes the bottom/initial state into `state` (must succeed for
 *    the solve to start).
 *  - `transfer` reads IN from `in_state` and writes the candidate OUT
 *    state into `out_state`. It must be deterministic for a given IN
 *    state; the solver compares the candidate against the stored OUT
 *    state byte-wise to decide whether the block changed.
 *  - `merge` merges `src_state` into `dst_state` and returns whether
 *    `dst_state` changed. When NULL, the default merge replaces
 *    `dst_state` with `src_state` when the bytes differ; analyses with
 *    joining predecessors must provide a real merge callback.
 *
 * Opaque blocks are traversed along their declared edges only; analyses
 * must treat their IN states conservatively (the CFG layer guarantees an
 * UNCOND fall-through edge but no internal structure).
 *
 * Returns a solution owning the per-block states, or NULL when arguments
 * are invalid (NULL `cfg`/`analysis`, `state_size` 0, missing `init` or
 * `transfer`, out-of-range `entry`/`exit`) or allocation fails.
 * `converged` is false when `max_steps` (a cap on transfer applications,
 * 0 for no cap) was exhausted before a fixed point.
 */
typedef struct cg_df_analysis {
    cg_df_direction_t direction;
    size_t state_size;
    bool (*init)(void *state, void *user);
    void (*transfer)(const void *in_state, void *out_state, const cg_cfg_block_t *block,
                     void *user);
    bool (*merge)(void *dst_state, const void *src_state, void *user);
    size_t max_steps;
    void *user;
} cg_df_analysis_t;

typedef struct cg_df_solution {
    /* Borrowed CFG the solution was computed over. */
    const cg_cfg_t *cfg;
    /* Per-block OUT states, `state_size` bytes each, indexed by block. */
    void *states;
    size_t state_size;
    /* Number of transfer applications performed. */
    size_t iterations;
    bool converged;
} cg_df_solution_t;

cg_df_solution_t *cg_df_solve(const cg_cfg_t *cfg, const cg_df_analysis_t *analysis);

/* Releases solver-owned storage; the CFG stays owned by its creator. */
void cg_df_solution_free(cg_df_solution_t *solution);

/* --- Points-to analysis --- */

/*
 * Flow-insensitive, field-insensitive points-to analysis (Andersen-style)
 * over the IR. Every parameter and local of the module becomes a variable
 * node; constraints are generated from pointer assignments, address-of
 * operations, dereference loads, and stores through pointers, and a
 * worklist fixed point grows the points-to sets until nothing changes.
 *
 * Memory is modeled as abstract objects: stack slots for address-taken
 * variables, static storage for string literals, and explicit unknowns for
 * pointer values the analysis cannot classify (call results, integer
 * constants, CG_IR_EXPR_UNKNOWN nodes, ...). Unclassifiable values all
 * contribute one shared CG_PT_OBJECT_UNKNOWN object per solution instead of
 * being dropped, so may-alias queries stay conservative. Points-to sets
 * only grow (there are no kills: `*p = NULL` contributes nothing), and
 * because the domain is finite the fixed point is unique and repeated runs
 * produce identical results.
 *
 * Field and array insensitivity: `p->f`, `p[i]`, `&s.f`, and `&a[i]` fold
 * into the pointed-to object or the base variable's object. Function
 * pointers are not modeled.
 */

/* Sentinel for "no node" / "no object" in constraint fields. */
#define CG_PT_NO_INDEX ((size_t)-1)

/*
 * Kinds of abstract memory object. CG_PT_OBJECT_HEAP is reserved for the
 * resource-modeling phase and is not produced yet.
 */
typedef enum cg_pt_object_kind {
    /* Stack object of an address-taken parameter or local variable. */
    CG_PT_OBJECT_STACK = 0,
    /* Heap object; emitted by resource modeling in a later phase. */
    CG_PT_OBJECT_HEAP,
    /* Static-storage object: string literals for now, globals later. */
    CG_PT_OBJECT_GLOBAL,
    /* Explicit unknown target of unclassifiable pointer values. */
    CG_PT_OBJECT_UNKNOWN,
} cg_pt_object_kind_t;

typedef enum cg_pt_node_kind {
    /* Storage location of an IR variable (parameter or local). */
    CG_PT_NODE_VARIABLE = 0,
    /* Abstract memory object; see cg_pt_object_kind_t. */
    CG_PT_NODE_OBJECT,
} cg_pt_node_kind_t;

/*
 * A points-to node: either a variable location or an abstract memory
 * object. `points_to` lists the object nodes the location may point to, in
 * insertion order. Nodes borrow their variable, function, and name from the
 * module.
 */
typedef struct cg_pt_node {
    size_t index;
    cg_pt_node_kind_t kind;
    /* Only meaningful when kind == CG_PT_NODE_OBJECT; variable nodes carry
     * CG_PT_OBJECT_UNKNOWN. */
    cg_pt_object_kind_t object_kind;
    /* Borrowed variable: the node's own variable for CG_PT_NODE_VARIABLE
     * nodes, the subject variable of a STACK object; NULL otherwise. */
    const cg_ir_variable_t *variable;
    /* Borrowed function the variable belongs to; NULL when unbound. */
    const cg_ir_function_t *function;
    /* Borrowed diagnostic label (variable or object name). */
    const char *name;
    /* Points-to set: indices of CG_PT_NODE_OBJECT nodes. */
    size_t *points_to;
    size_t point_to_count;
    size_t point_to_capacity;
} cg_pt_node_t;

/*
 * Pointer constraints. `left` is the destination node for CG_PT_CONST_ASSIGN
 * and the pointer node for CG_PT_CONST_STORE (every object in its points-to
 * set receives the value). The value source is a node (copy its set), a
 * fixed object, or a load (union the sets of every object in `operand`'s
 * points-to set). Constraints whose value contributes nothing (NULL,
 * function references) are not generated.
 */
typedef enum cg_pt_constraint_kind {
    CG_PT_CONST_ASSIGN = 0,
    CG_PT_CONST_STORE,
} cg_pt_constraint_kind_t;

typedef enum cg_pt_value_kind {
    /* The value contributes pts(operand). */
    CG_PT_VALUE_NODE = 0,
    /* The value contributes the single object `object`. */
    CG_PT_VALUE_OBJECT,
    /* The value contributes the union of pts(o) over every o in pts(operand). */
    CG_PT_VALUE_LOAD,
} cg_pt_value_kind_t;

typedef struct cg_pt_constraint {
    cg_pt_constraint_kind_t kind;
    cg_pt_value_kind_t value;
    /* Destination node (ASSIGN) or pointer node (STORE). */
    size_t left;
    /* Source node for CG_PT_VALUE_NODE / CG_PT_VALUE_LOAD; else NO_INDEX. */
    size_t operand;
    /* Target object for CG_PT_VALUE_OBJECT; else CG_PT_NO_INDEX. */
    size_t object;
    /* Source-location span of the constrained operation. */
    cg_ir_span_t site;
} cg_pt_constraint_t;

typedef struct cg_pt_solution {
    /* Borrowed module the constraints were generated from. */
    const cg_ir_module_t *module;
    /* Variable nodes first (per function: params, then locals), then object
     * nodes in creation order. */
    cg_pt_node_t *nodes;
    size_t node_count;
    /* Constraints in generation order. */
    cg_pt_constraint_t *constraints;
    size_t constraint_count;
    /* Always true for successfully solved instances: the lattice is finite
     * and monotone, so the fixed point is always reached. */
    bool converged;
} cg_pt_solution_t;

/*
 * Builds and solves the points-to constraints of `module`.
 *
 * Known limitations, addressed by later phases:
 *  - No interprocedural flow: parameters start empty and call results are
 *    unknown objects (function summaries come in Phase 7).
 *  - Constructs hidden in CG_IR_STMT_UNKNOWN / CG_IR_EXPR_UNKNOWN nodes are
 *    invisible to constraint generation (library models come in Phase 8);
 *    unknown expressions in value position still yield unknown objects.
 *  - Stores through unresolvable pointer expressions (`*f() = v`) are
 *    ignored, and direct field accesses on non-pointer struct variables are
 *    not modeled (field sensitivity comes with Task-11).
 *
 * Returns NULL when `module` is NULL or memory allocation fails.
 */
cg_pt_solution_t *cg_pt_solve(const cg_ir_module_t *module);

/* Releases solution-owned storage; the module stays owned by its creator. */
void cg_pt_solution_free(cg_pt_solution_t *solution);

/*
 * Returns the variable node for `variable`, or NULL when `solution` or
 * `variable` is NULL or the solution holds no node for the variable.
 */
const cg_pt_node_t *cg_pt_find_variable_node(const cg_pt_solution_t *solution,
                                             const cg_ir_variable_t *variable);

/*
 * Conservative may-alias check: true when both variables have nodes whose
 * points-to sets share at least one object. False for missing nodes
 * (unknown or non-pointer variables) and disjoint sets.
 */
bool cg_pt_may_alias(const cg_pt_solution_t *solution, const cg_ir_variable_t *left,
                     const cg_ir_variable_t *right);

#endif /* CGUARD_ANALYSIS_H */