#include "cguard/lifetime.h"

#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/diagnostic.h"
#include "cguard/ir.h"
#include "cguard/ownership.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * Reference lifetime analysis (see cguard/lifetime.h): occurrence and
 * liveness facts for non-lexical borrow termination, and dangling-reference
 * facts for returns of local storage.
 *
 * The solve walks each function's reachable blocks once, recording every
 * variable occurrence (all expression positions count — an occurrence
 * conservatively extends a borrow region rather than killing it) and every
 * return that resolves to local storage. From the occurrences, per-variable
 * liveness is computed by backward propagation over the CFG: a variable is
 * live-in at a block when some path starting at the block contains an
 * occurrence. The propagation is monotone (unions only), so the fixed point
 * is the least one and the iteration order cannot change the result; the
 * any-occurrence liveness over-approximates true use sets, which is the
 * sound direction for every termination the borrow layer justifies with it.
 *
 * Dangling resolution mirrors the layers' access descent: the direct
 * address-of case (`return &v;`) identifies the addressed variable's stack
 * object without any approximation; the set-based case resolves the
 * returned value's base variable against the block's exit points-to state
 * (the documented block-granularity boundary shared with the detectors) and
 * fires when the set holds a stack object whose subject is a local or a
 * parameter of the returned-from function.
 */

/* Sentinel: no occurrence recorded for a (variable, block) pair. */
#define LT_NO_STMT ((size_t)-1)

/* Per-function liveness data: the mentioned variables (occurrence order),
 * the last occurrence statement per (variable, block), and the live-in sets.
 * The matrices are variable-major: index = variable * block_count + block. */
struct lt_function {
    size_t block_count;
    const cg_ir_variable_t **variables;
    size_t variable_count;
    size_t variable_capacity;
    /* Occurrences in recording order: (variable index, block, stmt). */
    size_t *occurrences;
    size_t occurrence_count;
    size_t occurrence_capacity;
    /* [variable_count * block_count]: last occurrence statement per pair. */
    size_t *last_stmt;
    /* [variable_count * block_count]: live-in sets. */
    bool *live_in;
    bool oom;
};

/* The solve context: the ownership inference behind the solution. */
typedef struct lt_solver {
    const cg_own_solution_t *own;
    /* Dangling collector. */
    cg_lifetime_dangling_t *dangling;
    size_t dangling_count;
    size_t dangling_capacity;
    bool oom;
} lt_solver_t;

/* The matrix cell of the (variable, block) pair: the matrices are
 * variable-major. */
static size_t lt_cell(const lt_function_t *func, size_t variable, size_t block) {
    return (variable * func->block_count) + block;
}

/* --- Occurrence collection --- */

/* Appends one occurrence (variable index, block, stmt); false on OOM. */
static bool lt_add_occurrence(lt_function_t *func, size_t variable, size_t block, size_t stmt) {
    if (func->occurrence_count == func->occurrence_capacity) {
        size_t capacity = func->occurrence_capacity == 0 ? 16 : func->occurrence_capacity * 2;
        size_t *grown = (size_t *)realloc(func->occurrences, capacity * 3 * sizeof(*grown));
        if (grown == NULL) {
            func->oom = true;
            return false;
        }
        func->occurrences = grown;
        func->occurrence_capacity = capacity;
    }
    size_t *slot = &func->occurrences[func->occurrence_count * 3];
    slot[0] = variable;
    slot[1] = block;
    slot[2] = stmt;
    func->occurrence_count++;
    return true;
}

/* The index of `variable` in the function's list, appended on first use. */
static size_t lt_variable_index(lt_function_t *func, const cg_ir_variable_t *variable) {
    for (size_t idx = 0; idx < func->variable_count; idx++) {
        if (func->variables[idx] == variable) {
            return idx;
        }
    }
    if (func->variable_count == func->variable_capacity) {
        size_t capacity = func->variable_capacity == 0 ? 8 : func->variable_capacity * 2;
        const cg_ir_variable_t **grown =
            (const cg_ir_variable_t **)realloc((void *)func->variables, capacity * sizeof(*grown));
        if (grown == NULL) {
            func->oom = true;
            return LT_NO_STMT;
        }
        func->variables = grown;
        func->variable_capacity = capacity;
    }
    func->variables[func->variable_count] = variable;
    return func->variable_count++;
}

