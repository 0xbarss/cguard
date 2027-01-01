#include "cguard/analysis.h"

#include "points_to_internal.h"

#include "cguard/contracts.h"
#include "cguard/ir.h"

#include <stdlib.h>
#include <string.h>

/*
 * Flow-insensitive points-to analysis (Andersen-style) over the IR.
 *
 * Constraint generation is shared with the flow-sensitive engine (see
 * points_to_build.c): a deterministic statement/expression walk turns pointer
 * assignments, address-of operations, dereference loads, field accesses, and
 * stores through pointers into the constraint list, over the same node space
 * (variables, stack/global/unknown objects, lazily created field slots).
 *
 * This engine solves the constraints with a FIFO worklist and per-node reader
 * lists: points-to sets only grow (no kills), growth of a node re-enqueues
 * its readers, and load constraints dynamically register as readers of every
 * object (or field slot) they see. The fixed point is unique (monotone,
 * finite domain), so `converged` is always true on success and repeated runs
 * produce identical results.
 *
 * Iteration safety: points-to arrays are re-read through their node pointer
 * inside every loop because a write during evaluation can realloc them; the
 * node array itself never reallocs while solving (cg_pt_reserve_field_nodes
 * reserves the field-slot capacity up front), and points-to sets only ever
 * contain object nodes, so the variable/object node split rules out
 * self-rewriting iterations. Field-operation base sets are iterated with a
 * captured count because an assignment like `p = p->f` can grow the very set
 * its bases are read from (appends keep earlier indices valid).
 */

/* Constraints reading one node's points-to set (re-run when it grows). */
typedef struct cg_pt_reader_list {
    size_t *items;
    size_t count;
    size_t capacity;
} cg_pt_reader_list_t;

typedef struct cg_pt_solver {
    cg_pt_solution_t *solution;
    /* Field-slot creation consults the builder's reserved node capacity. */
    cg_pt_builder_t *builder;
    cg_pt_reader_list_t *readers;
    /* Entries allocated in `readers` (node count at build time plus the
     * field-slot reserve); freeing iterates exactly this many. */
    size_t reader_count;
    /* FIFO worklist of constraint indices. */
    size_t *queue;
    size_t queue_head;
    size_t queue_count;
    size_t queue_capacity;
    bool *in_queue;
    bool oom;
} cg_pt_solver_t;

