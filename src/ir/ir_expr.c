#include "cguard/ir.h"

#include <stdint.h>
#include <stdlib.h>

#include "ir_internal.h"

void cg_ir_expr_item_free(void *item) {
    cg_ir_expr_t *expr = (cg_ir_expr_t *)item;
    if (expr->kind == CG_IR_EXPR_CALL) {
        free((void *)expr->as.call.args);
        expr->as.call.args = NULL;
    }
}

static cg_ir_expr_t *cg_ir_expr_new(cg_ir_module_t *module, cg_ir_expr_kind_t kind,
                                    cg_ir_span_t span) {
    if (module == NULL) {
        return NULL;
    }
    cg_ir_expr_t *expr = (cg_ir_expr_t *)calloc(1, sizeof(*expr));
    if (expr == NULL) {
        return NULL;
    }
    expr->kind = kind;
    expr->span = cg_ir_span_copy(module, span);
    if (!cg_ir_pool_push(&module->exprs, expr)) {
        free(expr);
        return NULL;
    }
    return expr;
}

static bool cg_ir_binop_is_comparison(cg_ir_binop_t binop) {
    return binop == CG_IR_BINOP_EQ || binop == CG_IR_BINOP_NE || binop == CG_IR_BINOP_LT ||
           binop == CG_IR_BINOP_LE || binop == CG_IR_BINOP_GT || binop == CG_IR_BINOP_GE ||
           binop == CG_IR_BINOP_LOGICAL_AND || binop == CG_IR_BINOP_LOGICAL_OR;
}

cg_ir_expr_t *cg_ir_expr_const_int(cg_ir_module_t *module, int64_t value, const cg_ir_type_t *type,
                                   cg_ir_span_t span) {
    cg_ir_expr_t *expr = cg_ir_expr_new(module, CG_IR_EXPR_CONST_INT, span);
    if (expr == NULL) {
        return NULL;
    }
    expr->type = type;
    expr->as.const_int = value;
    return expr;
}

cg_ir_expr_t *cg_ir_expr_const_float(cg_ir_module_t *module, double value, const cg_ir_type_t *type,
                                     cg_ir_span_t span) {
    cg_ir_expr_t *expr = cg_ir_expr_new(module, CG_IR_EXPR_CONST_FLOAT, span);
    if (expr == NULL) {
        return NULL;
    }
    expr->type = type;
    expr->as.const_float = value;
    return expr;
}

cg_ir_expr_t *cg_ir_expr_const_string(cg_ir_module_t *module, const char *value,
                                      const cg_ir_type_t *type, cg_ir_span_t span) {
    if (value == NULL) {
        return NULL;
    }
    const char *interned = cg_ir_intern(module, value);
    if (interned == NULL) {
        return NULL;
    }
    cg_ir_expr_t *expr = cg_ir_expr_new(module, CG_IR_EXPR_CONST_STRING, span);
    if (expr == NULL) {
        return NULL;
    }
    expr->type = type;
    expr->as.const_string = interned;
    return expr;
}

cg_ir_expr_t *cg_ir_expr_const_null(cg_ir_module_t *module, const cg_ir_type_t *type,
                                    cg_ir_span_t span) {
    cg_ir_expr_t *expr = cg_ir_expr_new(module, CG_IR_EXPR_CONST_NULL, span);
    if (expr == NULL) {
        return NULL;
    }
    expr->type = type;
    return expr;
}

cg_ir_expr_t *cg_ir_expr_var_ref(cg_ir_module_t *module, const cg_ir_variable_t *var,
                                 cg_ir_span_t span) {
    if (var == NULL) {
        return NULL;
    }
    cg_ir_expr_t *expr = cg_ir_expr_new(module, CG_IR_EXPR_VAR_REF, span);
    if (expr == NULL) {
        return NULL;
    }
    expr->type = var->type;
    expr->as.var = var;
    return expr;
}

cg_ir_expr_t *cg_ir_expr_addr_of(cg_ir_module_t *module, cg_ir_expr_t *operand, cg_ir_span_t span) {
    if (operand == NULL) {
        return NULL;
    }
    cg_ir_expr_t *expr = cg_ir_expr_new(module, CG_IR_EXPR_ADDR_OF, span);
    if (expr == NULL) {
        return NULL;
    }
    if (operand->type != NULL) {
        expr->type = cg_ir_type_pointer(module, operand->type);
    }
    expr->as.operand = operand;
    return expr;
}

cg_ir_expr_t *cg_ir_expr_deref(cg_ir_module_t *module, cg_ir_expr_t *operand, cg_ir_span_t span) {
    if (operand == NULL) {
        return NULL;
    }
    cg_ir_expr_t *expr = cg_ir_expr_new(module, CG_IR_EXPR_DEREF, span);
    if (expr == NULL) {
        return NULL;
    }
    if (operand->type != NULL && operand->type->kind == CG_IR_TYPE_POINTER) {
        expr->type = operand->type->child;
    }
    expr->as.operand = operand;
    return expr;
}

cg_ir_expr_t *cg_ir_expr_field(cg_ir_module_t *module, cg_ir_expr_t *base, size_t field_index,
                               cg_ir_span_t span) {
    if (base == NULL) {
        return NULL;
    }
    if (base->type != NULL &&
        (base->type->kind == CG_IR_TYPE_STRUCT || base->type->kind == CG_IR_TYPE_UNION) &&
        field_index >= base->type->field_count) {
        return NULL;
    }
    cg_ir_expr_t *expr = cg_ir_expr_new(module, CG_IR_EXPR_FIELD, span);
    if (expr == NULL) {
        return NULL;
    }
    if (base->type != NULL &&
        (base->type->kind == CG_IR_TYPE_STRUCT || base->type->kind == CG_IR_TYPE_UNION)) {
        expr->type = base->type->fields[field_index].type;
    }
    expr->as.field.base = base;
    expr->as.field.field_index = field_index;
    return expr;
}