/* The walk context: the function collecting occurrences plus the current
 * block and statement positions. */
typedef struct lt_walk {
    lt_function_t *func;
    size_t block;
    size_t stmt_index;
} lt_walk_t;

static bool lt_walk_expr(lt_walk_t *walk, const cg_ir_expr_t *expr);
static bool lt_walk_stmt(lt_solver_t *solver, lt_walk_t *walk, const cg_ir_stmt_t *stmt,
                         size_t function, size_t block);
static bool lt_record_dangling(lt_solver_t *solver, size_t function_index, size_t block,
                               size_t stmt_index, const cg_ir_stmt_t *stmt);
static void lt_function_free(lt_function_t *func);

static bool lt_walk_children(lt_walk_t *walk, const cg_ir_expr_t *expr) {
    switch (expr->kind) {
    case CG_IR_EXPR_VAR_REF: {
        size_t variable = lt_variable_index(walk->func, expr->as.var);
        return variable != LT_NO_STMT &&
               lt_add_occurrence(walk->func, variable, walk->block, walk->stmt_index);
    }
    case CG_IR_EXPR_ADDR_OF:
    case CG_IR_EXPR_DEREF:
        return lt_walk_expr(walk, expr->as.operand);
    case CG_IR_EXPR_CAST:
        return lt_walk_expr(walk, expr->as.cast.operand);
    case CG_IR_EXPR_UNARY:
        return lt_walk_expr(walk, expr->as.unary.operand);
    case CG_IR_EXPR_FIELD:
        return lt_walk_expr(walk, expr->as.field.base);
    case CG_IR_EXPR_INDEX:
        return lt_walk_expr(walk, expr->as.index.base) && lt_walk_expr(walk, expr->as.index.index);
    case CG_IR_EXPR_BINARY:
        return lt_walk_expr(walk, expr->as.binary.lhs) && lt_walk_expr(walk, expr->as.binary.rhs);
    case CG_IR_EXPR_CALL: {
        if (!lt_walk_expr(walk, expr->as.call.callee)) {
            return false;
        }
        for (size_t arg = 0; arg < expr->as.call.arg_count; arg++) {
            if (!lt_walk_expr(walk, expr->as.call.args[arg])) {
                return false;
            }
        }
        return true;
    }
    default:
        /* Constants, function references, and unknown expressions carry no
         * variable occurrence. */
        return true;
    }
}

static bool lt_walk_expr(lt_walk_t *walk, const cg_ir_expr_t *expr) {
    return expr != NULL && lt_walk_children(walk, expr);
}

static bool lt_walk_stmt(lt_solver_t *solver, lt_walk_t *walk, const cg_ir_stmt_t *stmt,
                         size_t function, size_t block) {
    if (stmt == NULL) {
        return true;
    }
    switch (stmt->kind) {
    case CG_IR_STMT_DECL:
        return stmt->as.decl.variable != NULL &&
               lt_walk_expr(walk, stmt->as.decl.variable->initializer);
    case CG_IR_STMT_ASSIGN:
        return lt_walk_expr(walk, stmt->as.assign.target) &&
               lt_walk_expr(walk, stmt->as.assign.value);
    case CG_IR_STMT_EXPR:
        return lt_walk_expr(walk, stmt->as.expr_stmt.expr);
    case CG_IR_STMT_RETURN: {
        if (!lt_walk_expr(walk, stmt->as.ret.value)) {
            return false;
        }
        /* The dangling check runs after the value's occurrences are
         * recorded: the return statement contributes both fact kinds. */
        return lt_record_dangling(solver, function, block, walk->stmt_index, stmt);
    }
    case CG_IR_STMT_IF:
        return lt_walk_expr(walk, stmt->as.if_stmt.cond);
    case CG_IR_STMT_WHILE:
        return lt_walk_expr(walk, stmt->as.while_stmt.cond);
    case CG_IR_STMT_FOR:
        return lt_walk_expr(walk, stmt->as.for_stmt.cond);
    case CG_IR_STMT_SWITCH: {
        if (!lt_walk_expr(walk, stmt->as.switch_stmt.cond)) {
            return false;
        }
        const cg_ir_case_t *cases = stmt->as.switch_stmt.cases;
        for (size_t case_idx = 0; case_idx < stmt->as.switch_stmt.case_count; case_idx++) {
            for (size_t value_idx = 0; value_idx < cases[case_idx].value_count; value_idx++) {
                if (!lt_walk_expr(walk, cases[case_idx].values[value_idx])) {
                    return false;
                }
            }
        }
        return true;
    }
    case CG_IR_STMT_BLOCK:
        /* A nested block statement is walked defensively so a misplaced
         * statement cannot drop an occurrence. */
        for (size_t idx = 0; idx < stmt->as.block.count; idx++) {
            if (!lt_walk_stmt(solver, walk, stmt->as.block.stmts[idx], function, block)) {
                return false;
            }
        }
        return true;
    default:
        /* Empty, jumps, labels, and UNKNOWN statements carry no visible
         * occurrence at this layer. */
        return true;
    }
}