/* --- Constraint generation: statement walk --- */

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
        /* Collect (recording modeled operations) before emitting the
         * statement's constraints: the operations apply to the state its
         * assignments have not yet replaced. */
        if (!cg_pt_collect_expr(scan, stmt->as.assign.target) ||
            !cg_pt_collect_expr(scan, stmt->as.assign.value)) {
            return false;
        }
        return cg_pt_emit_assign(scan, stmt->as.assign.target, stmt->as.assign.value, stmt->span);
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
    if (!cg_pt_create_variables(builder, function)) {
        return false;
    }
    if (function->is_definition && function->body != NULL) {
        cg_pt_scan_t scan;
        memset(&scan, 0, sizeof(scan));
        scan.builder = builder;
        scan.function = function;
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
 * once; load and field-load constraints register dynamically on the objects
 * or field slots they see). */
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
    /* Field slots appear while solving; the readers array covers them via
     * the reserved capacity. */
    solver->reader_count = solution->node_count + solver->builder->field_node_reserve;
    solver->readers = (cg_pt_reader_list_t *)calloc(
        solver->reader_count > 0 ? solver->reader_count : 1, sizeof(*solver->readers));
    if (solver->readers == NULL) {
        solver->oom = true;
        return false;
    }
    for (size_t idx = 0; idx < solution->constraint_count; idx++) {
        const cg_pt_constraint_t *constraint = &solution->constraints[idx];
        bool reads_operand = constraint->value == CG_PT_VALUE_NODE ||
                             constraint->value == CG_PT_VALUE_LOAD ||
                             constraint->value == CG_PT_VALUE_FIELD_LOAD ||
                             constraint->value == CG_PT_VALUE_FIELD_ADDR;
        size_t pointer_node =
            constraint->kind == CG_PT_CONST_STORE || constraint->kind == CG_PT_CONST_STORE_FIELD
                ? constraint->left
                : CG_PT_NO_INDEX;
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

/* Resolves the field-slot node for a field operation's base, failing the
 * solve when the reserved capacity is exhausted (a reserve-bound bug). */
static size_t cg_pt_field_slot_or_fail(cg_pt_solver_t *solver, size_t base, size_t field_index) {
    bool failed = false;
    size_t slot = cg_pt_field_slot(solver->builder, base, field_index, &failed);
    if (slot == CG_PT_NO_INDEX || failed) {
        solver->oom = true;
    }
    return slot;
}

/*
 * Adds a FIELD_LOAD / FIELD_ADDR value contribution to `target`: the field
 * slots of the operand's bases (an object operand is a single fixed base; a
 * variable operand contributes its points-to set). Bases iterate with a
 * captured count: an assignment such as `p = p->f` can grow the very set the
 * bases are read from, and appends keep earlier indices valid. Field-load
 * constraints register as readers of the slots they read so later stores
 * into those slots re-trigger them.
 */
static bool cg_pt_add_field_value_to(cg_pt_solver_t *solver, size_t constraint_index, size_t target,
                                     const cg_pt_constraint_t *constraint, size_t value_field) {
    cg_pt_node_t *operand = &solver->solution->nodes[constraint->operand];
    bool fixed_base = operand->kind == CG_PT_NODE_OBJECT;
    size_t base_count = fixed_base ? 1 : operand->point_to_count;
    for (size_t idx = 0; idx < base_count; idx++) {
        size_t base = fixed_base ? constraint->operand
                                 : solver->solution->nodes[constraint->operand].points_to[idx];
        size_t slot = cg_pt_field_slot_or_fail(solver, base, value_field);
        if (slot == CG_PT_NO_INDEX) {
            return false;
        }
        if (constraint->value == CG_PT_VALUE_FIELD_ADDR) {
            /* The slot node itself is the value; no slot contents read. */
            if (!cg_pt_add_object_to(solver, target, slot)) {
                return false;
            }
            continue;
        }
        if (!cg_pt_register_reader(solver, slot, constraint_index)) {
            solver->oom = true;
            return false;
        }
        cg_pt_node_t *slot_node = &solver->solution->nodes[slot];
        for (size_t inner = 0; inner < slot_node->point_to_count; inner++) {
            if (!cg_pt_add_object_to(solver, target, slot_node->points_to[inner])) {
                return false;
            }
        }
    }
    return true;
}

/*
 * Adds the constraint's value contribution to `target`. `value_field` is
 * the field a FIELD_LOAD / FIELD_ADDR value reads (the assignment's own
 * field, or a store's `value_field_index`).
 */
static bool cg_pt_add_value_to(cg_pt_solver_t *solver, size_t constraint_index, size_t target,
                               const cg_pt_constraint_t *constraint, size_t value_field) {
    switch (constraint->value) {
    case CG_PT_VALUE_OBJECT:
        return cg_pt_add_object_to(solver, target, constraint->object);
    case CG_PT_VALUE_NODE: {
        cg_pt_node_t *operand = &solver->solution->nodes[constraint->operand];
        for (size_t idx = 0; idx < operand->point_to_count; idx++) {
            if (!cg_pt_add_object_to(solver, target, operand->points_to[idx])) {
                return false;
            }
        }
        return true;
    }
    case CG_PT_VALUE_LOAD:
        return cg_pt_apply_load(solver, constraint_index, constraint->operand, target);
    case CG_PT_VALUE_FIELD_LOAD:
    case CG_PT_VALUE_FIELD_ADDR:
        return cg_pt_add_field_value_to(solver, constraint_index, target, constraint, value_field);
    }
    return true;
}

static bool cg_pt_eval_store(cg_pt_solver_t *solver, size_t constraint_index,
                             const cg_pt_constraint_t *constraint) {
    cg_pt_node_t *pointer = &solver->solution->nodes[constraint->left];
    for (size_t idx = 0; idx < pointer->point_to_count; idx++) {
        size_t target = pointer->points_to[idx];
        if (!cg_pt_add_value_to(solver, constraint_index, target, constraint,
                                constraint->value_field_index)) {
            return false;
        }
    }
    return true;
}

/* STORE_FIELD: the value lands in the field slot of every base. An object
 * `left` is a single fixed base (`s.f = v`); a variable `left` contributes
 * its points-to set (`p->f = v`). The bases' sets cannot grow during this
 * evaluation (slots are distinct nodes from `left`), so the loop iterates
 * directly. */
static bool cg_pt_eval_store_field(cg_pt_solver_t *solver, size_t constraint_index,
                                   const cg_pt_constraint_t *constraint) {
    cg_pt_node_t *left = &solver->solution->nodes[constraint->left];
    if (left->kind == CG_PT_NODE_OBJECT) {
        size_t slot = cg_pt_field_slot_or_fail(solver, constraint->left, constraint->field_index);
        return slot != CG_PT_NO_INDEX &&
               cg_pt_add_value_to(solver, constraint_index, slot, constraint,
                                  constraint->value_field_index);
    }
    for (size_t idx = 0; idx < left->point_to_count; idx++) {
        size_t slot =
            cg_pt_field_slot_or_fail(solver, left->points_to[idx], constraint->field_index);
        if (slot == CG_PT_NO_INDEX) {
            return false;
        }
        if (!cg_pt_add_value_to(solver, constraint_index, slot, constraint,
                                constraint->value_field_index)) {
            return false;
        }
    }
    return true;
}

static bool cg_pt_eval_constraint(cg_pt_solver_t *solver, size_t constraint_index) {
    const cg_pt_constraint_t *constraint = &solver->solution->constraints[constraint_index];
    if (constraint->kind == CG_PT_CONST_STORE) {
        return cg_pt_eval_store(solver, constraint_index, constraint);
    }
    if (constraint->kind == CG_PT_CONST_STORE_FIELD) {
        return cg_pt_eval_store_field(solver, constraint_index, constraint);
    }
    return cg_pt_add_value_to(solver, constraint_index, constraint->left, constraint,
                              constraint->field_index);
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
        /* Iterate the allocated entry count (field slots created while
         * solving keep their reader lists within the reserve). */
        for (size_t idx = 0; idx < solver->reader_count; idx++) {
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

cg_pt_solution_t *cg_pt_solve(const cg_ir_module_t *module,
                              const cg_contract_registry_t *contracts) {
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
    builder.contracts = contracts;

    bool built = true;
    size_t function_count = cg_ir_module_function_count(module);
    for (size_t idx = 0; idx < function_count && built; idx++) {
        cg_ir_function_t *function = cg_ir_module_function_at(module, idx);
        built = function != NULL && cg_pt_scan_function(&builder, function);
    }
    /* Field slots are created while solving; reserve their capacity so the
     * node array stays stable across the fixed point. */
    built = built && cg_pt_reserve_field_nodes(&builder);

    cg_pt_solver_t solver;
    memset(&solver, 0, sizeof(solver));
    solver.solution = solution;
    solver.builder = &builder;
    bool solved = built && cg_pt_build_readers(&solver) && cg_pt_run_solver(&solver) && !solver.oom;

    cg_pt_free_solver(&solver);
    /* The builder owns the collected field-index list, the modeled
     * pointer-operation events, and the heap-site table; the solution does
     * not outlive the builder's bookkeeping. */
    free(builder.field_indices);
    builder.field_indices = NULL;
    free(builder.events);
    builder.events = NULL;
    free(builder.heap_sites);
    builder.heap_sites = NULL;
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