#include "cguard/ir.h"

#include <stdlib.h>

#include "ir_internal.h"

static void cg_ir_case_array_free(cg_ir_case_t *cases, size_t case_count) {
    if (cases == NULL) {
        return;
    }
    for (size_t idx = 0; idx < case_count; idx++) {
        free((void *)cases[idx].values);
        cases[idx].values = NULL;
    }
    free((void *)cases);
}

void cg_ir_stmt_item_free(void *item) {
    cg_ir_stmt_t *stmt = (cg_ir_stmt_t *)item;
    if (stmt->kind == CG_IR_STMT_BLOCK) {
        free((void *)stmt->as.block.stmts);
        stmt->as.block.stmts = NULL;
    } else if (stmt->kind == CG_IR_STMT_SWITCH) {
        cg_ir_case_array_free(stmt->as.switch_stmt.cases, stmt->as.switch_stmt.case_count);
        stmt->as.switch_stmt.cases = NULL;
    }
}

static cg_ir_case_t *cg_ir_case_array_copy(const cg_ir_case_t *cases, size_t case_count) {
    cg_ir_case_t *cases_copy = (cg_ir_case_t *)calloc(case_count, sizeof(*cases_copy));
    if (cases_copy == NULL) {
        return NULL;
    }
    for (size_t idx = 0; idx < case_count; idx++) {
        cases_copy[idx] = cases[idx];
        cases_copy[idx].values = NULL;
        if (cases[idx].stmt == NULL) {
            cg_ir_case_array_free(cases_copy, case_count);
            return NULL;
        }
        if (cases[idx].value_count == 0) {
            continue;
        }
        if (cases[idx].values == NULL) {
            cg_ir_case_array_free(cases_copy, case_count);
            return NULL;
        }
        cg_ir_expr_t **values_copy =
            (cg_ir_expr_t **)malloc(cases[idx].value_count * sizeof(*values_copy));
        if (values_copy == NULL) {
            cg_ir_case_array_free(cases_copy, case_count);
            return NULL;
        }
        for (size_t val_idx = 0; val_idx < cases[idx].value_count; val_idx++) {
            if (cases[idx].values[val_idx] == NULL) {
                free((void *)values_copy);
                cg_ir_case_array_free(cases_copy, case_count);
                return NULL;
            }
            values_copy[val_idx] = cases[idx].values[val_idx];
        }
        cases_copy[idx].values = values_copy;
    }
    return cases_copy;
}

static cg_ir_stmt_t *cg_ir_stmt_new(cg_ir_module_t *module, cg_ir_stmt_kind_t kind,
                                    cg_ir_span_t span) {
    if (module == NULL) {
        return NULL;
    }
    cg_ir_stmt_t *stmt = (cg_ir_stmt_t *)calloc(1, sizeof(*stmt));
    if (stmt == NULL) {
        return NULL;
    }
    stmt->kind = kind;
    stmt->span = cg_ir_span_copy(module, span);
    if (!cg_ir_pool_push(&module->stmts, stmt)) {
        free(stmt);
        return NULL;
    }
    return stmt;
}

cg_ir_stmt_t *cg_ir_stmt_empty(cg_ir_module_t *module, cg_ir_span_t span) {
    return cg_ir_stmt_new(module, CG_IR_STMT_EMPTY, span);
}

cg_ir_stmt_t *cg_ir_stmt_block(cg_ir_module_t *module, cg_ir_stmt_t *const *stmts, size_t count,
                               cg_ir_span_t span) {
    if (count > 0 && stmts == NULL) {
        return NULL;
    }

    cg_ir_stmt_t **stmts_copy = NULL;
    if (count > 0) {
        stmts_copy = (cg_ir_stmt_t **)malloc(count * sizeof(*stmts_copy));
        if (stmts_copy == NULL) {
            return NULL;
        }
        for (size_t idx = 0; idx < count; idx++) {
            if (stmts[idx] == NULL) {
                free((void *)stmts_copy);
                return NULL;
            }
            stmts_copy[idx] = stmts[idx];
        }
    }

    cg_ir_stmt_t *stmt = cg_ir_stmt_new(module, CG_IR_STMT_BLOCK, span);
    if (stmt == NULL) {
        free((void *)stmts_copy);
        return NULL;
    }
    stmt->as.block.stmts = stmts_copy;
    stmt->as.block.count = count;
    return stmt;
}

cg_ir_stmt_t *cg_ir_stmt_decl(cg_ir_module_t *module, const cg_ir_variable_t *variable,
                              cg_ir_span_t span) {
    if (variable == NULL) {
        return NULL;
    }
    cg_ir_stmt_t *stmt = cg_ir_stmt_new(module, CG_IR_STMT_DECL, span);
    if (stmt == NULL) {
        return NULL;
    }
    stmt->as.decl.variable = variable;
    return stmt;
}

cg_ir_stmt_t *cg_ir_stmt_assign(cg_ir_module_t *module, cg_ir_expr_t *target, cg_ir_expr_t *value,
                                cg_ir_span_t span) {
    if (target == NULL || value == NULL) {
        return NULL;
    }
    cg_ir_stmt_t *stmt = cg_ir_stmt_new(module, CG_IR_STMT_ASSIGN, span);
    if (stmt == NULL) {
        return NULL;
    }
    stmt->as.assign.target = target;
    stmt->as.assign.value = value;
    return stmt;
}