/* --- Dangling resolution --- */

/* True when `variable` is a parameter or local of `function` (its storage
 * ends at the function's exit). */
static bool lt_is_local_storage(const cg_ir_function_t *function,
                                const cg_ir_variable_t *variable) {
    if (variable == NULL || function == NULL) {
        return false;
    }
    for (size_t idx = 0; idx < function->param_count; idx++) {
        if (function->params[idx] == variable) {
            return true;
        }
    }
    for (size_t idx = 0; idx < function->local_count; idx++) {
        if (function->locals[idx] == variable) {
            return true;
        }
    }
    return false;
}

/* The node index of `variable`'s STACK object, or SIZE_MAX when the solution
 * holds none (address-taken variables carry one). */
static size_t lt_find_stack_object(const cg_pt_flow_solution_t *points_to,
                                   const cg_ir_variable_t *variable) {
    for (size_t idx = 0; idx < points_to->base.node_count; idx++) {
        const cg_pt_node_t *node = &points_to->base.nodes[idx];
        if (node->kind == CG_PT_NODE_OBJECT && node->object_kind == CG_PT_OBJECT_STACK &&
            node->variable == variable) {
            return idx;
        }
    }
    return SIZE_MAX;
}

/* Strips casts and unary wrappers (the layers' access-descent wrappers). */
static const cg_ir_expr_t *lt_strip_wrappers(const cg_ir_expr_t *expr) {
    while (expr != NULL && (expr->kind == CG_IR_EXPR_CAST || expr->kind == CG_IR_EXPR_UNARY)) {
        expr = expr->as.cast.operand;
    }
    return expr;
}

/* Descends the pointer-shaped containers of a value expression to the
 * variable it references; NULL when the base is not a plain variable
 * reference (the borrow layer's descent shape). */
static const cg_ir_variable_t *lt_base_variable(const cg_ir_expr_t *expr) {
    while (expr != NULL) {
        switch (expr->kind) {
        case CG_IR_EXPR_VAR_REF:
            return expr->as.var;
        case CG_IR_EXPR_DEREF:
        case CG_IR_EXPR_ADDR_OF:
            expr = expr->as.operand;
            break;
        case CG_IR_EXPR_CAST:
            expr = expr->as.cast.operand;
            break;
        case CG_IR_EXPR_UNARY:
            expr = expr->as.unary.operand;
            break;
        case CG_IR_EXPR_FIELD:
            expr = expr->as.field.base;
            break;
        case CG_IR_EXPR_INDEX:
            expr = expr->as.index.base;
            break;
        default:
            return NULL;
        }
    }
    return NULL;
}

/* Records one dangling fact (the subject's storage ends at the function's
 * exit); false on OOM. */
static bool lt_add_dangling(lt_solver_t *solver, size_t function, size_t block, size_t stmt_index,
                            const cg_ir_variable_t *variable, cg_ir_span_t site) {
    if (solver->dangling_count == solver->dangling_capacity) {
        size_t capacity = solver->dangling_capacity == 0 ? 8 : solver->dangling_capacity * 2;
        cg_lifetime_dangling_t *grown =
            (cg_lifetime_dangling_t *)realloc(solver->dangling, capacity * sizeof(*grown));
        if (grown == NULL) {
            solver->oom = true;
            return false;
        }
        solver->dangling = grown;
        solver->dangling_capacity = capacity;
    }
    cg_lifetime_dangling_t fact;
    memset(&fact, 0, sizeof(fact));
    fact.kind = CG_LIFETIME_DANGLING_LOCAL;
    fact.function = function;
    fact.block = block;
    fact.stmt_index = stmt_index;
    fact.variable = variable;
    fact.site = site;
    solver->dangling[solver->dangling_count++] = fact;
    return true;
}

