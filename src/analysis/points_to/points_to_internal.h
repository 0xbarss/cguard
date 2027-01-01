#ifndef CGUARD_POINTS_TO_INTERNAL_H
#define CGUARD_POINTS_TO_INTERNAL_H

#include "cguard/analysis.h"
#include "cguard/contracts.h"
#include "cguard/ir.h"

#include <stddef.h>

/*
 * Shared constraint-generation machinery for the points-to engines:
 * points_to.c (flow-insensitive) and points_to_flow.c (flow-sensitive over
 * CFGs) both build the same node space and constraints from IR pointer
 * operations; only the statement walk and the fixed-point iteration differ.
 * Internal to src/analysis/points_to/; not part of the public API.
 */

/* A constraint value source before it is lowered into a cg_pt_constraint_t. */
typedef enum cg_pt_value_source_kind {
    /* Contributes nothing (NULL, function references): no constraint. */
    CG_PT_VALUE_SOURCE_NONE = 0,
    /* Contributes pts(node). */
    CG_PT_VALUE_SOURCE_NODE,
    /* Contributes the single object `object`. */
    CG_PT_VALUE_SOURCE_OBJECT,
    /* Contributes the union of pts(o) over every o in pts(node). */
    CG_PT_VALUE_SOURCE_LOAD,
    /* Contributes the union of the field slots of the bases: `node`'s
     * points-to set, or the single fixed `object` base. */
    CG_PT_VALUE_SOURCE_FIELD_LOAD,
    /* Contributes the field-slot nodes of the bases: `node`'s points-to set,
     * or the single fixed `object` base. */
    CG_PT_VALUE_SOURCE_FIELD_ADDR,
} cg_pt_value_source_kind_t;

typedef struct cg_pt_value_source {
    cg_pt_value_source_kind_t kind;
    /* Base node for NODE/LOAD/FIELD_LOAD/FIELD_ADDR sources; NO_INDEX
     * otherwise (field sources with a fixed object carry `object`). */
    size_t node;
    /* Target object for OBJECT sources and the fixed base for field sources;
     * NO_INDEX otherwise. */
    size_t object;
    /* Field index for field sources; NO_INDEX otherwise. */
    size_t field_index;
} cg_pt_value_source_t;

/*
 * A modeled pointer operation recorded during generation: `free` may release
 * the value of its argument, and a `realloc` replacement acts on its first
 * argument. The event carries the value source it acts upon (resolved like
 * any other value) and its position in the constraint stream: it applies
 * after all constraints with a lower index. The flow engine resolves events
 * against its running block state into effects; the flow-insensitive engine
 * does not model releases (no program order).
 */
typedef enum cg_pt_event_kind {
    CG_PT_EVENT_FREE = 0,
    CG_PT_EVENT_REPLACE,
} cg_pt_event_kind_t;

typedef struct cg_pt_event {
    cg_pt_event_kind_t kind;
    /* Borrowed call expression; the event identity for deduplication and
     * the key for the replacement's new-allocation lookup. */
    const cg_ir_expr_t *call;
    /* The value the operation acts upon. */
    cg_pt_value_source_t value;
    /* Constraint-stream position: applies after all constraints with a
     * lower index. Events are recorded before the enclosing statement's
     * constraints, so an operation such as `p = realloc(p, n)` acts on the
     * state its own assignment has not yet replaced. */
    size_t mark;
    cg_ir_span_t site;
} cg_pt_event_t;

/* One heap object per modeled allocation call, deduplicated by call. */
typedef struct cg_pt_heap_site {
    const cg_ir_expr_t *call;
    size_t node;
} cg_pt_heap_site_t;

