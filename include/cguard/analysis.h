#ifndef CGUARD_ANALYSIS_H
#define CGUARD_ANALYSIS_H

#include "cguard/cfg.h"
#include "cguard/contracts.h"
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
 *  3. A points-to analysis over the pointer operations of an IR module,
 *     producing abstract memory objects (including struct-field slots) and
 *     points-to sets — flow-insensitive (cg_pt_solve) and flow-sensitive
 *     over per-function CFGs (cg_pt_solve_flow).
 *  4. Alias queries (must-alias / may-alias / no-alias / unknown) over
 *     points-to solutions, at any point or at a CFG block boundary.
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
 * layer and are conservatively ignored here; library models handle them.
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
 *   3. if this is the block's first processing or the candidate differs
 *      from the stored OUT state, store it and re-enqueue the block's
 *      neighbors (successors forward, predecessors backward).
 *
 * Both framework shapes are supported: bottom-initialized growth analyses
 * (states grow from `init` toward the top, `merge` is the join) and
 * top-initialized meet analyses (states shrink from `init` toward the
 * bottom, `merge` is the meet). The first-processing propagation pass is
 * what lets a top-initialized analysis refine its successors at all: a
 * transfer that preserves the initial state must still notify its
 * neighbors. Blocks unreachable from the seed are never enqueued and keep
 * their initial state — bottom for growth analyses, the conservative
 * no-information top for meet analyses.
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
 * Points-to analysis (Andersen-style) over the IR. Every parameter and local
 * of the module becomes a variable node; constraints are generated from
 * pointer assignments, address-of operations, dereference loads, field
 * accesses, and stores through pointers, and a worklist fixed point grows
 * the points-to sets until nothing changes.
 *
 * Memory is modeled as abstract objects: stack slots for address-taken
 * variables, heap objects for modeled allocations, static storage for string
 * literals and global variables, struct-field slots, and explicit unknowns
 * for pointer values the analysis cannot classify (other call results,
 * integer constants, CG_IR_EXPR_UNKNOWN nodes, ...). A call to a recognized allocation primitive
 * (cguard/ownership.h) in value position contributes a distinct
 * CG_PT_OBJECT_HEAP object per call site instead of an unknown; the remaining
 * unclassifiable values all contribute one shared CG_PT_OBJECT_UNKNOWN object
 * per solution instead of being dropped, so may-alias queries stay
 * conservative.
 *
 * cg_pt_solve is flow-insensitive: points-to sets only grow (there are no
 * kills: `*p = NULL` contributes nothing), and because the domain is finite
 * the fixed point is unique and repeated runs produce identical results.
 *
 * Field sensitivity: `p->f`, `s.f`, `&p->f`, `&s.f`, `p->f = v`, and
 * `s.f = v` model the field slot of the pointed-to or direct struct object,
 * so pointers to different fields of the same object stay disjoint. Nested
 * field paths (`p->a.b`), array elements (`p[i]`, `&a[i]`), and field
 * accesses through a value that is itself a field slot fold coarsely into
 * the base object. Function pointers are not modeled.
 */

/* Sentinel for "no node" / "no object" in constraint fields. */
#define CG_PT_NO_INDEX ((size_t)-1)

/*
 * Kinds of abstract memory object.
 */
typedef enum cg_pt_object_kind {
    /* Stack object of an address-taken parameter or local variable. */
    CG_PT_OBJECT_STACK = 0,
    /* Heap object of a modeled allocation: one per allocation call site of
     * a recognized allocation primitive (cguard/ownership.h), carrying the
     * borrowed allocation call in `allocation`. */
    CG_PT_OBJECT_HEAP,
    /* Static-storage object: string literals (deduplicated by text) and the
     * storage of a global variable (carrying the variable as its subject). */
    CG_PT_OBJECT_GLOBAL,
    /* Explicit unknown target of unclassifiable pointer values. */
    CG_PT_OBJECT_UNKNOWN,
    /* Field slot of a struct/union object: holds the pointer value stored
     * into one field. `field_base`/`field_index` identify the slot. */
    CG_PT_OBJECT_FIELD,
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
     * nodes, the subject variable of a STACK object or of a GLOBAL object
     * standing for a global variable; NULL otherwise. */
    const cg_ir_variable_t *variable;
    /* Borrowed function the variable belongs to; NULL when unbound. */
    const cg_ir_function_t *function;
    /* Borrowed diagnostic label (variable or object name). Field objects
     * borrow the field name from the base type when available, else NULL.
     * Heap objects of modeled allocations borrow the allocator name. */
    const char *name;
    /* Borrowed allocation call expression for CG_PT_OBJECT_HEAP nodes
     * produced by modeled allocator calls (cguard/ownership.h); NULL
     * otherwise. The resource model keys abstract resource identities by
     * this call. */
    const cg_ir_expr_t *allocation;
    /* Only meaningful when object_kind == CG_PT_OBJECT_FIELD: the object
     * node holding the field, and the field's index within its type. Both
     * are CG_PT_NO_INDEX otherwise. */
    size_t field_base;
    size_t field_index;
    /* Points-to set: indices of CG_PT_NODE_OBJECT nodes. */
    size_t *points_to;
    size_t point_to_count;
    size_t point_to_capacity;
} cg_pt_node_t;

