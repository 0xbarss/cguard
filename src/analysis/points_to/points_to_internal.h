#ifndef CGUARD_POINTS_TO_INTERNAL_H
#define CGUARD_POINTS_TO_INTERNAL_H

#include "cguard/analysis.h"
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

typedef struct cg_pt_builder {
    cg_pt_solution_t *solution;
    size_t node_capacity;
    size_t constraint_capacity;
    /* Shared unknown object; CG_PT_NO_INDEX until first needed. */
    size_t unknown_object;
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