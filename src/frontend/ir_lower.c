#include "cguard/frontend.h"
#include "cguard/frontend_ast.h"
#include "cguard/ir.h"

#include <stdlib.h>
#include <string.h>

#include "frontend_internal.h"

/*
 * Lowering from the frontend-owned AST (cguard/frontend_ast.h) into the
 * module-owned core IR (cguard/ir.h).
 *
 * Unsupported or unrepresentable constructs never abort the lowering: they
 * become explicit CG_IR_EXPR_UNKNOWN / CG_IR_STMT_UNKNOWN nodes carrying the
 * original source span. A NULL return from an internal builder means an
 * allocation failure, which marks the context failed and aborts.
 */

typedef struct cg_scope_entry {
    const char *name;
    cg_ir_variable_t *variable;
} cg_scope_entry_t;

typedef struct cg_type_memo {
    const cg_ast_type_t *ast_type;
    const cg_ir_type_t *ir_type;
} cg_type_memo_t;

typedef struct cg_lower_ctx {
    cg_ir_module_t *module;
    bool failed;
    cg_scope_entry_t *scope;
    size_t scope_count;
    size_t scope_capacity;
    cg_type_memo_t *memo;
    size_t memo_count;
    size_t memo_capacity;
    cg_ir_function_t *current_function;
} cg_lower_ctx_t;

static const cg_ir_binop_t cg_ast_binop_map[18] = {
    [CG_AST_BINOP_ADD] = CG_IR_BINOP_ADD,
    [CG_AST_BINOP_SUB] = CG_IR_BINOP_SUB,
    [CG_AST_BINOP_MUL] = CG_IR_BINOP_MUL,
    [CG_AST_BINOP_DIV] = CG_IR_BINOP_DIV,
    [CG_AST_BINOP_MOD] = CG_IR_BINOP_MOD,
    [CG_AST_BINOP_BIT_AND] = CG_IR_BINOP_BIT_AND,
    [CG_AST_BINOP_BIT_OR] = CG_IR_BINOP_BIT_OR,
    [CG_AST_BINOP_BIT_XOR] = CG_IR_BINOP_BIT_XOR,
    [CG_AST_BINOP_SHL] = CG_IR_BINOP_SHL,
    [CG_AST_BINOP_SHR] = CG_IR_BINOP_SHR,
    [CG_AST_BINOP_EQ] = CG_IR_BINOP_EQ,
    [CG_AST_BINOP_NE] = CG_IR_BINOP_NE,
    [CG_AST_BINOP_LT] = CG_IR_BINOP_LT,
    [CG_AST_BINOP_LE] = CG_IR_BINOP_LE,
    [CG_AST_BINOP_GT] = CG_IR_BINOP_GT,
    [CG_AST_BINOP_GE] = CG_IR_BINOP_GE,
    [CG_AST_BINOP_LOGICAL_AND] = CG_IR_BINOP_LOGICAL_AND,
    [CG_AST_BINOP_LOGICAL_OR] = CG_IR_BINOP_LOGICAL_OR,
};

static const cg_ir_unop_t cg_ast_unop_map[4] = {
    [CG_AST_UNOP_PLUS] = CG_IR_UNOP_PLUS,
    [CG_AST_UNOP_MINUS] = CG_IR_UNOP_MINUS,
    [CG_AST_UNOP_BIT_NOT] = CG_IR_UNOP_BIT_NOT,
    [CG_AST_UNOP_LOGICAL_NOT] = CG_IR_UNOP_LOGICAL_NOT,
};

static cg_ir_span_t cg_lower_span(const cg_ast_span_t *ast_span, cg_lower_ctx_t *ctx) {
    cg_ir_span_t span;
    memset(&span, 0, sizeof(span));
    if (ast_span->begin.file != NULL) {
        span.begin.file = cg_ir_module_intern_str(ctx->module, ast_span->begin.file);
        if (span.begin.file == NULL) {
            ctx->failed = true;
        }
    }
    span.begin.line = ast_span->begin.line;
    span.begin.column = ast_span->begin.column;
    if (ast_span->end.file != NULL) {
        span.end.file = cg_ir_module_intern_str(ctx->module, ast_span->end.file);
        if (span.end.file == NULL) {
            ctx->failed = true;
        }
    } else {
        span.end.file = span.begin.file;
    }
    span.end.line = ast_span->end.line;
    span.end.column = ast_span->end.column;
    return span;
}

/*
 * The frontend AST creates one type node per syntactic occurrence, so two
 * occurrences of the same struct are distinct nodes. Structural comparison
 * lets the lowering memo share one IR type per distinct type shape.
 */