/* The set-based resolution: the base variable's block-exit points-to set
 * holds a stack object whose subject is local storage of `function`. */
static bool lt_dangling_via_set(lt_solver_t *solver, const cg_ir_function_t *function,
                                const cg_ir_expr_t *value, size_t function_index, size_t block,
                                size_t stmt_index, cg_ir_span_t site) {
    const cg_ir_variable_t *base = lt_base_variable(value);
    if (base == NULL) {
        return true;
    }
    const cg_pt_node_t *node = cg_pt_flow_find_variable_node(solver->own->points_to, base);
    if (node == NULL) {
        return true;
    }
    const cg_pt_set_t *set = cg_pt_flow_points_to_at(solver->own->points_to, node, block);
    if (set == NULL) {
        return true;
    }
    for (size_t idx = 0; idx < set->count; idx++) {
        size_t member = set->items[idx];
        if (member >= solver->own->points_to->base.node_count) {
            continue;
        }
        const cg_pt_node_t *target = &solver->own->points_to->base.nodes[member];
        if (target->kind != CG_PT_NODE_OBJECT || target->object_kind != CG_PT_OBJECT_STACK) {
            continue;
        }
        if (!lt_is_local_storage(function, target->variable)) {
            continue;
        }
        if (!lt_add_dangling(solver, function_index, block, stmt_index, target->variable, site)) {
            return false;
        }
    }
    return true;
}

/* Records the dangling fact(s) of one return statement: the direct
 * address-of resolution first (`return &v;` identifies `v`'s stack object
 * without approximation; `&*p` is `p` itself and falls to the set-based
 * resolution), then the set-based resolution of the returned value. */
static bool lt_record_dangling(lt_solver_t *solver, size_t function_index, size_t block,
                               size_t stmt_index, const cg_ir_stmt_t *stmt) {
    const cg_ir_expr_t *value = lt_strip_wrappers(stmt->as.ret.value);
    if (value == NULL) {
        return true;
    }
    const cg_ir_function_t *function =
        cg_ir_module_function_at(solver->own->module, function_index);
    if (value->kind == CG_IR_EXPR_ADDR_OF) {
        const cg_ir_expr_t *target = lt_strip_wrappers(value->as.operand);
        if (target != NULL && target->kind == CG_IR_EXPR_VAR_REF) {
            if (lt_is_local_storage(function, target->as.var) &&
                lt_find_stack_object(solver->own->points_to, target->as.var) != SIZE_MAX) {
                return lt_add_dangling(solver, function_index, block, stmt_index, target->as.var,
                                       stmt->span);
            }
            return true;
        }
        if (target != NULL && target->kind == CG_IR_EXPR_DEREF) {
            /* `&*p` is `p` itself: the set-based resolution of the deref
             * operand's base. */
            return lt_dangling_via_set(solver, function, target->as.operand, function_index, block,
                                       stmt_index, stmt->span);
        }
        /* Field and index address-of operands resolve to field slots or
         * coarse aliases — no fact at this layer (documented boundary). */
        return true;
    }
    return lt_dangling_via_set(solver, function, value, function_index, block, stmt_index,
                               stmt->span);
}

/* --- Liveness --- */

/* Fills the last-statement matrix from the recorded occurrences. */
static bool lt_build_last_stmt(lt_function_t *func) {
    size_t cells = func->variable_count * func->block_count;
    func->last_stmt = (size_t *)malloc((cells > 0 ? cells : 1) * sizeof(*func->last_stmt));
    if (func->last_stmt == NULL) {
        func->oom = true;
        return false;
    }
    for (size_t idx = 0; idx < cells; idx++) {
        func->last_stmt[idx] = LT_NO_STMT;
    }
    for (size_t occ = 0; occ < func->occurrence_count; occ++) {
        const size_t *entry = &func->occurrences[occ * 3];
        size_t cell = lt_cell(func, entry[0], entry[1]);
        if (cell >= cells) {
            /* Defensive: occurrences reference in-range variables and
             * blocks; a corrupted record must not read past the matrix. */
            func->oom = true;
            return false;
        }
        /* The sentinel marks "no occurrence"; the first recorded occurrence
         * replaces it, later ones only grow it. */
        if (func->last_stmt[cell] == LT_NO_STMT || entry[2] > func->last_stmt[cell]) {
            func->last_stmt[cell] = entry[2];
        }
    }
    return true;
}