cg_ir_stmt_t *cg_ir_stmt_expr(cg_ir_module_t *module, cg_ir_expr_t *expr, cg_ir_span_t span) {
    if (expr == NULL) {
        return NULL;
    }
    cg_ir_stmt_t *stmt = cg_ir_stmt_new(module, CG_IR_STMT_EXPR, span);
    if (stmt == NULL) {
        return NULL;
    }
    stmt->as.expr_stmt.expr = expr;
    return stmt;
}

cg_ir_stmt_t *cg_ir_stmt_return(cg_ir_module_t *module, cg_ir_expr_t *value, cg_ir_span_t span) {
    cg_ir_stmt_t *stmt = cg_ir_stmt_new(module, CG_IR_STMT_RETURN, span);
    if (stmt == NULL) {
        return NULL;
    }
    stmt->as.ret.value = value;
    return stmt;
}

cg_ir_stmt_t *cg_ir_stmt_if(cg_ir_module_t *module, cg_ir_expr_t *cond, cg_ir_stmt_t *then_branch,
                            cg_ir_stmt_t *else_branch, cg_ir_span_t span) {
    if (cond == NULL || then_branch == NULL) {
        return NULL;
    }
    cg_ir_stmt_t *stmt = cg_ir_stmt_new(module, CG_IR_STMT_IF, span);
    if (stmt == NULL) {
        return NULL;
    }
    stmt->as.if_stmt.cond = cond;
    stmt->as.if_stmt.then_branch = then_branch;
    stmt->as.if_stmt.else_branch = else_branch;
    return stmt;
}

cg_ir_stmt_t *cg_ir_stmt_while(cg_ir_module_t *module, cg_ir_expr_t *cond, cg_ir_stmt_t *body,
                               cg_ir_span_t span) {
    if (cond == NULL || body == NULL) {
        return NULL;
    }
    cg_ir_stmt_t *stmt = cg_ir_stmt_new(module, CG_IR_STMT_WHILE, span);
    if (stmt == NULL) {
        return NULL;
    }
    stmt->as.while_stmt.cond = cond;
    stmt->as.while_stmt.body = body;
    return stmt;
}

cg_ir_stmt_t *cg_ir_stmt_for(cg_ir_module_t *module, cg_ir_stmt_t *init, cg_ir_expr_t *cond,
                             cg_ir_stmt_t *step, cg_ir_stmt_t *body, cg_ir_span_t span) {
    if (body == NULL) {
        return NULL;
    }
    cg_ir_stmt_t *stmt = cg_ir_stmt_new(module, CG_IR_STMT_FOR, span);
    if (stmt == NULL) {
        return NULL;
    }
    stmt->as.for_stmt.init = init;
    stmt->as.for_stmt.cond = cond;
    stmt->as.for_stmt.step = step;
    stmt->as.for_stmt.body = body;
    return stmt;
}

cg_ir_stmt_t *cg_ir_stmt_break(cg_ir_module_t *module, cg_ir_span_t span) {
    return cg_ir_stmt_new(module, CG_IR_STMT_BREAK, span);
}

cg_ir_stmt_t *cg_ir_stmt_continue(cg_ir_module_t *module, cg_ir_span_t span) {
    return cg_ir_stmt_new(module, CG_IR_STMT_CONTINUE, span);
}

cg_ir_stmt_t *cg_ir_stmt_switch(cg_ir_module_t *module, cg_ir_expr_t *cond,
                                const cg_ir_case_t *cases, size_t case_count, cg_ir_span_t span) {
    if (cond == NULL) {
        return NULL;
    }
    if (case_count > 0 && cases == NULL) {
        return NULL;
    }

    cg_ir_case_t *cases_copy = NULL;
    if (case_count > 0) {
        cases_copy = cg_ir_case_array_copy(cases, case_count);
        if (cases_copy == NULL) {
            return NULL;
        }
    }

    cg_ir_stmt_t *stmt = cg_ir_stmt_new(module, CG_IR_STMT_SWITCH, span);
    if (stmt == NULL) {
        cg_ir_case_array_free(cases_copy, case_count);
        return NULL;
    }
    stmt->as.switch_stmt.cond = cond;
    stmt->as.switch_stmt.cases = cases_copy;
    stmt->as.switch_stmt.case_count = case_count;
    return stmt;
}

cg_ir_stmt_t *cg_ir_stmt_goto(cg_ir_module_t *module, const char *label, cg_ir_span_t span) {
    if (label == NULL) {
        return NULL;
    }
    const char *interned = cg_ir_intern(module, label);
    if (interned == NULL) {
        return NULL;
    }
    cg_ir_stmt_t *stmt = cg_ir_stmt_new(module, CG_IR_STMT_GOTO, span);
    if (stmt == NULL) {
        return NULL;
    }
    stmt->as.goto_stmt.label = interned;
    return stmt;
}

cg_ir_stmt_t *cg_ir_stmt_label(cg_ir_module_t *module, const char *label, cg_ir_span_t span) {
    if (label == NULL) {
        return NULL;
    }
    const char *interned = cg_ir_intern(module, label);
    if (interned == NULL) {
        return NULL;
    }
    cg_ir_stmt_t *stmt = cg_ir_stmt_new(module, CG_IR_STMT_LABEL, span);
    if (stmt == NULL) {
        return NULL;
    }
    stmt->as.label_stmt.label = interned;
    return stmt;
}

cg_ir_stmt_t *cg_ir_stmt_unknown(cg_ir_module_t *module, cg_ir_span_t span) {
    return cg_ir_stmt_new(module, CG_IR_STMT_UNKNOWN, span);
}