static bool cg_ast_type_equal(const cg_ast_type_t *left, const cg_ast_type_t *right) {
    if (left == right) {
        return true;
    }
    if (left == NULL || right == NULL) {
        return false;
    }
    if (left->kind != right->kind || left->width_bits != right->width_bits ||
        left->is_signed != right->is_signed || left->array_length != right->array_length ||
        left->param_count != right->param_count || left->field_count != right->field_count) {
        return false;
    }
    if (!cg_ast_type_equal(left->child, right->child)) {
        return false;
    }
    for (size_t idx = 0; idx < left->param_count; idx++) {
        if (!cg_ast_type_equal(left->params[idx], right->params[idx])) {
            return false;
        }
    }
    for (size_t idx = 0; idx < left->field_count; idx++) {
        const char *left_name = left->fields[idx].name;
        const char *right_name = right->fields[idx].name;
        bool names_equal =
            (left_name == NULL && right_name == NULL) ||
            (left_name != NULL && right_name != NULL && strcmp(left_name, right_name) == 0);
        if (!names_equal || left->fields[idx].offset_bytes != right->fields[idx].offset_bytes ||
            !cg_ast_type_equal(left->fields[idx].type, right->fields[idx].type)) {
            return false;
        }
    }
    return true;
}

static const cg_ir_type_t *cg_lower_type(const cg_ast_type_t *ast_type, cg_lower_ctx_t *ctx);

static const cg_ir_type_t *cg_lower_composite_type(const cg_ast_type_t *ast_type,
                                                   cg_lower_ctx_t *ctx) {
    cg_ir_field_t *fields = NULL;
    if (ast_type->field_count > 0) {
        fields = (cg_ir_field_t *)calloc(ast_type->field_count, sizeof(*fields));
        if (fields == NULL) {
            ctx->failed = true;
            return NULL;
        }
        for (size_t idx = 0; idx < ast_type->field_count; idx++) {
            const cg_ir_type_t *field_type = cg_lower_type(ast_type->fields[idx].type, ctx);
            if (field_type == NULL) {
                ctx->failed = true;
                free((void *)fields);
                return NULL;
            }
            fields[idx].name = ast_type->fields[idx].name;
            fields[idx].type = field_type;
            fields[idx].offset_bytes = ast_type->fields[idx].offset_bytes;
        }
    }
    cg_ir_type_kind_t kind =
        ast_type->kind == CG_AST_TYPE_STRUCT ? CG_IR_TYPE_STRUCT : CG_IR_TYPE_UNION;
    const cg_ir_type_t *ir_type =
        cg_ir_type_composite(ctx->module, kind, fields, ast_type->field_count);
    free((void *)fields);
    return ir_type;
}

static const cg_ir_type_t *cg_lower_function_type(const cg_ast_type_t *ast_type,
                                                  cg_lower_ctx_t *ctx) {
    const cg_ir_type_t *return_type = cg_lower_type(ast_type->child, ctx);
    if (return_type == NULL) {
        ctx->failed = true;
        return NULL;
    }
    const cg_ir_type_t **param_types = NULL;
    if (ast_type->param_count > 0) {
        param_types = (const cg_ir_type_t **)calloc(ast_type->param_count, sizeof(*param_types));
        if (param_types == NULL) {
            ctx->failed = true;
            return NULL;
        }
        for (size_t idx = 0; idx < ast_type->param_count; idx++) {
            param_types[idx] = cg_lower_type(ast_type->params[idx], ctx);
            if (param_types[idx] == NULL) {
                ctx->failed = true;
                free((void *)param_types);
                return NULL;
            }
        }
    }
    const cg_ir_type_t *ir_type =
        cg_ir_type_function(ctx->module, return_type, param_types, ast_type->param_count);
    free((void *)param_types);
    return ir_type;
}