/* True when some path starting at `block` contains an occurrence of
 * variable `variable` (the live-in set grows monotonically to the least
 * fixed point; the block order only bounds the iteration count). */
static bool lt_compute_liveness(lt_function_t *func, const cg_cfg_t *cfg) {
    size_t cells = func->variable_count * func->block_count;
    func->live_in = (bool *)calloc((cells > 0 ? cells : 1), sizeof(*func->live_in));
    if (func->live_in == NULL) {
        func->oom = true;
        return false;
    }
    for (size_t occ = 0; occ < func->occurrence_count; occ++) {
        const size_t *entry = &func->occurrences[occ * 3];
        func->live_in[lt_cell(func, entry[0], entry[1])] = true;
    }
    /* Backward propagation: a block's live-in grows with its successors'
     * live-in sets. Iterating every block until no change is the monotone
     * least fixed point (unions only, so the order cannot alter it). */
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t block = 0; block < func->block_count; block++) {
            const cg_cfg_block_t *current = &cfg->blocks[block];
            for (size_t edge = 0; edge < current->edge_count; edge++) {
                size_t target = current->edges[edge].target;
                if (target >= cfg->block_count) {
                    continue;
                }
                for (size_t variable = 0; variable < func->variable_count; variable++) {
                    size_t from_cell = lt_cell(func, variable, target);
                    size_t to_cell = lt_cell(func, variable, block);
                    if (func->live_in[from_cell] && !func->live_in[to_cell]) {
                        func->live_in[to_cell] = true;
                        changed = true;
                    }
                }
            }
        }
    }
    return true;
}

/* --- Per-function driver --- */

/* Marks every block reachable from the entry (deterministic forward
 * closure). */
static void lt_mark_reachable(const cg_cfg_t *cfg, bool *reachable) {
    if (cfg->entry >= cfg->block_count) {
        return;
    }
    reachable[cfg->entry] = true;
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t block = 0; block < cfg->block_count; block++) {
            if (!reachable[block]) {
                continue;
            }
            for (size_t edge = 0; edge < cfg->blocks[block].edge_count; edge++) {
                size_t target = cfg->blocks[block].edges[edge].target;
                if (target < cfg->block_count && !reachable[target]) {
                    reachable[target] = true;
                    changed = true;
                }
            }
        }
    }
}

/* Walks the reachable blocks' statements, recording occurrences and dangling
 * facts; the function's oom flag records a failed walk. */
static void lt_walk_blocks(lt_solver_t *solver, lt_function_t *func, const cg_cfg_t *cfg,
                           const bool *reachable, size_t function) {
    lt_walk_t walk = {func, 0, 0};
    for (size_t block = 0; block < cfg->block_count && !func->oom; block++) {
        if (!reachable[block]) {
            continue;
        }
        walk.block = block;
        const cg_cfg_block_t *blk = &cfg->blocks[block];
        for (size_t stmt = 0; stmt < blk->stmt_count; stmt++) {
            walk.stmt_index = stmt;
            if (!lt_walk_stmt(solver, &walk, blk->stmts[stmt], function, block)) {
                func->oom = true;
                break;
            }
        }
    }
}

static lt_function_t *lt_scan_function(lt_solver_t *solver, size_t function) {
    const cg_cfg_t *cfg = solver->own->cfgs[function];
    if (cfg == NULL) {
        return NULL;
    }
    bool *reachable = (bool *)calloc(cfg->block_count, sizeof(*reachable));
    if (reachable == NULL) {
        solver->oom = true;
        return NULL;
    }
    lt_mark_reachable(cfg, reachable);
    lt_function_t *func = (lt_function_t *)calloc(1, sizeof(*func));
    if (func == NULL) {
        free(reachable);
        solver->oom = true;
        return NULL;
    }
    func->block_count = cfg->block_count;
    lt_walk_blocks(solver, func, cfg, reachable, function);
    free(reachable);
    if (func->oom || !lt_build_last_stmt(func) || !lt_compute_liveness(func, cfg)) {
        lt_function_free(func);
        solver->oom = true;
        return NULL;
    }
    return func;
}

