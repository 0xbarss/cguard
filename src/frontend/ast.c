#include "cguard/frontend_ast.h"

#include <stdlib.h>

#include "frontend_internal.h"

static void cg_frontend_ast_span_free(cg_ast_span_t *span) {
    free(span->begin.file);
    span->begin.file = NULL;
    free(span->end.file);
    span->end.file = NULL;
}

void cg_frontend_ast_type_free(cg_ast_type_t *type) {
    if (type == NULL) {
        return;
    }
    for (size_t idx = 0; idx < type->param_count; idx++) {
        cg_frontend_ast_type_free(type->params[idx]);
    }
    free((void *)type->params);
    for (size_t idx = 0; idx < type->field_count; idx++) {
        free(type->fields[idx].name);
        cg_frontend_ast_type_free(type->fields[idx].type);
    }
    free((void *)type->fields);
    cg_frontend_ast_type_free(type->child);
    free(type);
}

static void cg_frontend_ast_case_free(cg_ast_case_t *cases, size_t case_count) {
    if (cases == NULL) {
        return;
    }
    for (size_t idx = 0; idx < case_count; idx++) {
        for (size_t val_idx = 0; val_idx < cases[idx].value_count; val_idx++) {
            cg_frontend_ast_expr_free(cases[idx].values[val_idx]);
        }
        free((void *)cases[idx].values);
        for (size_t stmt_idx = 0; stmt_idx < cases[idx].stmt_count; stmt_idx++) {
            cg_frontend_ast_stmt_free(cases[idx].stmts[stmt_idx]);
        }
        free((void *)cases[idx].stmts);
    }
    free((void *)cases);
}

void cg_frontend_ast_expr_free(cg_ast_expr_t *expr) {
    if (expr == NULL) {
        return;
    }
    switch (expr->kind) {
    case CG_AST_EXPR_CONST_INT:
    case CG_AST_EXPR_CONST_FLOAT:
        cg_frontend_ast_type_free(expr->type);
        break;
    case CG_AST_EXPR_CONST_STRING:
        cg_frontend_ast_type_free(expr->type);
        free(expr->as.const_string);
        break;
    case CG_AST_EXPR_VAR_REF:
        free(expr->as.var_ref.name);
        break;
    case CG_AST_EXPR_ADDR_OF:
    case CG_AST_EXPR_DEREF:
        cg_frontend_ast_expr_free(expr->as.operand);
        break;
    case CG_AST_EXPR_FIELD:
        cg_frontend_ast_expr_free(expr->as.field.base);
        free(expr->as.field.field_name);
        break;
    case CG_AST_EXPR_INDEX:
        cg_frontend_ast_expr_free(expr->as.index.base);
        cg_frontend_ast_expr_free(expr->as.index.index);
        break;
    case CG_AST_EXPR_CAST:
        cg_frontend_ast_type_free(expr->as.cast.target);
        cg_frontend_ast_expr_free(expr->as.cast.operand);
        break;
    case CG_AST_EXPR_BINARY:
        cg_frontend_ast_expr_free(expr->as.binary.lhs);
        cg_frontend_ast_expr_free(expr->as.binary.rhs);
        break;
    case CG_AST_EXPR_UNARY:
        cg_frontend_ast_expr_free(expr->as.unary.operand);
        break;
    case CG_AST_EXPR_CALL:
        cg_frontend_ast_expr_free(expr->as.call.callee);
        for (size_t idx = 0; idx < expr->as.call.arg_count; idx++) {
            cg_frontend_ast_expr_free(expr->as.call.args[idx]);
        }
        free((void *)expr->as.call.args);
        break;
    case CG_AST_EXPR_UNKNOWN:
    default:
        break;
    }
    cg_frontend_ast_span_free(&expr->span);
    free(expr);
}

void cg_frontend_ast_stmt_free(cg_ast_stmt_t *stmt) {
    if (stmt == NULL) {
        return;
    }
    switch (stmt->kind) {
    case CG_AST_STMT_BLOCK:
        for (size_t idx = 0; idx < stmt->as.block.count; idx++) {
            cg_frontend_ast_stmt_free(stmt->as.block.stmts[idx]);
        }
        free((void *)stmt->as.block.stmts);
        break;
    case CG_AST_STMT_DECL:
        cg_frontend_ast_variable_free(stmt->as.variable);
        break;
    case CG_AST_STMT_ASSIGN:
        cg_frontend_ast_expr_free(stmt->as.assign.target);
        cg_frontend_ast_expr_free(stmt->as.assign.value);
        break;
    case CG_AST_STMT_EXPR:
        cg_frontend_ast_expr_free(stmt->as.expr);
        break;
    case CG_AST_STMT_RETURN:
        cg_frontend_ast_expr_free(stmt->as.ret.value);
        break;
    case CG_AST_STMT_IF:
        cg_frontend_ast_expr_free(stmt->as.if_stmt.cond);
        cg_frontend_ast_stmt_free(stmt->as.if_stmt.then_branch);
        cg_frontend_ast_stmt_free(stmt->as.if_stmt.else_branch);
        break;
    case CG_AST_STMT_WHILE:
        cg_frontend_ast_expr_free(stmt->as.while_stmt.cond);
        cg_frontend_ast_stmt_free(stmt->as.while_stmt.body);
        break;
    case CG_AST_STMT_FOR:
        cg_frontend_ast_stmt_free(stmt->as.for_stmt.init);
        cg_frontend_ast_expr_free(stmt->as.for_stmt.cond);
        cg_frontend_ast_stmt_free(stmt->as.for_stmt.step);
        cg_frontend_ast_stmt_free(stmt->as.for_stmt.body);
        break;
    case CG_AST_STMT_SWITCH:
        cg_frontend_ast_expr_free(stmt->as.switch_stmt.cond);
        cg_frontend_ast_case_free(stmt->as.switch_stmt.cases, stmt->as.switch_stmt.case_count);
        break;
    case CG_AST_STMT_GOTO:
    case CG_AST_STMT_LABEL:
        free(stmt->as.label.label);
        cg_frontend_ast_stmt_free(stmt->as.label.body);
        break;
    case CG_AST_STMT_EMPTY:
    case CG_AST_STMT_BREAK:
    case CG_AST_STMT_CONTINUE:
    case CG_AST_STMT_UNKNOWN:
    default:
        break;
    }
    cg_frontend_ast_span_free(&stmt->span);
    free(stmt);
}

void cg_frontend_ast_variable_free(cg_ast_variable_t *variable) {
    if (variable == NULL) {
        return;
    }
    free(variable->name);
    cg_frontend_ast_type_free(variable->type);
    cg_frontend_ast_expr_free(variable->initializer);
    cg_frontend_ast_span_free(&variable->span);
    free(variable);
}

void cg_frontend_ast_function_free(cg_ast_function_t *function) {
    if (function == NULL) {
        return;
    }
    free(function->name);
    cg_frontend_ast_type_free(function->type);
    for (size_t idx = 0; idx < function->param_count; idx++) {
        cg_frontend_ast_variable_free(function->params[idx]);
    }
    free((void *)function->params);
    cg_frontend_ast_stmt_free(function->body);
    cg_frontend_ast_span_free(&function->span);
    free(function);
}

void cg_frontend_function_array_free(cg_ast_function_t **functions, size_t function_count) {
    if (functions == NULL) {
        return;
    }
    for (size_t idx = 0; idx < function_count; idx++) {
        cg_frontend_ast_function_free(functions[idx]);
    }
    free((void *)functions);
}