static const cg_ir_type_t *cg_lower_type(const cg_ast_type_t *ast_type, cg_lower_ctx_t *ctx) {
    if (ast_type == NULL) {
        return cg_ir_type_unknown(ctx->module);
    }
    for (size_t idx = 0; idx < ctx->memo_count; idx++) {
        if (cg_ast_type_equal(ctx->memo[idx].ast_type, ast_type)) {
            return ctx->memo[idx].ir_type;
        }
    }

    const cg_ir_type_t *ir_type = NULL;
    switch (ast_type->kind) {
    case CG_AST_TYPE_VOID:
        ir_type = cg_ir_type_void(ctx->module);
        break;
    case CG_AST_TYPE_BOOL:
        ir_type = cg_ir_type_bool(ctx->module);
        break;
    case CG_AST_TYPE_INTEGER:
        ir_type = cg_ir_type_integer(ctx->module, ast_type->width_bits, ast_type->is_signed);
        if (ir_type == NULL) {
            ir_type = cg_ir_type_unknown(ctx->module);
        }
        break;
    case CG_AST_TYPE_FLOAT:
        ir_type = cg_ir_type_float(ctx->module, ast_type->width_bits);
        if (ir_type == NULL) {
            ir_type = cg_ir_type_unknown(ctx->module);
        }
        break;
    case CG_AST_TYPE_POINTER: {
        const cg_ir_type_t *pointee = cg_lower_type(ast_type->child, ctx);
        ir_type = pointee != NULL ? cg_ir_type_pointer(ctx->module, pointee) : NULL;
        break;
    }
    case CG_AST_TYPE_ARRAY: {
        const cg_ir_type_t *element = cg_lower_type(ast_type->child, ctx);
        size_t length = ast_type->array_length == CG_AST_ARRAY_LEN_UNKNOWN ? CG_IR_ARRAY_LEN_UNKNOWN
                                                                           : ast_type->array_length;
        ir_type = element != NULL ? cg_ir_type_array(ctx->module, element, length) : NULL;
        break;
    }
    case CG_AST_TYPE_STRUCT:
    case CG_AST_TYPE_UNION:
        ir_type = cg_lower_composite_type(ast_type, ctx);
        break;
    case CG_AST_TYPE_FUNCTION:
        ir_type = cg_lower_function_type(ast_type, ctx);
        break;
    case CG_AST_TYPE_UNKNOWN:
    default:
        ir_type = cg_ir_type_unknown(ctx->module);
        break;
    }

    if (ir_type == NULL) {
        ctx->failed = true;
        return NULL;
    }
    if (ctx->memo_count == ctx->memo_capacity) {
        size_t new_capacity = ctx->memo_capacity == 0 ? 16 : ctx->memo_capacity * 2;
        cg_type_memo_t *grown =
            (cg_type_memo_t *)realloc((void *)ctx->memo, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            ctx->failed = true;
            return ir_type;
        }
        ctx->memo = grown;
        ctx->memo_capacity = new_capacity;
    }
    ctx->memo[ctx->memo_count].ast_type = ast_type;
    ctx->memo[ctx->memo_count].ir_type = ir_type;
    ctx->memo_count++;
    return ir_type;
}

static cg_ir_variable_t *cg_scope_lookup(cg_lower_ctx_t *ctx, const char *name) {
    for (size_t idx = ctx->scope_count; idx > 0; idx--) {
        if (strcmp(ctx->scope[idx - 1].name, name) == 0) {
            return ctx->scope[idx - 1].variable;
        }
    }
    return NULL;
}

