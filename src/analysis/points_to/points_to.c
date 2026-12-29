#include "cguard/analysis.h"

#include "cguard/ir.h"

#include <stdlib.h>
#include <string.h>

/*
 * Flow-insensitive, field-insensitive points-to analysis (Andersen-style).
 *
 * Every parameter and local of the module becomes a variable node;
 * address-taken variables, string literals, and unclassifiable values become
 * object nodes (stack, global, unknown). Constraints are generated in a
 * deterministic statement/expression walk from pointer assignments,
 * address-of operations, dereference loads, and stores through pointers, and
 * a FIFO worklist fixed point grows the points-to sets until nothing changes.
 *
 * Values that cannot be classified (call results, integer constants, UNKNOWN
 * expressions, ...) contribute one shared UNKNOWN object per solution rather
 * than being dropped, keeping may-alias queries conservative. Points-to sets
 * only grow and the domain is finite, so the fixed point is always reached
 * and is unique regardless of worklist order.
 *
 * Field/array insensitivity: `p->f`, `p[i]`, `&s.f`, and `&a[i]` fold into
 * the pointed-to object or the base variable's object; field sensitivity is
 * added by a later task. Interprocedural flow (parameter/return connections)
 * is likewise a later phase.
 *
 * Iteration safety note: points-to arrays are re-read through their node
 * pointer inside every loop because a write during evaluation can realloc
 * them; node structs themselves never move (no node is created while
 * solving) and points-to sets only ever contain object nodes, so the
 * variable/object node split rules out self-rewriting iterations.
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
} cg_pt_value_source_kind_t;

typedef struct cg_pt_value_source {
    cg_pt_value_source_kind_t kind;
    size_t node;
    size_t object;
} cg_pt_value_source_t;

typedef struct cg_pt_builder {
    cg_pt_solution_t *solution;
    size_t node_capacity;
    size_t constraint_capacity;
    /* Shared unknown object; CG_PT_NO_INDEX until first needed. */
    size_t unknown_object;
    bool oom;
} cg_pt_builder_t;

typedef struct cg_pt_scan {
    cg_pt_builder_t *builder;
    /* Function whose body is being scanned; attributes variable nodes. */
    const cg_ir_function_t *function;
} cg_pt_scan_t;

/* Constraints reading one node's points-to set (re-run when it grows). */
typedef struct cg_pt_reader_list {
    size_t *items;
    size_t count;
    size_t capacity;
} cg_pt_reader_list_t;

typedef struct cg_pt_solver {
    cg_pt_solution_t *solution;
    cg_pt_reader_list_t *readers;
    /* FIFO worklist of constraint indices. */
    size_t *queue;
    size_t queue_head;
    size_t queue_count;
    size_t queue_capacity;
    bool *in_queue;
    bool oom;
} cg_pt_solver_t;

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

