#include "points_to_internal.h"

#include "cguard/analysis.h"
#include "cguard/ir.h"
#include "cguard/ownership.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * Shared constraint generation for the points-to engines (see
 * points_to_internal.h). The walk produces the node space (variable nodes,
 * stack/global/unknown objects) and the constraint list both engines solve;
 * field-slot nodes are created lazily by cg_pt_field_slot while solving,
 * within the capacity cg_pt_reserve_field_nodes reserves up front.
 *
 * Field-sensitive forms: `p->f` loads/stores and `&p->f` address-ofs resolve
 * through FIELD{DEREF(p)} (the IR shape the frontend emits for pointer-based
 * field access); `s.f` forms resolve through FIELD{VAR_REF(s)} on a direct
 * struct/union variable. Nested field paths (`p->a.b`), array elements, and
 * unresolvable bases fold coarsely into the base object (the flow-insensitive
 * engine's folding), which keeps every field slot keyed by a non-field base
 * object and a collected field index.
 */

/* --- Node and object creation --- */

static cg_pt_node_t *cg_pt_push_node(cg_pt_builder_t *builder, cg_pt_node_kind_t kind,
                                     cg_pt_object_kind_t object_kind,
                                     const cg_ir_variable_t *variable,
                                     const cg_ir_function_t *function, const char *name) {
    cg_pt_solution_t *solution = builder->solution;
    if (solution->node_count == builder->node_capacity) {
        size_t new_capacity = builder->node_capacity == 0 ? 16 : builder->node_capacity * 2;
        cg_pt_node_t *grown =
            (cg_pt_node_t *)realloc(solution->nodes, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            builder->oom = true;
            return NULL;
        }
        solution->nodes = grown;
        builder->node_capacity = new_capacity;
    }
    cg_pt_node_t *node = &solution->nodes[solution->node_count];
    /* realloc does not zero the new slot: initialize every field. */
    node->index = solution->node_count;
    node->kind = kind;
    node->object_kind = object_kind;
    node->variable = variable;
    node->function = function;
    node->name = name;
    node->allocation = NULL;
    node->field_base = CG_PT_NO_INDEX;
    node->field_index = CG_PT_NO_INDEX;
    node->points_to = NULL;
    node->point_to_count = 0;
    node->point_to_capacity = 0;
    solution->node_count++;
    return node;
}

static cg_pt_node_t *cg_pt_find_variable_node_mut(cg_pt_solution_t *solution,
                                                  const cg_ir_variable_t *variable) {
    for (size_t idx = 0; idx < solution->node_count; idx++) {
        cg_pt_node_t *node = &solution->nodes[idx];
        if (node->kind == CG_PT_NODE_VARIABLE && node->variable == variable) {
            return node;
        }
    }
    return NULL;
}

/* Returns the variable node for `variable`, creating it when new. */
static size_t cg_pt_variable_node(cg_pt_scan_t *scan, const cg_ir_variable_t *variable) {
    cg_pt_node_t *node = cg_pt_find_variable_node_mut(scan->builder->solution, variable);
    if (node != NULL) {
        return node->index;
    }
    node = cg_pt_push_node(scan->builder, CG_PT_NODE_VARIABLE, CG_PT_OBJECT_UNKNOWN, variable,
                           scan->function, variable->name);
    return node != NULL ? node->index : CG_PT_NO_INDEX;
}

/* True when `variable` is one of the module's globals. */
static bool cg_pt_is_global_variable(const cg_pt_solution_t *solution,
                                     const cg_ir_variable_t *variable) {
    const cg_ir_module_t *module = solution->module;
    for (size_t idx = 0; idx < cg_ir_module_global_count(module); idx++) {
        if (cg_ir_module_global_at(module, idx) == variable) {
            return true;
        }
    }
    return false;
}

/* Returns the storage object of `variable`, creating it on first use: the
 * static-storage GLOBAL object for a module global (deduplicated by the
 * variable), the STACK object for a parameter or local. */
static size_t cg_pt_variable_object(cg_pt_scan_t *scan, const cg_ir_variable_t *variable) {
    cg_pt_solution_t *solution = scan->builder->solution;
    cg_pt_object_kind_t kind =
        cg_pt_is_global_variable(solution, variable) ? CG_PT_OBJECT_GLOBAL : CG_PT_OBJECT_STACK;
    for (size_t idx = 0; idx < solution->node_count; idx++) {
        cg_pt_node_t *node = &solution->nodes[idx];
        if (node->kind == CG_PT_NODE_OBJECT && node->object_kind == kind &&
            node->variable == variable) {
            return node->index;
        }
    }
    cg_pt_node_t *node = cg_pt_push_node(scan->builder, CG_PT_NODE_OBJECT, kind, variable,
                                         scan->function, variable->name);
    return node != NULL ? node->index : CG_PT_NO_INDEX;
}

/* Returns the GLOBAL object for a string literal, deduplicated by text. */
static size_t cg_pt_string_object(cg_pt_scan_t *scan, const char *text) {
    cg_pt_solution_t *solution = scan->builder->solution;
    if (text != NULL) {
        for (size_t idx = 0; idx < solution->node_count; idx++) {
            cg_pt_node_t *node = &solution->nodes[idx];
            if (node->kind == CG_PT_NODE_OBJECT && node->object_kind == CG_PT_OBJECT_GLOBAL &&
                node->name != NULL && strcmp(node->name, text) == 0) {
                return node->index;
            }
        }
    }
    cg_pt_node_t *node = cg_pt_push_node(scan->builder, CG_PT_NODE_OBJECT,
                                         text != NULL ? CG_PT_OBJECT_GLOBAL : CG_PT_OBJECT_UNKNOWN,
                                         NULL, scan->function, text != NULL ? text : "unknown");
    return node != NULL ? node->index : CG_PT_NO_INDEX;
}

size_t cg_pt_heap_object(cg_pt_scan_t *scan, const cg_ir_expr_t *call) {
    cg_pt_builder_t *builder = scan->builder;
    for (size_t idx = 0; idx < builder->heap_site_count; idx++) {
        if (builder->heap_sites[idx].call == call) {
            return builder->heap_sites[idx].node;
        }
    }
    /* The caller guarantees a recognized allocation call: a plain
     * function-reference callee whose name is the diagnostic label. */
    const cg_ir_expr_t *callee = call->as.call.callee;
    const char *name = callee != NULL ? callee->as.func_ref.func_name : NULL;
    cg_pt_node_t *node = cg_pt_push_node(scan->builder, CG_PT_NODE_OBJECT, CG_PT_OBJECT_HEAP, NULL,
                                         scan->function, name);
    if (node == NULL) {
        return CG_PT_NO_INDEX;
    }
    node->allocation = call;
    if (builder->heap_site_count == builder->heap_site_capacity) {
        size_t new_capacity =
            builder->heap_site_capacity == 0 ? 4 : builder->heap_site_capacity * 2;
        cg_pt_heap_site_t *grown =
            (cg_pt_heap_site_t *)realloc(builder->heap_sites, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            builder->oom = true;
            return CG_PT_NO_INDEX;
        }
        builder->heap_sites = grown;
        builder->heap_site_capacity = new_capacity;
    }
    builder->heap_sites[builder->heap_site_count] = (cg_pt_heap_site_t){call, node->index};
    builder->heap_site_count++;
    return node->index;
}

/*
 * Returns the single shared UNKNOWN object, creating it on first use. All
 * unclassifiable pointer values contribute this one object so that
 * may-alias queries over them stay conservative.
 */
static size_t cg_pt_unknown_object(cg_pt_scan_t *scan) {
    if (scan->builder->unknown_object != CG_PT_NO_INDEX) {
        return scan->builder->unknown_object;
    }
    cg_pt_node_t *node = cg_pt_push_node(scan->builder, CG_PT_NODE_OBJECT, CG_PT_OBJECT_UNKNOWN,
                                         NULL, scan->function, "unknown");
    if (node == NULL) {
        return CG_PT_NO_INDEX;
    }
    scan->builder->unknown_object = node->index;
    return node->index;
}

/* --- Field slots --- */

/* Records a field index used by a field-sensitive operation, deduplicated. */
static bool cg_pt_collect_field_index(cg_pt_builder_t *builder, size_t field_index) {
    for (size_t idx = 0; idx < builder->field_index_count; idx++) {
        if (builder->field_indices[idx] == field_index) {
            return true;
        }
    }
    if (builder->field_index_count == builder->field_index_capacity) {
        size_t new_capacity =
            builder->field_index_capacity == 0 ? 4 : builder->field_index_capacity * 2;
        size_t *grown = (size_t *)realloc(builder->field_indices, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            builder->oom = true;
            return false;
        }
        builder->field_indices = grown;
        builder->field_index_capacity = new_capacity;
    }
    builder->field_indices[builder->field_index_count++] = field_index;
    return true;
}

/* Borrowed diagnostic name for a field slot: the field's type name when the
 * base variable carries a composite type with that field, else NULL. */
static const char *cg_pt_field_name(const cg_pt_node_t *base_node, size_t field_index) {
    if (base_node->variable == NULL || base_node->variable->type == NULL) {
        return NULL;
    }
    const cg_ir_type_t *type = base_node->variable->type;
    if (type->kind != CG_IR_TYPE_STRUCT && type->kind != CG_IR_TYPE_UNION) {
        return NULL;
    }
    if (type->fields == NULL || field_index >= type->field_count) {
        return NULL;
    }
    return type->fields[field_index].name;
}

size_t cg_pt_field_slot(cg_pt_builder_t *builder, size_t base, size_t field_index, bool *failed) {
    *failed = false;
    cg_pt_solution_t *solution = builder->solution;
    cg_pt_node_t *base_node = &solution->nodes[base];
    /* Fold: a field access through a field slot is type punning; the slot's
     * own contents coarsely represent it, and no nested slot is created. */
    if (base_node->object_kind == CG_PT_OBJECT_FIELD) {
        return base;
    }
    for (size_t idx = 0; idx < solution->node_count; idx++) {
        cg_pt_node_t *node = &solution->nodes[idx];
        if (node->kind == CG_PT_NODE_OBJECT && node->object_kind == CG_PT_OBJECT_FIELD &&
            node->field_base == base && node->field_index == field_index) {
            return node->index;
        }
    }
    /* Creating a slot must never realloc the node array (held node pointers
     * stay valid while solving); cg_pt_reserve_field_nodes sized the
     * capacity for exactly the slots solving can create. */
    if (solution->node_count == builder->node_capacity) {
        *failed = true;
        return CG_PT_NO_INDEX;
    }
    cg_pt_node_t *slot =
        cg_pt_push_node(builder, CG_PT_NODE_OBJECT, CG_PT_OBJECT_FIELD, base_node->variable,
                        base_node->function, cg_pt_field_name(base_node, field_index));
    if (slot == NULL) {
        *failed = true;
        return CG_PT_NO_INDEX;
    }
    slot->field_base = base;
    slot->field_index = field_index;
    return slot->index;
}

bool cg_pt_reserve_field_nodes(cg_pt_builder_t *builder) {
    cg_pt_solution_t *solution = builder->solution;
    if (builder->field_index_count == 0) {
        builder->field_node_reserve = 0;
        return true;
    }
    size_t objects = 0;
    for (size_t idx = 0; idx < solution->node_count; idx++) {
        const cg_pt_node_t *node = &solution->nodes[idx];
        if (node->kind == CG_PT_NODE_OBJECT && node->object_kind != CG_PT_OBJECT_FIELD) {
            objects++;
        }
    }
    if (objects > SIZE_MAX / builder->field_index_count) {
        builder->oom = true;
        return false;
    }
    size_t bound = objects * builder->field_index_count;
    if (bound > SIZE_MAX - solution->node_count) {
        builder->oom = true;
        return false;
    }
    size_t needed = solution->node_count + bound;
    if (needed > builder->node_capacity) {
        if (needed > SIZE_MAX / sizeof(cg_pt_node_t)) {
            builder->oom = true;
            return false;
        }
        cg_pt_node_t *grown = (cg_pt_node_t *)realloc(solution->nodes, needed * sizeof(*grown));
        if (grown == NULL) {
            builder->oom = true;
            return false;
        }
        solution->nodes = grown;
        builder->node_capacity = needed;
    }
    builder->field_node_reserve = bound;
    return true;
}

/* --- Constraint generation --- */

static cg_pt_constraint_t *cg_pt_add_constraint(cg_pt_builder_t *builder,
                                                cg_pt_constraint_kind_t kind,
                                                cg_pt_value_kind_t value, size_t left,
                                                size_t operand, size_t object, size_t field_index,
                                                size_t value_field_index, cg_ir_span_t site) {
    cg_pt_solution_t *solution = builder->solution;
    if (solution->constraint_count == builder->constraint_capacity) {
        size_t new_capacity =
            builder->constraint_capacity == 0 ? 16 : builder->constraint_capacity * 2;
        cg_pt_constraint_t *grown =
            (cg_pt_constraint_t *)realloc(solution->constraints, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            builder->oom = true;
            return NULL;
        }
        solution->constraints = grown;
        builder->constraint_capacity = new_capacity;
    }
    cg_pt_constraint_t *constraint = &solution->constraints[solution->constraint_count];
    /* realloc does not zero the new slot: initialize every field. */
    constraint->kind = kind;
    constraint->value = value;
    constraint->left = left;
    constraint->operand = operand;
    constraint->object = object;
    constraint->field_index = field_index;
    constraint->value_field_index = value_field_index;
    constraint->site = site;
    solution->constraint_count++;
    return constraint;
}

/*
 * Lowers a value source into a constraint. `target_field` is the stored
 * field of a STORE_FIELD (CG_PT_NO_INDEX for assignments): a field
 * load/address value then keeps the stored field in `field_index` and its
 * own field in `value_field_index`; as a plain assignment value, the field
 * lives in `field_index`.
 */
static bool cg_pt_add_constraint_from_source(cg_pt_builder_t *builder, cg_pt_constraint_kind_t kind,
                                             size_t left, const cg_pt_value_source_t *value,
                                             size_t target_field, cg_ir_span_t site) {
    bool store_field = kind == CG_PT_CONST_STORE_FIELD;
    switch (value->kind) {
    case CG_PT_VALUE_SOURCE_NONE:
        /* Contributes nothing (NULL, function reference): nothing to solve. */
        return true;
    case CG_PT_VALUE_SOURCE_NODE:
        return cg_pt_add_constraint(builder, kind, CG_PT_VALUE_NODE, left, value->node,
                                    CG_PT_NO_INDEX, target_field, CG_PT_NO_INDEX, site) != NULL;
    case CG_PT_VALUE_SOURCE_OBJECT:
        return cg_pt_add_constraint(builder, kind, CG_PT_VALUE_OBJECT, left, CG_PT_NO_INDEX,
                                    value->object, target_field, CG_PT_NO_INDEX, site) != NULL;
    case CG_PT_VALUE_SOURCE_LOAD:
        return cg_pt_add_constraint(builder, kind, CG_PT_VALUE_LOAD, left, value->node,
                                    CG_PT_NO_INDEX, target_field, CG_PT_NO_INDEX, site) != NULL;
    case CG_PT_VALUE_SOURCE_FIELD_LOAD:
        return store_field ? cg_pt_add_constraint(builder, kind, CG_PT_VALUE_FIELD_LOAD, left,
                                                  value->node, CG_PT_NO_INDEX, target_field,
                                                  value->field_index, site) != NULL
                           : cg_pt_add_constraint(builder, kind, CG_PT_VALUE_FIELD_LOAD, left,
                                                  value->node, CG_PT_NO_INDEX, value->field_index,
                                                  CG_PT_NO_INDEX, site) != NULL;
    case CG_PT_VALUE_SOURCE_FIELD_ADDR:
        return store_field ? cg_pt_add_constraint(builder, kind, CG_PT_VALUE_FIELD_ADDR, left,
                                                  value->node, CG_PT_NO_INDEX, target_field,
                                                  value->field_index, site) != NULL
                           : cg_pt_add_constraint(builder, kind, CG_PT_VALUE_FIELD_ADDR, left,
                                                  value->node, CG_PT_NO_INDEX, value->field_index,
                                                  CG_PT_NO_INDEX, site) != NULL;
    }
    return true;
}

/* True when the variable's type could hold a pointer. Missing type
 * information stays modeled because it cannot be proven non-pointer. */
static bool cg_pt_type_may_hold_pointer(const cg_ir_variable_t *variable) {
    if (variable->type == NULL) {
        return true;
    }
    return variable->type->kind == CG_IR_TYPE_POINTER || variable->type->kind == CG_IR_TYPE_UNKNOWN;
}

/* True when the variable's type is a struct or union (direct field bases). */
static bool cg_pt_type_is_composite(const cg_ir_variable_t *variable) {
    return variable != NULL && variable->type != NULL &&
           (variable->type->kind == CG_IR_TYPE_STRUCT || variable->type->kind == CG_IR_TYPE_UNION);
}

/*
 * Resolves the variable node a storage expression refers to (`p`, `*p`,
 * `p[i]`, `p->f`, and casts thereof), or CG_PT_NO_INDEX when the expression
 * does not resolve to a variable (e.g., a call result).
 */
static size_t cg_pt_resolve_node(cg_pt_scan_t *scan, const cg_ir_expr_t *expr) {
    if (expr == NULL) {
        return CG_PT_NO_INDEX;
    }
    switch (expr->kind) {
    case CG_IR_EXPR_VAR_REF:
        return expr->as.var != NULL ? cg_pt_variable_node(scan, expr->as.var) : CG_PT_NO_INDEX;
    case CG_IR_EXPR_CAST:
        return cg_pt_resolve_node(scan, expr->as.cast.operand);
    case CG_IR_EXPR_DEREF:
        return cg_pt_resolve_node(scan, expr->as.operand);
    case CG_IR_EXPR_INDEX:
        return cg_pt_resolve_node(scan, expr->as.index.base);
    case CG_IR_EXPR_FIELD:
        return cg_pt_resolve_node(scan, expr->as.field.base);
    default:
        return CG_PT_NO_INDEX;
    }
}

/* Strips casts from `expr`, returning the first non-cast node (or NULL). */
static const cg_ir_expr_t *cg_pt_strip_casts(const cg_ir_expr_t *expr) {
    const cg_ir_expr_t *target = expr;
    while (target != NULL && target->kind == CG_IR_EXPR_CAST) {
        target = target->as.cast.operand;
    }
    return target;
}

static bool cg_pt_classify_value(cg_pt_scan_t *scan, const cg_ir_expr_t *expr,
                                 cg_pt_value_source_t *out);
static bool cg_pt_classify_load(cg_pt_scan_t *scan, const cg_ir_expr_t *base,
                                cg_pt_value_source_t *out);

/* Sources an unclassifiable value as the shared unknown object. */
static bool cg_pt_source_unknown(cg_pt_scan_t *scan, cg_pt_value_source_t *out) {
    size_t unknown = cg_pt_unknown_object(scan);
    if (unknown == CG_PT_NO_INDEX) {
        return false;
    }
    out->kind = CG_PT_VALUE_SOURCE_OBJECT;
    out->object = unknown;
    return true;
}

/*
 * Resolves the base of a field-sensitive operation: the pointer variable's
 * node for `p->f` forms (base FIELD{DEREF(p)}) and the base object node for
 * direct struct fields `s.f` (base FIELD{VAR_REF(s)} on a composite-typed
 * variable). Returns false for nested paths, array elements, and
 * unresolvable bases; callers fold those coarsely.
 */
static bool cg_pt_resolve_field_base(cg_pt_scan_t *scan, const cg_ir_expr_t *field_base_expr,
                                     size_t *out_node, size_t *out_object) {
    const cg_ir_expr_t *base = cg_pt_strip_casts(field_base_expr);
    *out_node = CG_PT_NO_INDEX;
    *out_object = CG_PT_NO_INDEX;
    if (base == NULL) {
        return false;
    }
    if (base->kind == CG_IR_EXPR_DEREF) {
        size_t node = cg_pt_resolve_node(scan, base->as.operand);
        if (node != CG_PT_NO_INDEX) {
            *out_node = node;
            return true;
        }
        return false;
    }
    if (base->kind == CG_IR_EXPR_VAR_REF && cg_pt_type_is_composite(base->as.var)) {
        size_t object = cg_pt_variable_object(scan, base->as.var);
        if (object != CG_PT_NO_INDEX) {
            *out_object = object;
            return true;
        }
    }
    return false;
}

/*
 * Classifies `x = p->f` / `x = s.f` loads field-sensitively when the base
 * resolves; nested and unresolvable forms fold into the resolved base
 * (the coarse load path).
 */
static bool cg_pt_classify_field_load(cg_pt_scan_t *scan, const cg_ir_expr_t *expr,
                                      cg_pt_value_source_t *out) {
    size_t node = CG_PT_NO_INDEX;
    size_t object = CG_PT_NO_INDEX;
    if (cg_pt_resolve_field_base(scan, expr->as.field.base, &node, &object) &&
        cg_pt_collect_field_index(scan->builder, expr->as.field.field_index)) {
        out->kind = CG_PT_VALUE_SOURCE_FIELD_LOAD;
        out->node = node != CG_PT_NO_INDEX ? node : object;
        out->field_index = expr->as.field.field_index;
        return true;
    }
    return cg_pt_classify_load(scan, expr->as.field.base, out);
}

/*
 * Classifies `&p->f` / `&s.f`: the value is the field-slot node(s) of the
 * base. Returns false when the base does not resolve field-sensitively (the
 * caller falls back to the coarse/unknown paths).
 */
static bool cg_pt_classify_field_addr(cg_pt_scan_t *scan, const cg_ir_expr_t *expr,
                                      cg_pt_value_source_t *out) {
    size_t node = CG_PT_NO_INDEX;
    size_t object = CG_PT_NO_INDEX;
    if (!cg_pt_resolve_field_base(scan, expr->as.field.base, &node, &object)) {
        return false;
    }
    if (!cg_pt_collect_field_index(scan->builder, expr->as.field.field_index)) {
        return false;
    }
    out->kind = CG_PT_VALUE_SOURCE_FIELD_ADDR;
    out->node = node != CG_PT_NO_INDEX ? node : object;
    out->field_index = expr->as.field.field_index;
    return true;
}

/*
 * Classifies `&p[i]` (array subscript of a pointer): the address lies inside
 * the pointee, so field- and element-insensitively it coarsely aliases the
 * base pointer's value. Returns false when the base does not resolve.
 */
static bool cg_pt_classify_addr_of_element(cg_pt_scan_t *scan, const cg_ir_expr_t *target,
                                           cg_pt_value_source_t *out) {
    const cg_ir_expr_t *base = cg_pt_strip_casts(target->as.index.base);
    if (base != NULL && base->kind == CG_IR_EXPR_DEREF) {
        size_t node = cg_pt_resolve_node(scan, base->as.operand);
        if (node != CG_PT_NO_INDEX) {
            out->kind = CG_PT_VALUE_SOURCE_NODE;
            out->node = node;
            return true;
        }
    }
    return false;
}

/*
 * Classifies the value of an address-of operand. Direct variables yield the
 * addressed variable's object; `&*p` is `p` itself; `&p->f` / `&s.f` yield
 * field-slot nodes; `&p[i]` coarsely aliases the base pointer's value.
 */
static bool cg_pt_classify_addr_of(cg_pt_scan_t *scan, const cg_ir_expr_t *operand,
                                   cg_pt_value_source_t *out) {
    const cg_ir_expr_t *target = cg_pt_strip_casts(operand);
    if (target == NULL) {
        return true;
    }
    if (target->kind == CG_IR_EXPR_VAR_REF) {
        size_t object =
            target->as.var != NULL ? cg_pt_variable_object(scan, target->as.var) : CG_PT_NO_INDEX;
        if (object == CG_PT_NO_INDEX) {
            return false;
        }
        out->kind = CG_PT_VALUE_SOURCE_OBJECT;
        out->object = object;
        return true;
    }
    if (target->kind == CG_IR_EXPR_DEREF) {
        /* &*p is p itself: the pointer value. */
        cg_pt_value_source_t inner;
        memset(&inner, 0, sizeof(inner));
        if (!cg_pt_classify_value(scan, target->as.operand, &inner)) {
            return false;
        }
        if (inner.kind == CG_PT_VALUE_SOURCE_NODE) {
            *out = inner;
            return true;
        }
    } else if (target->kind == CG_IR_EXPR_FIELD) {
        if (cg_pt_classify_field_addr(scan, target, out)) {
            return true;
        }
    } else if (target->kind == CG_IR_EXPR_INDEX &&
               cg_pt_classify_addr_of_element(scan, target, out)) {
        return true;
    }
    return cg_pt_source_unknown(scan, out);
}

/* Loads through a resolved pointer node; unresolved bases yield unknowns. */
static bool cg_pt_classify_load(cg_pt_scan_t *scan, const cg_ir_expr_t *base,
                                cg_pt_value_source_t *out) {
    size_t node = cg_pt_resolve_node(scan, base);
    if (node != CG_PT_NO_INDEX) {
        out->kind = CG_PT_VALUE_SOURCE_LOAD;
        out->node = node;
        return true;
    }
    return cg_pt_source_unknown(scan, out);
}

static bool cg_pt_classify_value(cg_pt_scan_t *scan, const cg_ir_expr_t *expr,
                                 cg_pt_value_source_t *out) {
    memset(out, 0, sizeof(*out));
    if (expr == NULL) {
        return true;
    }
    switch (expr->kind) {
    case CG_IR_EXPR_VAR_REF: {
        const cg_ir_variable_t *var = expr->as.var;
        if (var == NULL) {
            return true;
        }
        if (var->type != NULL && var->type->kind == CG_IR_TYPE_ARRAY) {
            /* Array decay: `p = a` points at the array object. */
            size_t object = cg_pt_variable_object(scan, var);
            if (object == CG_PT_NO_INDEX) {
                return false;
            }
            out->kind = CG_PT_VALUE_SOURCE_OBJECT;
            out->object = object;
            return true;
        }
        size_t node = cg_pt_variable_node(scan, var);
        if (node == CG_PT_NO_INDEX) {
            return false;
        }
        out->kind = CG_PT_VALUE_SOURCE_NODE;
        out->node = node;
        return true;
    }
    case CG_IR_EXPR_ADDR_OF:
        return cg_pt_classify_addr_of(scan, expr->as.operand, out);
    case CG_IR_EXPR_DEREF:
        return cg_pt_classify_load(scan, expr->as.operand, out);
    case CG_IR_EXPR_INDEX:
        return cg_pt_classify_load(scan, expr->as.index.base, out);
    case CG_IR_EXPR_FIELD:
        return cg_pt_classify_field_load(scan, expr, out);
    case CG_IR_EXPR_CAST:
        return cg_pt_classify_value(scan, expr->as.cast.operand, out);
    case CG_IR_EXPR_CONST_NULL:
    case CG_IR_EXPR_FUNC_REF:
        /* NULL and function references contribute no objects. */
        return true;
    case CG_IR_EXPR_CONST_STRING: {
        size_t object = cg_pt_string_object(scan, expr->as.const_string);
        if (object == CG_PT_NO_INDEX) {
            return false;
        }
        out->kind = CG_PT_VALUE_SOURCE_OBJECT;
        out->object = object;
        return true;
    }
    case CG_IR_EXPR_CALL: {
        /* Modeled allocation calls contribute the call site's heap object;
         * other calls are unclassifiable. The kind itself belongs to the
         * resource model, which reads it back from the call. */
        cg_resource_alloc_kind_t kind = CG_RESOURCE_ALLOC_MALLOC;
        if (!cg_resource_call_alloc_kind(expr, &kind, scan->builder->contracts)) {
            return cg_pt_source_unknown(scan, out);
        }
        size_t object = cg_pt_heap_object(scan, expr);
        if (object == CG_PT_NO_INDEX) {
            return false;
        }
        out->kind = CG_PT_VALUE_SOURCE_OBJECT;
        out->object = object;
        return true;
    }
    default:
        /* Integer/float constants, binary/unary results (pointer
         * arithmetic), and UNKNOWN expressions are unclassifiable. */
        return cg_pt_source_unknown(scan, out);
    }
}

/* Records the modeled pointer-operation event for `call` (free / realloc
 * replacement); other calls record nothing. Events are deduplicated by
 * call: a walk visits each expression once. */
bool cg_pt_record_event(cg_pt_scan_t *scan, const cg_ir_expr_t *call) {
    cg_pt_builder_t *builder = scan->builder;
    for (size_t idx = 0; idx < builder->event_count; idx++) {
        if (builder->events[idx].call == call) {
            return true;
        }
    }
    cg_resource_alloc_kind_t kind = CG_RESOURCE_ALLOC_MALLOC;
    bool is_alloc = cg_resource_call_alloc_kind(call, &kind, scan->builder->contracts);
    bool is_release = cg_resource_call_is_release(call, scan->builder->contracts);
    if (!is_release && !(is_alloc && kind == CG_RESOURCE_ALLOC_REALLOC)) {
        return true;
    }
    if (builder->event_count == builder->event_capacity) {
        size_t new_capacity = builder->event_capacity == 0 ? 4 : builder->event_capacity * 2;
        cg_pt_event_t *grown =
            (cg_pt_event_t *)realloc(builder->events, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            builder->oom = true;
            return false;
        }
        builder->events = grown;
        builder->event_capacity = new_capacity;
    }
    cg_pt_event_t *event = &builder->events[builder->event_count];
    /* realloc does not zero the new slot: initialize every field. */
    event->kind = is_release ? CG_PT_EVENT_FREE : CG_PT_EVENT_REPLACE;
    event->call = call;
    event->mark = builder->solution->constraint_count;
    event->site = call->span;
    memset(&event->value, 0, sizeof(event->value));
    if (call->as.call.arg_count > 0 && call->as.call.args[0] != NULL) {
        if (!cg_pt_classify_value(scan, call->as.call.args[0], &event->value)) {
            return false;
        }
    }
    builder->event_count++;
    return true;
}

/* Records the object of a direct `&variable` (or `&a[i]` / `&s.f`) so
 * address-taken storage exists even when the address flows into an unmodeled
 * context such as a call argument. Pointer-based operands (`&p->f`, `&p[i]`)
 * point into the pointee and are covered by the field/array rules. */
static bool cg_pt_register_addr_of(cg_pt_scan_t *scan, const cg_ir_expr_t *operand) {
    const cg_ir_expr_t *target = cg_pt_strip_casts(operand);
    if (target == NULL) {
        return true;
    }
    const cg_ir_expr_t *base = NULL;
    if (target->kind == CG_IR_EXPR_VAR_REF) {
        base = target;
    } else if (target->kind == CG_IR_EXPR_INDEX) {
        base = target->as.index.base;
    } else if (target->kind == CG_IR_EXPR_FIELD) {
        base = target->as.field.base;
    } else {
        return true;
    }
    if (base != NULL && base->kind == CG_IR_EXPR_VAR_REF && base->as.var != NULL) {
        return cg_pt_variable_object(scan, base->as.var) != CG_PT_NO_INDEX;
    }
    return true;
}

bool cg_pt_collect_expr(cg_pt_scan_t *scan, const cg_ir_expr_t *expr) {
    if (expr == NULL) {
        return true;
    }
    switch (expr->kind) {
    case CG_IR_EXPR_ADDR_OF:
        return cg_pt_register_addr_of(scan, expr->as.operand) &&
               cg_pt_collect_expr(scan, expr->as.operand);
    case CG_IR_EXPR_DEREF:
        return cg_pt_collect_expr(scan, expr->as.operand);
    case CG_IR_EXPR_CAST:
        return cg_pt_collect_expr(scan, expr->as.cast.operand);
    case CG_IR_EXPR_UNARY:
        return cg_pt_collect_expr(scan, expr->as.unary.operand);
    case CG_IR_EXPR_FIELD:
        return cg_pt_collect_expr(scan, expr->as.field.base);
    case CG_IR_EXPR_INDEX:
        return cg_pt_collect_expr(scan, expr->as.index.base) &&
               cg_pt_collect_expr(scan, expr->as.index.index);
    case CG_IR_EXPR_BINARY:
        return cg_pt_collect_expr(scan, expr->as.binary.lhs) &&
               cg_pt_collect_expr(scan, expr->as.binary.rhs);
    case CG_IR_EXPR_CALL: {
        if (!cg_pt_record_event(scan, expr)) {
            return false;
        }
        if (!cg_pt_collect_expr(scan, expr->as.call.callee)) {
            return false;
        }
        for (size_t idx = 0; idx < expr->as.call.arg_count && !scan->builder->oom; idx++) {
            if (!cg_pt_collect_expr(scan, expr->as.call.args[idx])) {
                return false;
            }
        }
        return true;
    }
    default:
        /* Leaves: constants, var/func refs, unknown expressions. */
        return true;
    }
}

/* Emits `p->f = v` / `s.f = v` as a store into the field slot. Returns false
 * (the caller falls back to the coarse store) when the base is not a
 * resolvable pointer or a direct struct/union variable. */
static bool cg_pt_emit_field_store(cg_pt_scan_t *scan, const cg_ir_expr_t *target,
                                   const cg_ir_expr_t *value, cg_ir_span_t site) {
    size_t node = CG_PT_NO_INDEX;
    size_t object = CG_PT_NO_INDEX;
    if (!cg_pt_resolve_field_base(scan, target->as.field.base, &node, &object)) {
        return false;
    }
    if (!cg_pt_collect_field_index(scan->builder, target->as.field.field_index)) {
        return false;
    }
    cg_pt_value_source_t source;
    if (!cg_pt_classify_value(scan, value, &source)) {
        return false;
    }
    /* Object bases store into their own slot (node-kind rule); variable
     * bases store into the slots of the objects they point to. */
    size_t left = node != CG_PT_NO_INDEX ? node : object;
    return cg_pt_add_constraint_from_source(scan->builder, CG_PT_CONST_STORE_FIELD, left, &source,
                                            target->as.field.field_index, site);
}

bool cg_pt_emit_assign(cg_pt_scan_t *scan, const cg_ir_expr_t *target, const cg_ir_expr_t *value,
                       cg_ir_span_t site) {
    if (target->kind == CG_IR_EXPR_VAR_REF) {
        const cg_ir_variable_t *var = target->as.var;
        if (var == NULL || !cg_pt_type_may_hold_pointer(var)) {
            /* Non-pointer destinations cannot hold objects; skipping keeps
             * their (empty) points-to sets clean. */
            return true;
        }
        size_t dest = cg_pt_variable_node(scan, var);
        if (dest == CG_PT_NO_INDEX) {
            return false;
        }
        cg_pt_value_source_t source;
        if (!cg_pt_classify_value(scan, value, &source)) {
            return false;
        }
        return cg_pt_add_constraint_from_source(scan->builder, CG_PT_CONST_ASSIGN, dest, &source,
                                                CG_PT_NO_INDEX, site);
    }
    const cg_ir_expr_t *target_stripped = cg_pt_strip_casts(target);
    if (target_stripped != NULL && target_stripped->kind == CG_IR_EXPR_FIELD &&
        cg_pt_emit_field_store(scan, target_stripped, value, site)) {
        return true;
    }
    /* Stores through `*p`, `p[i]`, nested field paths, and casts thereof:
     * folded coarsely into the resolved base; unresolvable store targets
     * (`*f() = v`) are a documented limitation and ignored. */
    size_t pointer_node = cg_pt_resolve_node(scan, target);
    if (pointer_node == CG_PT_NO_INDEX) {
        return true;
    }
    cg_pt_value_source_t source;
    if (!cg_pt_classify_value(scan, value, &source)) {
        return false;
    }
    return cg_pt_add_constraint_from_source(scan->builder, CG_PT_CONST_STORE, pointer_node, &source,
                                            CG_PT_NO_INDEX, site);
}

bool cg_pt_emit_decl(cg_pt_scan_t *scan, const cg_ir_variable_t *var) {
    if (!cg_pt_type_may_hold_pointer(var)) {
        return true;
    }
    size_t dest = cg_pt_variable_node(scan, var);
    if (dest == CG_PT_NO_INDEX) {
        return false;
    }
    if (var->initializer == NULL) {
        return true;
    }
    /* Collect (recording modeled operations) before the declaration's
     * constraint: the operations apply to the state the declaration has not
     * yet assigned. */
    if (!cg_pt_collect_expr(scan, var->initializer)) {
        return false;
    }
    cg_pt_value_source_t source;
    if (!cg_pt_classify_value(scan, var->initializer, &source)) {
        return false;
    }
    return cg_pt_add_constraint_from_source(scan->builder, CG_PT_CONST_ASSIGN, dest, &source,
                                            CG_PT_NO_INDEX, var->span);
}

bool cg_pt_create_variables(cg_pt_builder_t *builder, cg_ir_function_t *function) {
    cg_pt_scan_t scan;
    memset(&scan, 0, sizeof(scan));
    scan.builder = builder;
    scan.function = function;
    for (size_t idx = 0; idx < function->param_count && !builder->oom; idx++) {
        if (function->params[idx] != NULL &&
            cg_pt_variable_node(&scan, function->params[idx]) == CG_PT_NO_INDEX) {
            return false;
        }
    }
    for (size_t idx = 0; idx < function->local_count && !builder->oom; idx++) {
        if (function->locals[idx] != NULL &&
            cg_pt_variable_node(&scan, function->locals[idx]) == CG_PT_NO_INDEX) {
            return false;
        }
    }
    return !builder->oom;
}