typedef struct cg_pt_builder {
    cg_pt_solution_t *solution;
    size_t node_capacity;
    size_t constraint_capacity;
    /* Shared unknown object; CG_PT_NO_INDEX until first needed. */
    size_t unknown_object;
    /* Borrowed user contract registry the allocator/release recognizers are
     * consulted under (NULL = built-in models alone); set by the solve entry
     * point and read during constraint generation. */
    const cg_contract_registry_t *contracts;
    /* Modeled pointer-operation events (free/realloc replacement) recorded
     * during generation, in constraint-stream order. */
    cg_pt_event_t *events;
    size_t event_count;
    size_t event_capacity;
    /* Heap objects of modeled allocation calls, deduplicated by call. */
    cg_pt_heap_site_t *heap_sites;
    size_t heap_site_count;
    size_t heap_site_capacity;
    /* Distinct field indices used by field-sensitive operations, used to
     * reserve field-node capacity before solving. */
    size_t *field_indices;
    size_t field_index_count;
    size_t field_index_capacity;
    /* Field-node slots reserved after generation (non-field objects x field
     * indices): an upper bound on the field nodes solving can create, so the
     * node array never reallocs while a fixed point runs. */
    size_t field_node_reserve;
    bool oom;
} cg_pt_builder_t;

typedef struct cg_pt_scan {
    cg_pt_builder_t *builder;
    /* Function whose body/blocks are being scanned; attributes variable
     * nodes and the objects created while scanning. */
    const cg_ir_function_t *function;
} cg_pt_scan_t;

/* --- Shared generation (points_to_build.c) --- */

/* Creates the variable nodes for every parameter and local of `function`. */
bool cg_pt_create_variables(cg_pt_builder_t *builder, cg_ir_function_t *function);

/* Registers address-taken storage found inside `expr` (address-of operands
 * of direct variables and of `&a[i]` / `&s.f` forms). */
bool cg_pt_collect_expr(cg_pt_scan_t *scan, const cg_ir_expr_t *expr);

/* Emits the constraint(s) for `target = value` (pointer assignments and
 * stores through pointers, including field stores). */
bool cg_pt_emit_assign(cg_pt_scan_t *scan, const cg_ir_expr_t *target, const cg_ir_expr_t *value,
                       cg_ir_span_t site);

/* Emits the declaration-initializer constraint for `var` and registers its
 * address-taken storage. */
bool cg_pt_emit_decl(cg_pt_scan_t *scan, const cg_ir_variable_t *var);

/*
 * Returns the heap object node for the allocation call `call`, creating it
 * on first use (deduplicated by call). The object is a CG_PT_OBJECT_HEAP
 * node carrying the borrowed call for the resource model; its diagnostic
 * name is the allocator name.
 */
size_t cg_pt_heap_object(cg_pt_scan_t *scan, const cg_ir_expr_t *call);

/*
 * Records a modeled pointer-operation event for `call` when it is a `free`
 * or a `realloc` replacement (deduplicated by call); other calls record
 * nothing. The event's value source resolves like any other value, so
 * `free(p)`, `free(*pp)`, and unresolvable arguments are all handled. The
 * mark is the current constraint count: walks collect statement expressions
 * before emitting their constraints, so recorded operations apply to the
 * state before the statement's assignments kill.
 */
bool cg_pt_record_event(cg_pt_scan_t *scan, const cg_ir_expr_t *call);

/* Reserves node-array capacity for the field nodes solving can create. */
bool cg_pt_reserve_field_nodes(cg_pt_builder_t *builder);

/*
 * Resolves the field-slot node for the base object `base` and `field_index`,
 * creating it on first use within the reserved capacity (callers must have
 * run cg_pt_reserve_field_nodes first; the node array never reallocs here,
 * so held node pointers stay valid). A base that is itself a field slot
 * folds to the base (field access through a field slot is type punning and
 * is not modeled), keeping the creation bound exact. Returns the slot node
 * index, or CG_PT_NO_INDEX with `*failed` set when capacity is exhausted.
 */
size_t cg_pt_field_slot(cg_pt_builder_t *builder, size_t base, size_t field_index, bool *failed);

#endif /* CGUARD_POINTS_TO_INTERNAL_H */