/*
 * Pointer constraints. `left` is the destination node for CG_PT_CONST_ASSIGN,
 * the pointer node for CG_PT_CONST_STORE (every object in its points-to set
 * receives the value), and the base for CG_PT_CONST_STORE_FIELD (the value
 * lands in the field slot `field_index` of every base). Field-operation
 * bases are chosen by node kind: an object node is a single fixed base
 * (`s.f = v` stores into the slot of s's object), a variable node contributes
 * its points-to set (`p->f = v` stores into the slot of every pointed-to
 * object). The value source is a node (copy its set), a fixed object, a load
 * (union the sets of every object in `operand`'s points-to set), a field
 * load (union the field slots of the bases, same node-kind rule), or a field
 * address (the field-slot nodes of the bases). A field load/address value
 * inside a STORE_FIELD carries its own field in `value_field_index` (the
 * stored field stays in `field_index`). Constraints whose value contributes
 * nothing (NULL, function references) are not generated.
 */
typedef enum cg_pt_constraint_kind {
    CG_PT_CONST_ASSIGN = 0,
    CG_PT_CONST_STORE,
    CG_PT_CONST_STORE_FIELD,
} cg_pt_constraint_kind_t;

typedef enum cg_pt_value_kind {
    /* The value contributes pts(operand). */
    CG_PT_VALUE_NODE = 0,
    /* The value contributes the single object `object`. */
    CG_PT_VALUE_OBJECT,
    /* The value contributes the union of pts(o) over every o in pts(operand). */
    CG_PT_VALUE_LOAD,
    /* The value contributes the union of pts(slot(b, field_index)) over
     * every base b: `operand` itself when it is an object node, else the
     * objects in pts(operand). */
    CG_PT_VALUE_FIELD_LOAD,
    /* The value contributes the slot nodes themselves: slot(b, field_index)
     * for every base b, same node-kind rule as CG_PT_VALUE_FIELD_LOAD. */
    CG_PT_VALUE_FIELD_ADDR,
} cg_pt_value_kind_t;