cg_ir_expr_t *cg_ir_expr_index(cg_ir_module_t *module, cg_ir_expr_t *base, cg_ir_expr_t *index,
                               cg_ir_span_t span) {
    if (base == NULL || index == NULL) {
        return NULL;
    }
    cg_ir_expr_t *expr = cg_ir_expr_new(module, CG_IR_EXPR_INDEX, span);
    if (expr == NULL) {
        return NULL;
    }
    if (base->type != NULL &&
        (base->type->kind == CG_IR_TYPE_POINTER || base->type->kind == CG_IR_TYPE_ARRAY)) {
        expr->type = base->type->child;
    }
    expr->as.index.base = base;
    expr->as.index.index = index;
    return expr;
}

cg_ir_expr_t *cg_ir_expr_cast(cg_ir_module_t *module, const cg_ir_type_t *target,
                              cg_ir_expr_t *operand, cg_ir_span_t span) {
    if (target == NULL || operand == NULL) {
        return NULL;
    }
    cg_ir_expr_t *expr = cg_ir_expr_new(module, CG_IR_EXPR_CAST, span);
    if (expr == NULL) {
        return NULL;
    }
    expr->type = target;
    expr->as.cast.target = target;
    expr->as.cast.operand = operand;
    return expr;
}

cg_ir_expr_t *cg_ir_expr_binary(cg_ir_module_t *module, cg_ir_binop_t binop, cg_ir_expr_t *lhs,
                                cg_ir_expr_t *rhs, cg_ir_span_t span) {
    if (lhs == NULL || rhs == NULL) {
        return NULL;
    }
    cg_ir_expr_t *expr = cg_ir_expr_new(module, CG_IR_EXPR_BINARY, span);
    if (expr == NULL) {
        return NULL;
    }
    if (cg_ir_binop_is_comparison(binop)) {
        expr->type = cg_ir_type_bool(module);
    } else {
        expr->type = lhs->type;
    }
    expr->as.binary.op = binop;
    expr->as.binary.lhs = lhs;
    expr->as.binary.rhs = rhs;
    return expr;
}

cg_ir_expr_t *cg_ir_expr_unary(cg_ir_module_t *module, cg_ir_unop_t unop, cg_ir_expr_t *operand,
                               cg_ir_span_t span) {
    if (operand == NULL) {
        return NULL;
    }
    cg_ir_expr_t *expr = cg_ir_expr_new(module, CG_IR_EXPR_UNARY, span);
    if (expr == NULL) {
        return NULL;
    }
    if (unop == CG_IR_UNOP_LOGICAL_NOT) {
        expr->type = cg_ir_type_bool(module);
    } else {
        expr->type = operand->type;
    }
    expr->as.unary.op = unop;
    expr->as.unary.operand = operand;
    return expr;
}

cg_ir_expr_t *cg_ir_expr_call(cg_ir_module_t *module, cg_ir_expr_t *callee,
                              cg_ir_expr_t *const *args, size_t arg_count, cg_ir_span_t span) {
    if (callee == NULL) {
        return NULL;
    }
    if (arg_count > 0 && args == NULL) {
        return NULL;
    }

    cg_ir_expr_t **args_copy = NULL;
    if (arg_count > 0) {
        args_copy = (cg_ir_expr_t **)malloc(arg_count * sizeof(*args_copy));
        if (args_copy == NULL) {
            return NULL;
        }
        for (size_t idx = 0; idx < arg_count; idx++) {
            if (args[idx] == NULL) {
                free((void *)args_copy);
                return NULL;
            }
            args_copy[idx] = args[idx];
        }
    }

    cg_ir_expr_t *expr = cg_ir_expr_new(module, CG_IR_EXPR_CALL, span);
    if (expr == NULL) {
        free((void *)args_copy);
        return NULL;
    }
    if (callee->type != NULL && callee->type->kind == CG_IR_TYPE_FUNCTION) {
        expr->type = callee->type->child;
    }
    expr->as.call.callee = callee;
    expr->as.call.args = args_copy;
    expr->as.call.arg_count = arg_count;
    return expr;
}

cg_ir_expr_t *cg_ir_expr_func_ref(cg_ir_module_t *module, const char *name,
                                  const cg_ir_type_t *type, cg_ir_span_t span) {
    if (name == NULL) {
        return NULL;
    }
    const char *interned = cg_ir_intern(module, name);
    if (interned == NULL) {
        return NULL;
    }
    cg_ir_expr_t *expr = cg_ir_expr_new(module, CG_IR_EXPR_FUNC_REF, span);
    if (expr == NULL) {
        return NULL;
    }
    expr->type = type != NULL ? type : cg_ir_type_unknown(module);
    expr->as.func_ref.func_name = interned;
    return expr;
}

cg_ir_expr_t *cg_ir_expr_unknown(cg_ir_module_t *module, cg_ir_span_t span) {
    cg_ir_expr_t *expr = cg_ir_expr_new(module, CG_IR_EXPR_UNKNOWN, span);
    if (expr == NULL) {
        return NULL;
    }
    expr->type = cg_ir_type_unknown(module);
    return expr;
}