static bool cg_scope_push(cg_lower_ctx_t *ctx, const char *name, cg_ir_variable_t *variable) {
    if (ctx->scope_count == ctx->scope_capacity) {
        size_t new_capacity = ctx->scope_capacity == 0 ? 16 : ctx->scope_capacity * 2;
        cg_scope_entry_t *grown =
            (cg_scope_entry_t *)realloc((void *)ctx->scope, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        ctx->scope = grown;
        ctx->scope_capacity = new_capacity;
    }
    ctx->scope[ctx->scope_count].name = name;
    ctx->scope[ctx->scope_count].variable = variable;
    ctx->scope_count++;
    return true;
}

static cg_ir_function_t *cg_find_module_function(cg_lower_ctx_t *ctx, const char *name) {
    for (size_t idx = 0; idx < cg_ir_module_function_count(ctx->module); idx++) {
        cg_ir_function_t *function = cg_ir_module_function_at(ctx->module, idx);
        if (function != NULL && function->name != NULL && strcmp(function->name, name) == 0) {
            return function;
        }
    }
    return NULL;
}

static cg_ir_expr_t *cg_lower_expr(const cg_ast_expr_t *ast_expr, cg_lower_ctx_t *ctx);

/* The module global with `name`, or NULL when the module declares none. */
static const cg_ir_variable_t *cg_lower_find_global(cg_lower_ctx_t *ctx, const char *name) {
    for (size_t idx = 0; idx < cg_ir_module_global_count(ctx->module); idx++) {
        const cg_ir_variable_t *global = cg_ir_module_global_at(ctx->module, idx);
        if (global != NULL && global->name != NULL && strcmp(global->name, name) == 0) {
            return global;
        }
    }
    return NULL;
}

static cg_ir_expr_t *cg_lower_var_ref(const cg_ast_expr_t *ast_expr, cg_ir_span_t span,
                                      cg_lower_ctx_t *ctx) {
    const char *name = ast_expr->as.var_ref.name;
    if (!ast_expr->as.var_ref.is_function) {
        cg_ir_variable_t *variable = cg_scope_lookup(ctx, name);
        if (variable != NULL) {
            return cg_ir_expr_var_ref(ctx->module, variable, span);
        }
        /* A name outside the lexical scope resolves to the module's global of
         * that name (locals shadow globals); only names the module never
         * declares stay unknown. */
        const cg_ir_variable_t *global = cg_lower_find_global(ctx, name);
        if (global != NULL) {
            return cg_ir_expr_var_ref(ctx->module, global, span);
        }
        return cg_ir_expr_unknown(ctx->module, span);
    }
    cg_ir_function_t *function = cg_find_module_function(ctx, name);
    const cg_ir_type_t *type = function != NULL ? function->type : NULL;
    return cg_ir_expr_func_ref(ctx->module, name, type, span);
}

static bool cg_resolve_field_index(const cg_ir_type_t *base_type, const char *field_name,
                                   size_t *out_index) {
    if (base_type == NULL || field_name == NULL) {
        return false;
    }
    if (base_type->kind != CG_IR_TYPE_STRUCT && base_type->kind != CG_IR_TYPE_UNION) {
        return false;
    }
    for (size_t idx = 0; idx < base_type->field_count; idx++) {
        const char *candidate = base_type->fields[idx].name;
        if (candidate != NULL && strcmp(candidate, field_name) == 0) {
            *out_index = idx;
            return true;
        }
    }
    return false;
}

static cg_ir_expr_t *cg_lower_field_expr(const cg_ast_expr_t *ast_expr, cg_ir_span_t span,
                                         cg_lower_ctx_t *ctx) {
    cg_ir_expr_t *base = cg_lower_expr(ast_expr->as.field.base, ctx);
    if (base == NULL) {
        ctx->failed = true;
        return NULL;
    }
    /*
     * `ptr->field` accesses a field through a pointer; the IR field node
     * operates on the dereferenced value.
     */
    cg_ir_expr_t *field_base = base;
    if (base->type != NULL && base->type->kind == CG_IR_TYPE_POINTER) {
        field_base = cg_ir_expr_deref(ctx->module, base, span);
        if (field_base == NULL) {
            ctx->failed = true;
            return NULL;
        }
    }
    size_t field_index = 0;
    if (cg_resolve_field_index(field_base->type, ast_expr->as.field.field_name, &field_index)) {
        return cg_ir_expr_field(ctx->module, field_base, field_index, span);
    }
    /* Unresolvable field names stay explicitly unknown. */
    return cg_ir_expr_unknown(ctx->module, span);
}

static cg_ir_expr_t *cg_lower_call(const cg_ast_expr_t *ast_expr, cg_ir_span_t span,
                                   cg_lower_ctx_t *ctx) {
    const cg_ast_expr_t *ast_callee = ast_expr->as.call.callee;
    cg_ir_expr_t *callee = NULL;
    if (ast_callee != NULL && ast_callee->kind == CG_AST_EXPR_VAR_REF) {
        callee = cg_lower_var_ref(ast_callee, span, ctx);
    } else if (ast_callee != NULL) {
        callee = cg_lower_expr(ast_callee, ctx);
    }
    if (callee == NULL) {
        ctx->failed = true;
        return NULL;
    }

    size_t arg_count = ast_expr->as.call.arg_count;
    cg_ir_expr_t **args = NULL;
    if (arg_count > 0) {
        args = (cg_ir_expr_t **)calloc(arg_count, sizeof(*args));
        if (args == NULL) {
            ctx->failed = true;
            return NULL;
        }
        for (size_t idx = 0; idx < arg_count; idx++) {
            args[idx] = cg_lower_expr(ast_expr->as.call.args[idx], ctx);
            if (args[idx] == NULL) {
                ctx->failed = true;
                break;
            }
        }
    }
    if (ctx->failed) {
        free((void *)args);
        return NULL;
    }

    cg_ir_expr_t *call = cg_ir_expr_call(ctx->module, callee, args, arg_count, span);
    free((void *)args);
    if (call == NULL) {
        ctx->failed = true;
    }
    return call;
}

static cg_ir_expr_t *cg_lower_expr(const cg_ast_expr_t *ast_expr, cg_lower_ctx_t *ctx) {
    if (ast_expr == NULL) {
        return NULL;
    }
    cg_ir_span_t span = cg_lower_span(&ast_expr->span, ctx);
    cg_ir_expr_t *expr = NULL;

    switch (ast_expr->kind) {
    case CG_AST_EXPR_CONST_INT:
        expr = cg_ir_expr_const_int(ctx->module, ast_expr->as.const_int,
                                    cg_lower_type(ast_expr->type, ctx), span);
        break;
    case CG_AST_EXPR_CONST_FLOAT:
        expr = cg_ir_expr_const_float(ctx->module, ast_expr->as.const_float,
                                      cg_lower_type(ast_expr->type, ctx), span);
        break;
    case CG_AST_EXPR_CONST_STRING:
        expr = cg_ir_expr_const_string(ctx->module, ast_expr->as.const_string,
                                       cg_lower_type(ast_expr->type, ctx), span);
        break;
    case CG_AST_EXPR_VAR_REF:
        expr = cg_lower_var_ref(ast_expr, span, ctx);
        break;
    case CG_AST_EXPR_ADDR_OF: {
        cg_ir_expr_t *operand = cg_lower_expr(ast_expr->as.operand, ctx);
        expr = operand != NULL ? cg_ir_expr_addr_of(ctx->module, operand, span) : NULL;
        break;
    }
    case CG_AST_EXPR_DEREF: {
        cg_ir_expr_t *operand = cg_lower_expr(ast_expr->as.operand, ctx);
        expr = operand != NULL ? cg_ir_expr_deref(ctx->module, operand, span) : NULL;
        break;
    }
    case CG_AST_EXPR_FIELD:
        expr = cg_lower_field_expr(ast_expr, span, ctx);
        break;
    case CG_AST_EXPR_INDEX: {
        cg_ir_expr_t *base = cg_lower_expr(ast_expr->as.index.base, ctx);
        cg_ir_expr_t *index = cg_lower_expr(ast_expr->as.index.index, ctx);
        if (base == NULL || index == NULL) {
            ctx->failed = true;
            break;
        }
        expr = cg_ir_expr_index(ctx->module, base, index, span);
        break;
    }
    case CG_AST_EXPR_CAST: {
        const cg_ir_type_t *target = cg_lower_type(ast_expr->as.cast.target, ctx);
        cg_ir_expr_t *operand = cg_lower_expr(ast_expr->as.cast.operand, ctx);
        if (target == NULL || operand == NULL) {
            ctx->failed = true;
            break;
        }
        expr = cg_ir_expr_cast(ctx->module, target, operand, span);
        break;
    }
    case CG_AST_EXPR_BINARY: {
        cg_ir_expr_t *lhs = cg_lower_expr(ast_expr->as.binary.lhs, ctx);
        cg_ir_expr_t *rhs = cg_lower_expr(ast_expr->as.binary.rhs, ctx);
        if (lhs == NULL || rhs == NULL) {
            ctx->failed = true;
            break;
        }
        expr = cg_ir_expr_binary(ctx->module, cg_ast_binop_map[ast_expr->as.binary.op], lhs, rhs,
                                 span);
        break;
    }
    case CG_AST_EXPR_UNARY: {
        cg_ir_expr_t *operand = cg_lower_expr(ast_expr->as.unary.operand, ctx);
        if (operand == NULL) {
            ctx->failed = true;
            break;
        }
        expr = cg_ir_expr_unary(ctx->module, cg_ast_unop_map[ast_expr->as.unary.op], operand, span);
        break;
    }
    case CG_AST_EXPR_CALL:
        expr = cg_lower_call(ast_expr, span, ctx);
        break;
    case CG_AST_EXPR_UNKNOWN:
    default:
        expr = cg_ir_expr_unknown(ctx->module, span);
        break;
    }

    if (expr == NULL) {
        ctx->failed = true;
    }
    return expr;
}

static cg_ir_variable_t *cg_lower_variable(const cg_ast_variable_t *ast_variable,
                                           cg_lower_ctx_t *ctx) {
    const cg_ir_type_t *type = cg_lower_type(ast_variable->type, ctx);
    if (type == NULL) {
        return NULL;
    }
    cg_ir_span_t span = cg_lower_span(&ast_variable->span, ctx);
    cg_ir_variable_t *variable = cg_ir_variable_new(ctx->module, ast_variable->name, type, span);
    if (variable == NULL) {
        ctx->failed = true;
        return NULL;
    }
    if (ast_variable->initializer != NULL) {
        cg_ir_expr_t *initializer = cg_lower_expr(ast_variable->initializer, ctx);
        if (initializer == NULL) {
            ctx->failed = true;
            return NULL;
        }
        (void)cg_ir_variable_set_initializer(variable, initializer);
    }
    return variable;
}

static cg_ir_stmt_t *cg_lower_stmt(const cg_ast_stmt_t *ast_stmt, cg_lower_ctx_t *ctx);

static cg_ir_stmt_t *cg_lower_block(const cg_ast_stmt_t *ast_stmt, cg_ir_span_t span,
                                    cg_lower_ctx_t *ctx) {
    size_t count = ast_stmt->as.block.count;
    cg_ir_stmt_t **stmts = NULL;
    if (count > 0) {
        stmts = (cg_ir_stmt_t **)calloc(count, sizeof(*stmts));
        if (stmts == NULL) {
            ctx->failed = true;
            return NULL;
        }
    }

    size_t scope_mark = ctx->scope_count;
    for (size_t idx = 0; idx < count; idx++) {
        stmts[idx] = cg_lower_stmt(ast_stmt->as.block.stmts[idx], ctx);
        if (stmts[idx] == NULL) {
            ctx->failed = true;
            break;
        }
    }
    ctx->scope_count = scope_mark;

    cg_ir_stmt_t *block = NULL;
    if (!ctx->failed) {
        block = cg_ir_stmt_block(ctx->module, stmts, count, span);
        if (block == NULL) {
            ctx->failed = true;
        }
    }
    free((void *)stmts);
    return block;
}

/* Lowers one case's constant value list; NULL when the case has no values
 * or lowering failed (ctx->failed is then set). */
static cg_ir_expr_t **cg_lower_case_values(const cg_ast_case_t *ast_case, cg_lower_ctx_t *ctx) {
    if (ast_case->value_count == 0) {
        return NULL;
    }
    cg_ir_expr_t **values = (cg_ir_expr_t **)calloc(ast_case->value_count, sizeof(*values));
    if (values == NULL) {
        ctx->failed = true;
        return NULL;
    }
    for (size_t val_idx = 0; val_idx < ast_case->value_count; val_idx++) {
        values[val_idx] = cg_lower_expr(ast_case->values[val_idx], ctx);
        if (values[val_idx] == NULL) {
            ctx->failed = true;
            free((void *)values);
            return NULL;
        }
    }
    return values;
}

static cg_ir_stmt_t **cg_lower_case_stmts(const cg_ast_case_t *ast_case, cg_lower_ctx_t *ctx) {
    if (ast_case->stmt_count == 0) {
        return NULL;
    }
    cg_ir_stmt_t **case_stmts = (cg_ir_stmt_t **)calloc(ast_case->stmt_count, sizeof(*case_stmts));
    if (case_stmts == NULL) {
        ctx->failed = true;
        return NULL;
    }
    for (size_t stmt_idx = 0; stmt_idx < ast_case->stmt_count; stmt_idx++) {
        case_stmts[stmt_idx] = cg_lower_stmt(ast_case->stmts[stmt_idx], ctx);
        if (case_stmts[stmt_idx] == NULL) {
            ctx->failed = true;
            free((void *)case_stmts);
            return NULL;
        }
    }
    return case_stmts;
}

static cg_ir_stmt_t *cg_lower_switch(const cg_ast_stmt_t *ast_stmt, cg_ir_span_t span,
                                     cg_lower_ctx_t *ctx) {
    cg_ir_expr_t *cond = cg_lower_expr(ast_stmt->as.switch_stmt.cond, ctx);
    if (cond == NULL) {
        ctx->failed = true;
        return NULL;
    }

    size_t case_count = ast_stmt->as.switch_stmt.case_count;
    cg_ir_case_t *cases = NULL;
    if (case_count > 0) {
        cases = (cg_ir_case_t *)calloc(case_count, sizeof(*cases));
        if (cases == NULL) {
            ctx->failed = true;
            return NULL;
        }
    }

    for (size_t idx = 0; idx < case_count && !ctx->failed; idx++) {
        const cg_ast_case_t *ast_case = &ast_stmt->as.switch_stmt.cases[idx];
        cg_ir_expr_t **values = cg_lower_case_values(ast_case, ctx);
        if (ctx->failed) {
            free((void *)values);
            break;
        }
        cg_ir_stmt_t **case_stmts = cg_lower_case_stmts(ast_case, ctx);
        if (ctx->failed) {
            free((void *)values);
            free((void *)case_stmts);
            break;
        }

        cg_ir_stmt_t *case_body = NULL;
        if (ast_case->stmt_count > 0) {
            case_body = cg_ir_stmt_block(ctx->module, case_stmts, ast_case->stmt_count, span);
            if (case_body == NULL) {
                ctx->failed = true;
            }
        }
        free((void *)case_stmts);
        if (ctx->failed) {
            free((void *)values);
            break;
        }

        cases[idx].values = values;
        cases[idx].value_count = ast_case->value_count;
        cases[idx].stmt = case_body;
    }

    cg_ir_stmt_t *stmt = NULL;
    if (!ctx->failed) {
        stmt = cg_ir_stmt_switch(ctx->module, cond, cases, case_count, span);
        if (stmt == NULL) {
            ctx->failed = true;
        }
    }
    /* The IR switch builder deep-copies the case array; release the local
     * value-pointer arrays afterwards (the IR nodes stay module-owned). */
    for (size_t idx = 0; idx < case_count; idx++) {
        free((void *)cases[idx].values);
    }
    free((void *)cases);
    return ctx->failed ? NULL : stmt;
}

static cg_ir_stmt_t *cg_lower_decl_stmt(const cg_ast_stmt_t *ast_stmt, cg_ir_span_t span,
                                        cg_lower_ctx_t *ctx) {
    cg_ir_variable_t *variable = cg_lower_variable(ast_stmt->as.variable, ctx);
    if (variable == NULL) {
        ctx->failed = true;
        return NULL;
    }
    if (ctx->current_function != NULL &&
        !cg_ir_function_add_local(ctx->current_function, variable)) {
        ctx->failed = true;
        return NULL;
    }
    if (!cg_scope_push(ctx, variable->name, variable)) {
        ctx->failed = true;
        return NULL;
    }
    return cg_ir_stmt_decl(ctx->module, variable, span);
}

static cg_ir_stmt_t *cg_lower_if_stmt(const cg_ast_stmt_t *ast_stmt, cg_ir_span_t span,
                                      cg_lower_ctx_t *ctx) {
    cg_ir_expr_t *cond = cg_lower_expr(ast_stmt->as.if_stmt.cond, ctx);
    cg_ir_stmt_t *then_branch = cg_lower_stmt(ast_stmt->as.if_stmt.then_branch, ctx);
    cg_ir_stmt_t *else_branch = ast_stmt->as.if_stmt.else_branch != NULL
                                    ? cg_lower_stmt(ast_stmt->as.if_stmt.else_branch, ctx)
                                    : NULL;
    if (cond == NULL || then_branch == NULL ||
        (ast_stmt->as.if_stmt.else_branch != NULL && else_branch == NULL)) {
        ctx->failed = true;
        return NULL;
    }
    return cg_ir_stmt_if(ctx->module, cond, then_branch, else_branch, span);
}

static cg_ir_stmt_t *cg_lower_while_stmt(const cg_ast_stmt_t *ast_stmt, cg_ir_span_t span,
                                         cg_lower_ctx_t *ctx) {
    cg_ir_expr_t *cond = cg_lower_expr(ast_stmt->as.while_stmt.cond, ctx);
    cg_ir_stmt_t *body = cg_lower_stmt(ast_stmt->as.while_stmt.body, ctx);
    if (cond == NULL || body == NULL) {
        ctx->failed = true;
        return NULL;
    }
    return cg_ir_stmt_while(ctx->module, cond, body, span);
}

static cg_ir_stmt_t *cg_lower_for_stmt(const cg_ast_stmt_t *ast_stmt, cg_ir_span_t span,
                                       cg_lower_ctx_t *ctx) {
    cg_ir_stmt_t *init =
        ast_stmt->as.for_stmt.init != NULL ? cg_lower_stmt(ast_stmt->as.for_stmt.init, ctx) : NULL;
    cg_ir_expr_t *cond =
        ast_stmt->as.for_stmt.cond != NULL ? cg_lower_expr(ast_stmt->as.for_stmt.cond, ctx) : NULL;
    cg_ir_stmt_t *step =
        ast_stmt->as.for_stmt.step != NULL ? cg_lower_stmt(ast_stmt->as.for_stmt.step, ctx) : NULL;
    cg_ir_stmt_t *body = cg_lower_stmt(ast_stmt->as.for_stmt.body, ctx);
    if ((ast_stmt->as.for_stmt.init != NULL && init == NULL) ||
        (ast_stmt->as.for_stmt.cond != NULL && cond == NULL) ||
        (ast_stmt->as.for_stmt.step != NULL && step == NULL) || body == NULL) {
        ctx->failed = true;
        return NULL;
    }
    return cg_ir_stmt_for(ctx->module, init, cond, step, body, span);
}

static cg_ir_stmt_t *cg_lower_stmt(const cg_ast_stmt_t *ast_stmt, cg_lower_ctx_t *ctx) {
    if (ast_stmt == NULL) {
        return NULL;
    }
    cg_ir_span_t span = cg_lower_span(&ast_stmt->span, ctx);
    cg_ir_stmt_t *stmt = NULL;

    switch (ast_stmt->kind) {
    case CG_AST_STMT_EMPTY:
        stmt = cg_ir_stmt_empty(ctx->module, span);
        break;
    case CG_AST_STMT_BLOCK:
        stmt = cg_lower_block(ast_stmt, span, ctx);
        break;
    case CG_AST_STMT_DECL:
        stmt = cg_lower_decl_stmt(ast_stmt, span, ctx);
        break;
    case CG_AST_STMT_ASSIGN: {
        cg_ir_expr_t *target = cg_lower_expr(ast_stmt->as.assign.target, ctx);
        cg_ir_expr_t *value = cg_lower_expr(ast_stmt->as.assign.value, ctx);
        if (target == NULL || value == NULL) {
            ctx->failed = true;
            break;
        }
        stmt = cg_ir_stmt_assign(ctx->module, target, value, span);
        break;
    }
    case CG_AST_STMT_EXPR: {
        cg_ir_expr_t *expr = cg_lower_expr(ast_stmt->as.expr, ctx);
        if (expr == NULL) {
            ctx->failed = true;
            break;
        }
        stmt = cg_ir_stmt_expr(ctx->module, expr, span);
        break;
    }
    case CG_AST_STMT_RETURN: {
        cg_ir_expr_t *value =
            ast_stmt->as.ret.value != NULL ? cg_lower_expr(ast_stmt->as.ret.value, ctx) : NULL;
        if (ast_stmt->as.ret.value != NULL && value == NULL) {
            ctx->failed = true;
            break;
        }
        stmt = cg_ir_stmt_return(ctx->module, value, span);
        break;
    }
    case CG_AST_STMT_IF:
        stmt = cg_lower_if_stmt(ast_stmt, span, ctx);
        break;
    case CG_AST_STMT_WHILE:
        stmt = cg_lower_while_stmt(ast_stmt, span, ctx);
        break;
    case CG_AST_STMT_FOR:
        stmt = cg_lower_for_stmt(ast_stmt, span, ctx);
        break;
    case CG_AST_STMT_BREAK:
        stmt = cg_ir_stmt_break(ctx->module, span);
        break;
    case CG_AST_STMT_CONTINUE:
        stmt = cg_ir_stmt_continue(ctx->module, span);
        break;
    case CG_AST_STMT_SWITCH:
        stmt = cg_lower_switch(ast_stmt, span, ctx);
        break;
    case CG_AST_STMT_GOTO:
        stmt = cg_ir_stmt_goto(ctx->module, ast_stmt->as.label.label, span);
        break;
    case CG_AST_STMT_LABEL:
        stmt = cg_ir_stmt_label(ctx->module, ast_stmt->as.label.label, span);
        break;
    case CG_AST_STMT_UNKNOWN:
    default:
        stmt = cg_ir_stmt_unknown(ctx->module, span);
        break;
    }

    if (stmt == NULL) {
        ctx->failed = true;
    }
    return stmt;
}

static bool cg_lower_function(const cg_ast_function_t *ast_function, cg_lower_ctx_t *ctx) {
    const cg_ir_type_t *ir_type = cg_lower_type(ast_function->type, ctx);
    if (ir_type == NULL || ir_type->kind != CG_IR_TYPE_FUNCTION) {
        ctx->failed = true;
        return false;
    }
    cg_ir_span_t span = cg_lower_span(&ast_function->span, ctx);
    cg_ir_function_t *function = cg_ir_function_new(ctx->module, ast_function->name, ir_type, span);
    if (function == NULL) {
        ctx->failed = true;
        return false;
    }

    ctx->current_function = function;
    for (size_t idx = 0; idx < ast_function->param_count && !ctx->failed; idx++) {
        cg_ir_variable_t *param = cg_lower_variable(ast_function->params[idx], ctx);
        if (param == NULL) {
            ctx->failed = true;
            break;
        }
        if (!cg_ir_function_add_param(function, param) || !cg_scope_push(ctx, param->name, param)) {
            ctx->failed = true;
            break;
        }
    }

    cg_ir_stmt_t *body = NULL;
    if (!ctx->failed && ast_function->body != NULL) {
        body = cg_lower_stmt(ast_function->body, ctx);
        if (body == NULL) {
            ctx->failed = true;
        }
    }
    if (!ctx->failed && !cg_ir_function_set_body(function, body)) {
        ctx->failed = true;
    }
    ctx->current_function = NULL;
    return !ctx->failed;
}

/* Lowers the unit's file-scope variables into the module's globals, in
 * source order, before any function body (bodies reference the globals). A
 * global's initial value is not modeled: only in-function assignments carry
 * values into the analysis. */
static void cg_lower_globals(const cg_frontend_unit_t *unit, cg_lower_ctx_t *ctx) {
    for (size_t idx = 0; idx < unit->global_count && !ctx->failed; idx++) {
        const cg_ast_variable_t *ast_variable = unit->globals[idx];
        if (ast_variable == NULL) {
            continue;
        }
        const cg_ir_type_t *type = cg_lower_type(ast_variable->type, ctx);
        if (type == NULL) {
            ctx->failed = true;
            break;
        }
        cg_ir_span_t span = cg_lower_span(&ast_variable->span, ctx);
        cg_ir_variable_t *variable =
            cg_ir_variable_new(ctx->module, ast_variable->name, type, span);
        if (variable == NULL || !cg_ir_module_add_global(ctx->module, variable)) {
            ctx->failed = true;
            break;
        }
    }
}

bool cg_frontend_lower_unit(const cg_frontend_unit_t *unit, cg_ir_module_t *module, char *err_buf,
                            size_t err_buf_size) {
    if (unit == NULL || module == NULL) {
        cg_frontend_set_error(err_buf, err_buf_size, "invalid lowering arguments");
        return false;
    }

    cg_lower_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.module = module;

    cg_lower_globals(unit, &ctx);
    for (size_t idx = 0; idx < unit->function_count && !ctx.failed; idx++) {
        if (!cg_lower_function(unit->functions[idx], &ctx)) {
            ctx.failed = true;
        }
    }

    free((void *)ctx.scope);
    free((void *)ctx.memo);

    if (ctx.failed) {
        cg_frontend_set_error(err_buf, err_buf_size, "out of memory building IR");
        return false;
    }
    return true;
}