typedef struct cg_pt_constraint {
    cg_pt_constraint_kind_t kind;
    cg_pt_value_kind_t value;
    /* Destination node (ASSIGN) or pointer node (STORE / STORE_FIELD). */
    size_t left;
    /* Source node for CG_PT_VALUE_NODE / CG_PT_VALUE_LOAD and for the bases
     * of field operations; else CG_PT_NO_INDEX. */
    size_t operand;
    /* Target object for CG_PT_VALUE_OBJECT; else CG_PT_NO_INDEX. */
    size_t object;
    /* Field index of the constraint's primary field operation: the stored
     * field for CG_PT_CONST_STORE_FIELD, the field for FIELD_LOAD /
     * FIELD_ADDR values in CG_PT_CONST_ASSIGN. CG_PT_NO_INDEX otherwise. */
    size_t field_index;
    /* Field index of a FIELD_LOAD / FIELD_ADDR value inside a
     * CG_PT_CONST_STORE_FIELD (`p->f = q->g` stores q->g into f);
     * CG_PT_NO_INDEX otherwise. */
    size_t value_field_index;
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
 * Known limitations, addressed by later work:
 *  - No interprocedural flow: parameters start empty, and call results are
 *    unknown objects except for modeled allocations (function summaries
 *    connect them).
 *  - Release/replacement modeling requires program order: this engine does
 *    not resolve free/realloc effects (cg_pt_solve_flow does).
 *  - Constructs hidden in CG_IR_STMT_UNKNOWN / CG_IR_EXPR_UNKNOWN nodes are
 *    invisible to constraint generation (library models cover them);
 *    unknown expressions in value position still yield unknown objects.
 *  - Stores through unresolvable pointer expressions (`*f() = v`) are
 *    ignored.
 *  - Uninitialized/indeterminate pointer values start empty rather than
 *    unknown (same boundary as parameters above).
 *
 * `contracts` is the user contract registry recognized allocator/release
 * calls are consulted under (NULL consults the built-in models alone); it is
 * borrowed and must outlive the solution.
 *
 * Returns NULL when `module` is NULL or memory allocation fails.
 */
cg_pt_solution_t *cg_pt_solve(const cg_ir_module_t *module,
                              const cg_contract_registry_t *contracts);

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

/* --- Flow-sensitive points-to --- */

/*
 * A points-to set: a growable array of object node indices in insertion
 * order. Sets belong to a flow state; the solution owns them.
 */
typedef struct cg_pt_set {
    size_t *items;
    size_t count;
    size_t capacity;
} cg_pt_set_t;

/*
 * The modeled pointer operations whose effects on objects the flow-sensitive
 * engine resolves: `free` may release an object, and `realloc` may replace
 * an object (the old allocation's lifetime transfers to the new one).
 */
typedef enum cg_pt_effect_kind {
    /* The operation may have released the object (free). */
    CG_PT_EFFECT_FREE = 0,
    /* The operation may have replaced the object (realloc). */
    CG_PT_EFFECT_REPLACE,
} cg_pt_effect_kind_t;

/*
 * A resolved effect of a modeled pointer operation: `object` is the object
 * the operation may have acted upon (freed or replaced) at some program
 * point. Effects accumulate monotonically over the solve (may semantics):
 * an effect names one possible action on one object, not a per-path proof.
 * Each effect carries the program location it was resolved at: the
 * borrowed operation call and the function/block the resolving transfer
 * ran in (an operation belongs to exactly one block, so the location is
 * stable across re-transfers).
 */
typedef struct cg_pt_effect {
    cg_pt_effect_kind_t kind;
    /* Object acted upon: freed or replaced. */
    size_t object;
    /* Replacement: heap object of the new allocation; CG_PT_NO_INDEX for
     * frees and for replacements whose result is not modeled (an allocator
     * call outside value position has no heap object of its own). */
    size_t result_object;
    /* Source-location span of the operation site. */
    cg_ir_span_t site;
    /* Borrowed call expression of the modeled operation. */
    const cg_ir_expr_t *call;
    /* Borrowed function the operation was resolved in and the block index
     * within that function: the operation's program location. */
    const cg_ir_function_t *function;
    size_t block;
} cg_pt_effect_t;

/*
 * Flow-sensitive points-to analysis over per-function CFGs.
 *
 * Each block's OUT state applies its statements' constraints in order with
 * assignment-kill semantics (`p = v` replaces pts(p) instead of growing
 * it), block entry merges its predecessors' OUT states (union), and a block
 * worklist iterates to a least fixed point. Reassignments on different
 * paths stay separated, loops merge at the loop header, and a load only
 * sees stores that precede it on the paths reaching it.
 *
 * Modeled free/realloc operations are resolved during the transfer: the
 * block's running state at the operation's position gives the objects the
 * operation may have acted upon, recorded as effects on the solution. This
 * ordering is what makes release modeling precise — a free only sees the
 * pointers allocated before it on the paths reaching it.
 *
 * The node space matches cg_pt_solve (same generation rules, field objects
 * included); field slots are created on demand while solving. Structural
 * statements contribute only their condition/initializer constraints to
 * their own block — branch bodies, loop bodies, and switch cases live in
 * separate blocks (the CFG layer places them).
 *
 * Known limitations: the boundaries shared with cg_pt_solve above (no
 * interprocedural flow, UNKNOWN-hidden constructs, indeterminate values
 * start empty), plus: functions whose CFG entry is NULL get variable nodes
 * but no block states, and queries over them report unknown; effects name
 * may-actions over merged paths (a resource released on one path and live
 * on another appears acted upon), and per-path resource states come with
 * ownership inference.
 *
 * Each function is analyzed in isolation: stores into objects shared across
 * functions (string-literal globals, the unknown object) are not propagated
 * between functions — sound within the no-interprocedural-flow boundary,
 * and cg_pt_solve remains the module-wide conservative view.
 *
 * `cfgs` holds one CFG per module function, indexed like the functions;
 * `cfg_count` must equal the module function count. Every non-NULL CFG must
 * be built from the function at the same index, and no function may appear
 * twice. CFGs are borrowed; the caller keeps them alive until the solution
 * is freed. `contracts` is the user contract registry recognized
 * allocator/release calls are consulted under (NULL consults the built-in
 * models alone); it is borrowed and must outlive the solution.
 *
 * Returns NULL when arguments are invalid or memory allocation fails.
 */
typedef struct cg_pt_flow_solution {
    /* The shared generation header: borrowed module, the node space (same
     * rules as cg_pt_solve; `nodes[i].points_to` holds each node's union
     * over all block-exit (OUT) states — a diagnostics convenience, not an
     * any-point summary; query states for point precision), the constraint
     * list, and `converged` (always true on success: the lattice is finite
     * and monotone, so the least fixed point is always reached). */
    cg_pt_solution_t base;
    /* Borrowed per-function CFGs, indexed like module functions (NULL
     * entries allowed for functions without a CFG). */
    const cg_cfg_t *const *cfgs;
    size_t cfg_count;
    /* Flat OUT states for every function's blocks in function order: the
     * state of block `b` of function `f` is
     * out_states[(offset_f + b) * state_slot_count ... ], where offset_f is
     * the sum of the block counts of the preceding CFGs. Each state holds
     * `state_slot_count` sets indexed by node index. NULL when there are no
     * blocks. Freeing the solution does not depend on the CFGs staying
     * alive. */
    cg_pt_set_t *out_states;
    size_t total_state_blocks;
    /* Sets allocated per state (>= node_count: field slots can appear while
     * solving). Index states by node index; slots at or beyond node_count
     * are allocated but unused. */
    size_t state_slot_count;
    /* Number of block transfers applied. */
    size_t iterations;
    /* Resolved effects of the modeled free/realloc operations, in
     * first-recorded order and deduplicated by operation and object. An
     * effect names an object an operation may have acted upon at some
     * program point; effects accumulate monotonically over the solve. */
    cg_pt_effect_t *effects;
    size_t effect_count;
} cg_pt_flow_solution_t;

cg_pt_flow_solution_t *cg_pt_solve_flow(const cg_ir_module_t *module, const cg_cfg_t *const *cfgs,
                                        size_t cfg_count, const cg_contract_registry_t *contracts);

/* Releases solution-owned storage; the module and CFGs stay owned elsewhere. */
void cg_pt_flow_solution_free(cg_pt_flow_solution_t *solution);

/*
 * Returns the variable node for `variable`, or NULL when `solution` or
 * `variable` is NULL or the solution holds no node for the variable.
 */
const cg_pt_node_t *cg_pt_flow_find_variable_node(const cg_pt_flow_solution_t *solution,
                                                  const cg_ir_variable_t *variable);

/*
 * Returns the OUT-state set of `node` at `block`: the state after executing
 * the block of the CFG owning `node->function`. Returns NULL when `solution`
 * or `node` is NULL, the node's function has no CFG, or `block` is out of
 * range.
 */
const cg_pt_set_t *cg_pt_flow_points_to_at(const cg_pt_flow_solution_t *solution,
                                           const cg_pt_node_t *node, size_t block);

/* --- Alias analysis --- */

/*
 * Four-way alias classification over points-to sets. Empty sets (values the
 * analysis does not model, e.g., parameters under no interprocedural flow
 * or never-assigned pointers) prove nothing and classify as unknown; a
 * no-alias result requires both sets to be non-empty and disjoint.
 */
typedef enum cg_alias_result {
    /* Both pointers provably reference the same single object. */
    CG_ALIAS_MUST = 0,
    /* The points-to sets share at least one possible pointee. */
    CG_ALIAS_MAY,
    /* Both sets are non-empty and disjoint. */
    CG_ALIAS_NO,
    /* Not provable: a missing node, an empty set, or invalid input. */
    CG_ALIAS_UNKNOWN,
} cg_alias_result_t;

/*
 * Classifies `left` and `right` over the flow-insensitive solution (any
 * program point). Must-alias holds when both sets are the same single
 * object; NULL/missing inputs classify as unknown.
 */
cg_alias_result_t cg_alias_query(const cg_pt_solution_t *solution, const cg_ir_variable_t *left,
                                 const cg_ir_variable_t *right);

/*
 * Classifies `left` and `right` at a program point: the OUT state of
 * `block` in the CFG of the function both variables belong to. Variables
 * from different functions, missing nodes, or out-of-range blocks classify
 * as unknown.
 */
cg_alias_result_t cg_alias_query_at(const cg_pt_flow_solution_t *solution,
                                    const cg_ir_variable_t *left, const cg_ir_variable_t *right,
                                    size_t block);

#endif /* CGUARD_ANALYSIS_H */