static void lt_function_free(lt_function_t *func) {
    if (func == NULL) {
        return;
    }
    free((void *)func->variables);
    free(func->occurrences);
    free(func->last_stmt);
    free(func->live_in);
    free(func);
}

/* --- Public API: solve --- */

cg_lifetime_solution_t *cg_lifetime_solve(const cg_own_solution_t *ownership) {
    if (ownership == NULL || ownership->points_to == NULL) {
        return NULL;
    }
    lt_solver_t solver;
    memset(&solver, 0, sizeof(solver));
    solver.own = ownership;

    lt_function_t **functions = (lt_function_t **)calloc(
        ownership->cfg_count > 0 ? ownership->cfg_count : 1, sizeof(*functions));
    if (functions == NULL) {
        return NULL;
    }
    bool failed = false;
    for (size_t function = 0; function < ownership->cfg_count && !failed; function++) {
        functions[function] = lt_scan_function(&solver, function);
        failed = solver.oom;
    }
    if (failed) {
        for (size_t function = 0; function < ownership->cfg_count; function++) {
            lt_function_free(functions[function]);
        }
        free((void *)functions);
        free(solver.dangling);
        return NULL;
    }

    cg_lifetime_solution_t *solution = (cg_lifetime_solution_t *)calloc(1, sizeof(*solution));
    if (solution == NULL) {
        for (size_t function = 0; function < ownership->cfg_count; function++) {
            lt_function_free(functions[function]);
        }
        free((void *)functions);
        free(solver.dangling);
        return NULL;
    }
    solution->ownership = ownership;
    solution->functions = functions;
    solution->function_count = ownership->cfg_count;
    solution->dangling = solver.dangling;
    solution->dangling_count = solver.dangling_count;
    return solution;
}

void cg_lifetime_solution_free(cg_lifetime_solution_t *solution) {
    if (solution == NULL) {
        return;
    }
    for (size_t idx = 0; idx < solution->function_count; idx++) {
        lt_function_free(solution->functions[idx]);
        solution->functions[idx] = NULL;
    }
    free((void *)solution->functions);
    solution->functions = NULL;
    solution->function_count = 0;
    free(solution->dangling);
    solution->dangling = NULL;
    solution->dangling_count = 0;
    free(solution);
}

/* --- Public API: queries --- */

/* The function's liveness data, or NULL for invalid input. */
static const lt_function_t *lt_function_at(const cg_lifetime_solution_t *lifetimes,
                                           size_t function) {
    if (lifetimes == NULL || function >= lifetimes->function_count) {
        return NULL;
    }
    return lifetimes->functions[function];
}

/* The variable's row index, or SIZE_MAX when the function never mentions
 * it. */
static size_t lt_variable_row(const lt_function_t *func, const cg_ir_variable_t *variable) {
    for (size_t idx = 0; idx < func->variable_count; idx++) {
        if (func->variables[idx] == variable) {
            return idx;
        }
    }
    return SIZE_MAX;
}

bool cg_lifetime_used_at_or_after(const cg_lifetime_solution_t *lifetimes, size_t function,
                                  const cg_ir_variable_t *variable, size_t block,
                                  size_t stmt_index) {
    const lt_function_t *func = lt_function_at(lifetimes, function);
    if (func == NULL || variable == NULL || block >= func->block_count) {
        return false;
    }
    size_t row = lt_variable_row(func, variable);
    if (row == SIZE_MAX) {
        return false;
    }
    size_t last = func->last_stmt[lt_cell(func, row, block)];
    return last != LT_NO_STMT && last >= stmt_index;
}