/* Returns the STACK object of `variable`, creating it on first use. */
static size_t cg_pt_variable_object(cg_pt_scan_t *scan, const cg_ir_variable_t *variable) {
    cg_pt_solution_t *solution = scan->builder->solution;
    for (size_t idx = 0; idx < solution->node_count; idx++) {
        cg_pt_node_t *node = &solution->nodes[idx];
        if (node->kind == CG_PT_NODE_OBJECT && node->object_kind == CG_PT_OBJECT_STACK &&
            node->variable == variable) {
            return node->index;
        }
    }
    cg_pt_node_t *node = cg_pt_push_node(scan->builder, CG_PT_NODE_OBJECT, CG_PT_OBJECT_STACK,
                                         variable, scan->function, variable->name);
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

/* --- Constraint generation --- */

static cg_pt_constraint_t *cg_pt_add_constraint(cg_pt_builder_t *builder,
                                                cg_pt_constraint_kind_t kind,
                                                cg_pt_value_kind_t value, size_t left,
                                                size_t operand, size_t object, cg_ir_span_t site) {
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
    constraint->site = site;
    solution->constraint_count++;
    return constraint;
}

static bool cg_pt_add_constraint_from_source(cg_pt_builder_t *builder, cg_pt_constraint_kind_t kind,
                                             size_t left, const cg_pt_value_source_t *value,
                                             cg_ir_span_t site) {
    switch (value->kind) {
    case CG_PT_VALUE_SOURCE_NONE:
        /* Contributes nothing (NULL, function reference): nothing to solve. */
        return true;
    case CG_PT_VALUE_SOURCE_NODE:
        return cg_pt_add_constraint(builder, kind, CG_PT_VALUE_NODE, left, value->node,
                                    CG_PT_NO_INDEX, site) != NULL;
    case CG_PT_VALUE_SOURCE_OBJECT:
        return cg_pt_add_constraint(builder, kind, CG_PT_VALUE_OBJECT, left, CG_PT_NO_INDEX,
                                    value->object, site) != NULL;
    case CG_PT_VALUE_SOURCE_LOAD:
        return cg_pt_add_constraint(builder, kind, CG_PT_VALUE_LOAD, left, value->node,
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

static bool cg_pt_classify_value(cg_pt_scan_t *scan, const cg_ir_expr_t *expr,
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
 * Classifies `&p->f` / `&p[i]`: the address lies inside the pointee, so
 * field-insensitively it coarsely aliases the base pointer's value. Returns
 * false when the base does not resolve (the caller falls back to unknown).
 */
static bool cg_pt_classify_addr_of_element(cg_pt_scan_t *scan, const cg_ir_expr_t *target,
                                           cg_pt_value_source_t *out) {
    const cg_ir_expr_t *base =
        target->kind == CG_IR_EXPR_INDEX ? target->as.index.base : target->as.field.base;
    const cg_ir_expr_t *base_target = base;
    while (base_target != NULL && base_target->kind == CG_IR_EXPR_CAST) {
        base_target = base_target->as.cast.operand;
    }
    if (base_target != NULL && base_target->kind == CG_IR_EXPR_DEREF) {
        size_t node = cg_pt_resolve_node(scan, base_target->as.operand);
        if (node != CG_PT_NO_INDEX) {
            out->kind = CG_PT_VALUE_SOURCE_NODE;
            out->node = node;
            return true;
        }
    }
    return false;
}

/*
 * Classifies the value of an address-of operand. Direct variables and
 * variable-based subscripts/fields yield the addressed variable's object;
 * pointer-based operands (`&*p`, `&p->f`, `&p[i]`) coarsely alias the base
 * pointer's target, so they yield that pointer node (field sensitivity for
 * pointee objects comes with a later task).
 */
static bool cg_pt_classify_addr_of(cg_pt_scan_t *scan, const cg_ir_expr_t *operand,
                                   cg_pt_value_source_t *out) {
    const cg_ir_expr_t *target = operand;
    while (target != NULL && target->kind == CG_IR_EXPR_CAST) {
        target = target->as.cast.operand;
    }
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
    } else if ((target->kind == CG_IR_EXPR_INDEX || target->kind == CG_IR_EXPR_FIELD) &&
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
        return cg_pt_classify_load(scan, expr->as.field.base, out);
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
    default:
        /* Calls, integer/float constants, binary/unary results (pointer
         * arithmetic), and UNKNOWN expressions are unclassifiable. */
        return cg_pt_source_unknown(scan, out);
    }
}

/* Records the object of a direct `&variable` (or `&a[i]` / `&s.f`) so
 * address-taken storage exists even when the address flows into an unmodeled
 * context such as a call argument. Pointer-based operands (`&p->f`, `&p[i]`)
 * point into the pointee and are covered by field sensitivity later. */
static bool cg_pt_register_addr_of(cg_pt_scan_t *scan, const cg_ir_expr_t *operand) {
    const cg_ir_expr_t *target = operand;
    while (target != NULL && target->kind == CG_IR_EXPR_CAST) {
        target = target->as.cast.operand;
    }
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

static bool cg_pt_collect_expr(cg_pt_scan_t *scan, const cg_ir_expr_t *expr) {
    if (expr == NULL) {
        return true;
    }
    switch (expr->kind) {
    case CG_IR_EXPR_ADDR_OF:
        return cg_pt_register_addr_of(scan, expr->as.operand) &&
               cg_pt_collect_expr(scan, expr->as.operand);
    case CG_IR_EXPR_DEREF:
    case CG_IR_EXPR_CAST:
    case CG_IR_EXPR_UNARY:
        return cg_pt_collect_expr(scan, expr->as.operand);
    case CG_IR_EXPR_FIELD:
        return cg_pt_collect_expr(scan, expr->as.field.base);
    case CG_IR_EXPR_INDEX:
        return cg_pt_collect_expr(scan, expr->as.index.base) &&
               cg_pt_collect_expr(scan, expr->as.index.index);
    case CG_IR_EXPR_BINARY:
        return cg_pt_collect_expr(scan, expr->as.binary.lhs) &&
               cg_pt_collect_expr(scan, expr->as.binary.rhs);
    case CG_IR_EXPR_CALL: {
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

static bool cg_pt_emit_assign(cg_pt_scan_t *scan, const cg_ir_expr_t *target,
                              const cg_ir_expr_t *value, cg_ir_span_t site) {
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
                                                site);
    }
    /* Stores through `*p`, `p->f`, `p[i]`, and casts thereof. */
    size_t pointer_node = cg_pt_resolve_node(scan, target);
    if (pointer_node == CG_PT_NO_INDEX) {
        /* Unresolvable store target (documented limitation): ignored. */
        return true;
    }
    cg_pt_value_source_t source;
    if (!cg_pt_classify_value(scan, value, &source)) {
        return false;
    }
    return cg_pt_add_constraint_from_source(scan->builder, CG_PT_CONST_STORE, pointer_node, &source,
                                            site);
}

static bool cg_pt_emit_decl(cg_pt_scan_t *scan, const cg_ir_variable_t *var) {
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
    cg_pt_value_source_t source;
    if (!cg_pt_classify_value(scan, var->initializer, &source)) {
        return false;
    }
    bool added = cg_pt_add_constraint_from_source(scan->builder, CG_PT_CONST_ASSIGN, dest, &source,
                                                  var->span);
    return added && cg_pt_collect_expr(scan, var->initializer);
}

static bool cg_pt_scan_stmt(cg_pt_scan_t *scan, const cg_ir_stmt_t *stmt);

static bool cg_pt_scan_cases(cg_pt_scan_t *scan, const cg_ir_stmt_t *stmt) {
    const cg_ir_case_t *cases = stmt->as.switch_stmt.cases;
    size_t case_count = stmt->as.switch_stmt.case_count;
    for (size_t idx = 0; idx < case_count && !scan->builder->oom; idx++) {
        for (size_t value_idx = 0; value_idx < cases[idx].value_count && !scan->builder->oom;
             value_idx++) {
            if (!cg_pt_collect_expr(scan, cases[idx].values[value_idx])) {
                return false;
            }
        }
        if (cases[idx].stmt != NULL && !cg_pt_scan_stmt(scan, cases[idx].stmt)) {
            return false;
        }
    }
    return !scan->builder->oom;
}

static bool cg_pt_scan_stmt(cg_pt_scan_t *scan, const cg_ir_stmt_t *stmt) {
    if (stmt == NULL) {
        return !scan->builder->oom;
    }
    switch (stmt->kind) {
    case CG_IR_STMT_BLOCK: {
        cg_ir_stmt_t *const *stmts = stmt->as.block.stmts;
        for (size_t idx = 0; idx < stmt->as.block.count && !scan->builder->oom; idx++) {
            if (!cg_pt_scan_stmt(scan, stmts[idx])) {
                return false;
            }
        }
        return true;
    }
    case CG_IR_STMT_DECL:
        return stmt->as.decl.variable != NULL && cg_pt_emit_decl(scan, stmt->as.decl.variable);
    case CG_IR_STMT_ASSIGN: {
        if (stmt->as.assign.target == NULL || stmt->as.assign.value == NULL) {
            return true;
        }
        if (!cg_pt_emit_assign(scan, stmt->as.assign.target, stmt->as.assign.value, stmt->span)) {
            return false;
        }
        return cg_pt_collect_expr(scan, stmt->as.assign.target) &&
               cg_pt_collect_expr(scan, stmt->as.assign.value);
    }
    case CG_IR_STMT_EXPR:
        return cg_pt_collect_expr(scan, stmt->as.expr_stmt.expr);
    case CG_IR_STMT_RETURN:
        return cg_pt_collect_expr(scan, stmt->as.ret.value);
    case CG_IR_STMT_IF:
        return cg_pt_collect_expr(scan, stmt->as.if_stmt.cond) &&
               cg_pt_scan_stmt(scan, stmt->as.if_stmt.then_branch) &&
               (stmt->as.if_stmt.else_branch == NULL ||
                cg_pt_scan_stmt(scan, stmt->as.if_stmt.else_branch));
    case CG_IR_STMT_WHILE:
        return cg_pt_collect_expr(scan, stmt->as.while_stmt.cond) &&
               cg_pt_scan_stmt(scan, stmt->as.while_stmt.body);
    case CG_IR_STMT_FOR:
        return cg_pt_scan_stmt(scan, stmt->as.for_stmt.init) &&
               cg_pt_collect_expr(scan, stmt->as.for_stmt.cond) &&
               cg_pt_scan_stmt(scan, stmt->as.for_stmt.step) &&
               cg_pt_scan_stmt(scan, stmt->as.for_stmt.body);
    case CG_IR_STMT_SWITCH:
        return cg_pt_collect_expr(scan, stmt->as.switch_stmt.cond) && cg_pt_scan_cases(scan, stmt);
    default:
        /* Empty, jumps, break/continue, and UNKNOWN statements carry no
         * visible pointer operations at this layer (documented). */
        return true;
    }
}

static bool cg_pt_scan_function(cg_pt_builder_t *builder, cg_ir_function_t *function) {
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
    if (function->is_definition && function->body != NULL) {
        return cg_pt_scan_stmt(&scan, function->body);
    }
    return !builder->oom;
}

/* --- Fixed-point solver --- */

static bool cg_pt_reader_list_push(cg_pt_reader_list_t *list, size_t value) {
    if (list->count == list->capacity) {
        size_t new_capacity = list->capacity == 0 ? 4 : list->capacity * 2;
        size_t *grown = (size_t *)realloc(list->items, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        list->items = grown;
        list->capacity = new_capacity;
    }
    list->items[list->count] = value;
    list->count++;
    return true;
}

/* Registers `constraint` as a reader of `node`'s points-to set (at most
 * once; load constraints register dynamically on the objects they see). */
static bool cg_pt_register_reader(cg_pt_solver_t *solver, size_t node, size_t constraint) {
    cg_pt_reader_list_t *list = &solver->readers[node];
    for (size_t idx = 0; idx < list->count; idx++) {
        if (list->items[idx] == constraint) {
            return true;
        }
    }
    return cg_pt_reader_list_push(list, constraint);
}

static bool cg_pt_build_readers(cg_pt_solver_t *solver) {
    cg_pt_solution_t *solution = solver->solution;
    solver->readers = (cg_pt_reader_list_t *)calloc(
        solution->node_count > 0 ? solution->node_count : 1, sizeof(*solver->readers));
    if (solver->readers == NULL) {
        solver->oom = true;
        return false;
    }
    for (size_t idx = 0; idx < solution->constraint_count; idx++) {
        const cg_pt_constraint_t *constraint = &solution->constraints[idx];
        bool reads_operand =
            constraint->value == CG_PT_VALUE_NODE || constraint->value == CG_PT_VALUE_LOAD;
        size_t pointer_node =
            constraint->kind == CG_PT_CONST_STORE ? constraint->left : CG_PT_NO_INDEX;
        if (pointer_node != CG_PT_NO_INDEX && !cg_pt_register_reader(solver, pointer_node, idx)) {
            solver->oom = true;
            return false;
        }
        if (reads_operand && !cg_pt_register_reader(solver, constraint->operand, idx)) {
            solver->oom = true;
            return false;
        }
    }
    return true;
}

static bool cg_pt_queue_push(cg_pt_solver_t *solver, size_t value) {
    if (solver->queue_count == solver->queue_capacity) {
        if (solver->queue_head > 0) {
            memmove(solver->queue, solver->queue + solver->queue_head,
                    solver->queue_count * sizeof(*solver->queue));
            solver->queue_head = 0;
        } else {
            size_t new_capacity = solver->queue_capacity == 0 ? 16 : solver->queue_capacity * 2;
            size_t *grown = (size_t *)realloc(solver->queue, new_capacity * sizeof(*grown));
            if (grown == NULL) {
                solver->oom = true;
                return false;
            }
            solver->queue = grown;
            solver->queue_capacity = new_capacity;
        }
    }
    solver->queue[solver->queue_head + solver->queue_count] = value;
    solver->queue_count++;
    return true;
}

static size_t cg_pt_queue_pop(cg_pt_solver_t *solver) {
    size_t value = solver->queue[solver->queue_head++];
    solver->queue_count--;
    if (solver->queue_count == 0) {
        solver->queue_head = 0;
    }
    return value;
}

static bool cg_pt_enqueue(cg_pt_solver_t *solver, size_t constraint) {
    if (solver->in_queue[constraint]) {
        return true;
    }
    solver->in_queue[constraint] = true;
    return cg_pt_queue_push(solver, constraint);
}

/* Adds `object` to `dest`'s points-to set, re-enqueuing the dest's readers
 * when the set grew. */
static bool cg_pt_add_object_to(cg_pt_solver_t *solver, size_t dest, size_t object) {
    cg_pt_node_t *node = &solver->solution->nodes[dest];
    for (size_t idx = 0; idx < node->point_to_count; idx++) {
        if (node->points_to[idx] == object) {
            return true;
        }
    }
    if (node->point_to_count == node->point_to_capacity) {
        size_t new_capacity = node->point_to_capacity == 0 ? 4 : node->point_to_capacity * 2;
        size_t *grown = (size_t *)realloc(node->points_to, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            solver->oom = true;
            return false;
        }
        node->points_to = grown;
        node->point_to_capacity = new_capacity;
    }
    node->points_to[node->point_to_count++] = object;
    cg_pt_reader_list_t *list = &solver->readers[dest];
    for (size_t idx = 0; idx < list->count; idx++) {
        if (!cg_pt_enqueue(solver, list->items[idx])) {
            return false;
        }
    }
    return true;
}

/*
 * Applies a load source: unions the points-to sets of every object in
 * pts(ptr_node) into `dest`, registering this constraint as a reader of
 * those objects so their later growth re-triggers it.
 */
static bool cg_pt_apply_load(cg_pt_solver_t *solver, size_t constraint, size_t ptr_node,
                             size_t dest) {
    cg_pt_node_t *ptr = &solver->solution->nodes[ptr_node];
    for (size_t idx = 0; idx < ptr->point_to_count; idx++) {
        size_t target = ptr->points_to[idx];
        if (!cg_pt_register_reader(solver, target, constraint)) {
            solver->oom = true;
            return false;
        }
        cg_pt_node_t *target_node = &solver->solution->nodes[target];
        for (size_t inner = 0; inner < target_node->point_to_count; inner++) {
            if (!cg_pt_add_object_to(solver, dest, target_node->points_to[inner])) {
                return false;
            }
        }
    }
    return true;
}

static bool cg_pt_eval_store(cg_pt_solver_t *solver, size_t constraint_index,
                             const cg_pt_constraint_t *constraint) {
    cg_pt_node_t *pointer = &solver->solution->nodes[constraint->left];
    for (size_t idx = 0; idx < pointer->point_to_count; idx++) {
        size_t target = pointer->points_to[idx];
        if (constraint->value == CG_PT_VALUE_OBJECT) {
            if (!cg_pt_add_object_to(solver, target, constraint->object)) {
                return false;
            }
        } else if (constraint->value == CG_PT_VALUE_LOAD) {
            if (!cg_pt_apply_load(solver, constraint_index, constraint->operand, target)) {
                return false;
            }
        } else {
            cg_pt_node_t *operand = &solver->solution->nodes[constraint->operand];
            for (size_t inner = 0; inner < operand->point_to_count; inner++) {
                if (!cg_pt_add_object_to(solver, target, operand->points_to[inner])) {
                    return false;
                }
            }
        }
    }
    return true;
}

static bool cg_pt_eval_constraint(cg_pt_solver_t *solver, size_t constraint_index) {
    const cg_pt_constraint_t *constraint = &solver->solution->constraints[constraint_index];
    if (constraint->kind == CG_PT_CONST_STORE) {
        return cg_pt_eval_store(solver, constraint_index, constraint);
    }
    if (constraint->value == CG_PT_VALUE_OBJECT) {
        return cg_pt_add_object_to(solver, constraint->left, constraint->object);
    }
    if (constraint->value == CG_PT_VALUE_LOAD) {
        return cg_pt_apply_load(solver, constraint_index, constraint->operand, constraint->left);
    }
    cg_pt_node_t *operand = &solver->solution->nodes[constraint->operand];
    for (size_t idx = 0; idx < operand->point_to_count; idx++) {
        if (!cg_pt_add_object_to(solver, constraint->left, operand->points_to[idx])) {
            return false;
        }
    }
    return true;
}

static bool cg_pt_run_solver(cg_pt_solver_t *solver) {
    solver->in_queue = (bool *)calloc(
        solver->solution->constraint_count > 0 ? solver->solution->constraint_count : 1,
        sizeof(*solver->in_queue));
    if (solver->in_queue == NULL) {
        solver->oom = true;
        return false;
    }
    for (size_t idx = 0; idx < solver->solution->constraint_count; idx++) {
        if (!cg_pt_enqueue(solver, idx)) {
            return false;
        }
    }
    while (solver->queue_count > 0) {
        size_t constraint = cg_pt_queue_pop(solver);
        solver->in_queue[constraint] = false;
        if (!cg_pt_eval_constraint(solver, constraint)) {
            solver->oom = true;
            return false;
        }
    }
    return true;
}

static void cg_pt_free_solver(cg_pt_solver_t *solver) {
    if (solver->readers != NULL) {
        for (size_t idx = 0; idx < solver->solution->node_count; idx++) {
            free((void *)solver->readers[idx].items);
        }
        free(solver->readers);
        solver->readers = NULL;
    }
    free(solver->queue);
    solver->queue = NULL;
    free(solver->in_queue);
    solver->in_queue = NULL;
}

/* --- Public API --- */

cg_pt_solution_t *cg_pt_solve(const cg_ir_module_t *module) {
    if (module == NULL) {
        return NULL;
    }
    cg_pt_solution_t *solution = (cg_pt_solution_t *)calloc(1, sizeof(*solution));
    if (solution == NULL) {
        return NULL;
    }
    solution->module = module;

    cg_pt_builder_t builder;
    memset(&builder, 0, sizeof(builder));
    builder.solution = solution;
    builder.unknown_object = CG_PT_NO_INDEX;

    bool built = true;
    size_t function_count = cg_ir_module_function_count(module);
    for (size_t idx = 0; idx < function_count && built; idx++) {
        cg_ir_function_t *function = cg_ir_module_function_at(module, idx);
        built = function != NULL && cg_pt_scan_function(&builder, function);
    }
    built = built && !builder.oom;

    cg_pt_solver_t solver;
    memset(&solver, 0, sizeof(solver));
    solver.solution = solution;
    bool solved = built && cg_pt_build_readers(&solver) && cg_pt_run_solver(&solver) && !solver.oom;

    cg_pt_free_solver(&solver);
    if (!solved) {
        cg_pt_solution_free(solution);
        return NULL;
    }
    solution->converged = true;
    return solution;
}

void cg_pt_solution_free(cg_pt_solution_t *solution) {
    if (solution == NULL) {
        return;
    }
    for (size_t idx = 0; idx < solution->node_count; idx++) {
        free((void *)solution->nodes[idx].points_to);
    }
    free(solution->nodes);
    free(solution->constraints);
    free(solution);
}

const cg_pt_node_t *cg_pt_find_variable_node(const cg_pt_solution_t *solution,
                                             const cg_ir_variable_t *variable) {
    if (solution == NULL || variable == NULL) {
        return NULL;
    }
    for (size_t idx = 0; idx < solution->node_count; idx++) {
        const cg_pt_node_t *node = &solution->nodes[idx];
        if (node->kind == CG_PT_NODE_VARIABLE && node->variable == variable) {
            return node;
        }
    }
    return NULL;
}

bool cg_pt_may_alias(const cg_pt_solution_t *solution, const cg_ir_variable_t *left,
                     const cg_ir_variable_t *right) {
    const cg_pt_node_t *left_node = cg_pt_find_variable_node(solution, left);
    const cg_pt_node_t *right_node = cg_pt_find_variable_node(solution, right);
    if (left_node == NULL || right_node == NULL) {
        return false;
    }
    for (size_t idx = 0; idx < left_node->point_to_count; idx++) {
        size_t object = left_node->points_to[idx];
        for (size_t other = 0; other < right_node->point_to_count; other++) {
            if (right_node->points_to[other] == object) {
                return true;
            }
        }
    }
    return false;
}