bool cg_lifetime_used_after_block(const cg_lifetime_solution_t *lifetimes, size_t function,
                                  const cg_ir_variable_t *variable, size_t block) {
    const lt_function_t *func = lt_function_at(lifetimes, function);
    if (func == NULL || variable == NULL || lifetimes->ownership == NULL) {
        return false;
    }
    const cg_cfg_t *cfg = lifetimes->ownership->cfgs[function];
    if (cfg == NULL || block >= cfg->block_count) {
        return false;
    }
    size_t row = lt_variable_row(func, variable);
    if (row == SIZE_MAX) {
        return false;
    }
    const cg_cfg_block_t *current = &cfg->blocks[block];
    for (size_t edge = 0; edge < current->edge_count; edge++) {
        size_t target = current->edges[edge].target;
        if (target < func->block_count && func->live_in[lt_cell(func, row, target)]) {
            return true;
        }
    }
    return false;
}

size_t cg_lifetime_dangling_count(const cg_lifetime_solution_t *lifetimes) {
    return lifetimes != NULL ? lifetimes->dangling_count : 0;
}

const cg_lifetime_dangling_t *cg_lifetime_dangling_at(const cg_lifetime_solution_t *lifetimes,
                                                      size_t index) {
    if (lifetimes == NULL || lifetimes->dangling == NULL || index >= lifetimes->dangling_count) {
        return NULL;
    }
    return &lifetimes->dangling[index];
}

/* --- Public API: scan --- */

/* True when two findings describe the same fact (the detectors' identity:
 * kind, confidence, category, resource, locations, and expression). */
static bool lt_finding_equal(const cg_diag_finding_t *left, const cg_diag_finding_t *right) {
    if (left->kind != right->kind || left->confidence != right->confidence ||
        left->category != right->category || left->resource != right->resource ||
        left->function != right->function || left->block != right->block ||
        left->location.begin.line != right->location.begin.line ||
        left->location.begin.column != right->location.begin.column) {
        return false;
    }
    if ((left->expression == NULL) != (right->expression == NULL)) {
        return false;
    }
    return left->expression == NULL || strcmp(left->expression, right->expression) == 0;
}

/* The findings collector: the report record has no capacity of its own, so
 * the scan collects in a growable buffer and transfers (the detectors'
 * pattern). */
typedef struct lt_scan {
    cg_diag_finding_t *findings;
    size_t finding_count;
    size_t finding_capacity;
} lt_scan_t;

static bool lt_scan_add(lt_scan_t *scan, const cg_diag_finding_t *finding) {
    for (size_t idx = 0; idx < scan->finding_count; idx++) {
        if (lt_finding_equal(&scan->findings[idx], finding)) {
            return true;
        }
    }
    if (scan->finding_count == scan->finding_capacity) {
        size_t capacity = scan->finding_capacity == 0 ? 8 : scan->finding_capacity * 2;
        cg_diag_finding_t *grown =
            (cg_diag_finding_t *)realloc(scan->findings, capacity * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        scan->findings = grown;
        scan->finding_capacity = capacity;
    }
    scan->findings[scan->finding_count++] = *finding;
    return true;
}

cg_diag_report_t *cg_lifetime_scan(const cg_lifetime_solution_t *lifetimes) {
    if (lifetimes == NULL) {
        return NULL;
    }
    lt_scan_t scan;
    memset(&scan, 0, sizeof(scan));
    bool solved = true;
    for (size_t idx = 0; idx < lifetimes->dangling_count && solved; idx++) {
        const cg_lifetime_dangling_t *fact = &lifetimes->dangling[idx];
        cg_diag_finding_t finding;
        memset(&finding, 0, sizeof(finding));
        finding.kind = CG_DIAG_DANGLING_REFERENCE;
        finding.severity = CG_DIAG_SEVERITY_ERROR;
        finding.confidence = CG_DIAG_PROVEN;
        finding.category = CG_DIAG_CATEGORY_NATIVE;
        finding.resource = CG_DIAG_NO_RESOURCE;
        finding.function = fact->function;
        finding.block = fact->block;
        finding.location = fact->site;
        finding.has_related = true;
        finding.related = fact->variable != NULL ? fact->variable->span : fact->site;
        finding.expression = fact->variable != NULL ? fact->variable->name : NULL;
        solved = lt_scan_add(&scan, &finding);
    }
    if (!solved) {
        free(scan.findings);
        return NULL;
    }
    cg_diag_report_t *report = (cg_diag_report_t *)calloc(1, sizeof(*report));
    if (report == NULL) {
        free(scan.findings);
        return NULL;
    }
    report->ownership = lifetimes->ownership;
    report->findings = scan.findings;
    report->finding_count = scan.finding_count;
    return report;
}