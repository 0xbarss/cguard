#include "cguard/ir.h"
#include "test_harness.h"

#include <stdio.h>
#include <string.h>

/*
 * Test bodies are flat, assert-dense sequences by design. Each CG_TEST_ASSERT
 * and CG_TEST_RUN expansion adds control flow that dominates the
 * cognitive-complexity metric without reflecting real branching logic, so the
 * check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

static cg_ir_span_t make_span(const char *file, unsigned int line, unsigned int column) {
    cg_ir_span_t span;
    span.begin.file = file;
    span.begin.line = line;
    span.begin.column = column;
    span.end.file = file;
    span.end.line = line;
    span.end.column = column + 1;
    return span;
}

static int test_module_lifecycle(cg_test_runner_t *runner) {
    cg_ir_module_t *temporary = cg_ir_module_new();
    CG_TEST_ASSERT(runner, temporary != NULL);
    cg_ir_module_free(temporary);
    cg_ir_module_free(NULL);

    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);
    CG_TEST_ASSERT_EQ_INT(runner, 0, (int)cg_ir_module_function_count(module));
    CG_TEST_ASSERT(runner, cg_ir_module_function_at(module, 0) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_module_function_count(NULL) == 0);
    CG_TEST_ASSERT(runner, cg_ir_module_function_at(NULL, 0) == NULL);
    cg_ir_module_free(module);
    return 0;
}

static int test_string_interning(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const char *first = cg_ir_module_intern_str(module, "alpha");
    const char *second = cg_ir_module_intern_str(module, "alpha");
    const char *third = cg_ir_module_intern_str(module, "beta");
    CG_TEST_ASSERT(runner, first != NULL);
    CG_TEST_ASSERT(runner, first == second);
    CG_TEST_ASSERT(runner, third != NULL);
    CG_TEST_ASSERT(runner, third != first);
    CG_TEST_ASSERT(runner, strcmp(first, "alpha") == 0);
    CG_TEST_ASSERT(runner, cg_ir_module_intern_str(module, NULL) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_module_intern_str(NULL, "alpha") == NULL);

    cg_ir_module_free(module);
    return 0;
}

static int test_primitive_types(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *void_type = cg_ir_type_void(module);
    const cg_ir_type_t *bool_type = cg_ir_type_bool(module);
    const cg_ir_type_t *unknown_type = cg_ir_type_unknown(module);
    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    const cg_ir_type_t *uint_type = cg_ir_type_integer(module, 64, false);
    const cg_ir_type_t *double_type = cg_ir_type_float(module, 64);

    CG_TEST_ASSERT(runner, void_type != NULL && void_type->kind == CG_IR_TYPE_VOID);
    CG_TEST_ASSERT(runner, bool_type != NULL && bool_type->kind == CG_IR_TYPE_BOOL);
    CG_TEST_ASSERT(runner, unknown_type != NULL && unknown_type->kind == CG_IR_TYPE_UNKNOWN);
    CG_TEST_ASSERT(runner, int_type != NULL && int_type->kind == CG_IR_TYPE_INTEGER);
    CG_TEST_ASSERT(runner, int_type->width_bits == 32 && int_type->is_signed);
    CG_TEST_ASSERT(runner, uint_type != NULL && !uint_type->is_signed);
    CG_TEST_ASSERT(runner, double_type != NULL && double_type->kind == CG_IR_TYPE_FLOAT);
    CG_TEST_ASSERT(runner, double_type->width_bits == 64);

    CG_TEST_ASSERT(runner, cg_ir_type_void(module) == void_type);
    CG_TEST_ASSERT(runner, cg_ir_type_bool(module) == bool_type);
    CG_TEST_ASSERT(runner, cg_ir_type_unknown(module) == unknown_type);

    CG_TEST_ASSERT(runner, cg_ir_type_integer(module, 7, true) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_type_integer(module, 0, true) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_type_float(module, 48) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_type_void(NULL) == NULL);

    cg_ir_module_free(module);
    return 0;
}

static int test_pointer_and_array_types(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    const cg_ir_type_t *char_ptr = cg_ir_type_pointer(module, int_type);
    const cg_ir_type_t *array_type = cg_ir_type_array(module, int_type, 16);
    const cg_ir_type_t *vla_type = cg_ir_type_array(module, int_type, CG_IR_ARRAY_LEN_UNKNOWN);

    CG_TEST_ASSERT(runner, char_ptr != NULL && char_ptr->kind == CG_IR_TYPE_POINTER);
    CG_TEST_ASSERT(runner, char_ptr->child == int_type);
    CG_TEST_ASSERT(runner, array_type != NULL && array_type->kind == CG_IR_TYPE_ARRAY);
    CG_TEST_ASSERT(runner, array_type->child == int_type);
    CG_TEST_ASSERT(runner, array_type->array_length == 16);
    CG_TEST_ASSERT(runner, vla_type != NULL && vla_type->array_length == CG_IR_ARRAY_LEN_UNKNOWN);

    CG_TEST_ASSERT(runner, cg_ir_type_pointer(module, NULL) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_type_array(module, NULL, 4) == NULL);

    cg_ir_module_free(module);
    return 0;
}

static int test_composite_and_function_types(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    const cg_ir_type_t *char_ptr = cg_ir_type_pointer(module, cg_ir_type_integer(module, 8, false));

    cg_ir_field_t fields[2] = {
        {.name = "id", .offset_bytes = 0},
        {.name = "next", .offset_bytes = 8},
    };
    fields[0].type = int_type;
    fields[1].type = char_ptr;

    const cg_ir_type_t *record = cg_ir_type_composite(module, CG_IR_TYPE_STRUCT, fields, 2);
    CG_TEST_ASSERT(runner, record != NULL);
    CG_TEST_ASSERT(runner, record->kind == CG_IR_TYPE_STRUCT);
    CG_TEST_ASSERT(runner, record->field_count == 2);
    CG_TEST_ASSERT(runner, strcmp(record->fields[0].name, "id") == 0);
    CG_TEST_ASSERT(runner, record->fields[0].type == int_type);
    CG_TEST_ASSERT(runner, record->fields[1].type == char_ptr);
    CG_TEST_ASSERT(runner, cg_ir_module_intern_str(module, "id") == record->fields[0].name);

    const cg_ir_type_t *payload = cg_ir_type_composite(module, CG_IR_TYPE_UNION, NULL, 0);
    CG_TEST_ASSERT(runner, payload != NULL && payload->kind == CG_IR_TYPE_UNION);
    CG_TEST_ASSERT(runner, payload->field_count == 0);

    CG_TEST_ASSERT(runner, cg_ir_type_composite(module, CG_IR_TYPE_POINTER, NULL, 0) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_type_composite(module, CG_IR_TYPE_STRUCT, NULL, 3) == NULL);

    const cg_ir_type_t *param_types[] = {int_type, char_ptr};
    const cg_ir_type_t *void_type = cg_ir_type_void(module);
    const cg_ir_type_t *func_type = cg_ir_type_function(module, void_type, param_types, 2);
    CG_TEST_ASSERT(runner, func_type != NULL && func_type->kind == CG_IR_TYPE_FUNCTION);
    CG_TEST_ASSERT(runner, func_type->child == void_type);
    CG_TEST_ASSERT(runner, func_type->param_count == 2);
    CG_TEST_ASSERT(runner, func_type->params[0] == int_type);
    CG_TEST_ASSERT(runner, func_type->params[1] == char_ptr);

    CG_TEST_ASSERT(runner, cg_ir_type_function(module, NULL, NULL, 0) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_type_function(module, void_type, NULL, 1) == NULL);

    const cg_ir_type_t *no_params = cg_ir_type_function(module, void_type, NULL, 0);
    CG_TEST_ASSERT(runner, no_params != NULL && no_params->param_count == 0);

    cg_ir_module_free(module);
    return 0;
}

static int test_constant_expressions(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    const cg_ir_type_t *double_type = cg_ir_type_float(module, 64);
    const cg_ir_type_t *char_ptr = cg_ir_type_pointer(module, cg_ir_type_integer(module, 8, false));
    cg_ir_span_t span = make_span("test_ir.c", 10, 5);

    cg_ir_expr_t *int_const = cg_ir_expr_const_int(module, 42, int_type, span);
    CG_TEST_ASSERT(runner, int_const != NULL);
    CG_TEST_ASSERT(runner, int_const->kind == CG_IR_EXPR_CONST_INT);
    CG_TEST_ASSERT(runner, int_const->as.const_int == 42);
    CG_TEST_ASSERT(runner, int_const->type == int_type);
    CG_TEST_ASSERT(runner, strcmp(int_const->span.begin.file, "test_ir.c") == 0);
    CG_TEST_ASSERT(runner, int_const->span.begin.line == 10);
    CG_TEST_ASSERT(runner, int_const->span.end.column == 6);
    CG_TEST_ASSERT(runner,
                   cg_ir_module_intern_str(module, "test_ir.c") == int_const->span.begin.file);

    cg_ir_expr_t *float_const = cg_ir_expr_const_float(module, 2.5, double_type, span);
    CG_TEST_ASSERT(runner, float_const != NULL && float_const->kind == CG_IR_EXPR_CONST_FLOAT);
    CG_TEST_ASSERT(runner, float_const->as.const_float == 2.5);

    cg_ir_expr_t *null_const = cg_ir_expr_const_null(module, char_ptr, span);
    CG_TEST_ASSERT(runner, null_const != NULL && null_const->kind == CG_IR_EXPR_CONST_NULL);
    CG_TEST_ASSERT(runner, null_const->type == char_ptr);

    cg_ir_expr_t *string_const = cg_ir_expr_const_string(module, "hello", char_ptr, span);
    CG_TEST_ASSERT(runner, string_const != NULL && string_const->kind == CG_IR_EXPR_CONST_STRING);
    CG_TEST_ASSERT(runner, string_const->as.const_string != NULL);
    CG_TEST_ASSERT(runner, strcmp(string_const->as.const_string, "hello") == 0);
    CG_TEST_ASSERT(runner, cg_ir_expr_const_string(module, NULL, char_ptr, span) == NULL);

    cg_ir_module_free(module);
    return 0;
}

static int test_pointer_operation_expressions(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    cg_ir_span_t span = make_span("test_ir.c", 20, 1);

    cg_ir_variable_t *var = cg_ir_variable_new(module, "counter", int_type, span);
    CG_TEST_ASSERT(runner, var != NULL);
    CG_TEST_ASSERT(runner, strcmp(var->name, "counter") == 0);
    CG_TEST_ASSERT(runner, var->type == int_type);

    cg_ir_expr_t *var_ref = cg_ir_expr_var_ref(module, var, span);
    CG_TEST_ASSERT(runner, var_ref != NULL && var_ref->kind == CG_IR_EXPR_VAR_REF);
    CG_TEST_ASSERT(runner, var_ref->as.var == var);
    CG_TEST_ASSERT(runner, var_ref->type == int_type);
    CG_TEST_ASSERT(runner, cg_ir_expr_var_ref(module, NULL, span) == NULL);

    cg_ir_expr_t *addr = cg_ir_expr_addr_of(module, var_ref, span);
    CG_TEST_ASSERT(runner, addr != NULL && addr->kind == CG_IR_EXPR_ADDR_OF);
    CG_TEST_ASSERT(runner, addr->as.operand == var_ref);
    CG_TEST_ASSERT(runner, addr->type != NULL && addr->type->kind == CG_IR_TYPE_POINTER);
    CG_TEST_ASSERT(runner, addr->type->child == int_type);
    CG_TEST_ASSERT(runner, cg_ir_expr_addr_of(module, NULL, span) == NULL);

    cg_ir_expr_t *deref = cg_ir_expr_deref(module, addr, span);
    CG_TEST_ASSERT(runner, deref != NULL && deref->kind == CG_IR_EXPR_DEREF);
    CG_TEST_ASSERT(runner, deref->type == int_type);
    CG_TEST_ASSERT(runner, cg_ir_expr_deref(module, NULL, span) == NULL);

    cg_ir_expr_t *deref_unknown = cg_ir_expr_deref(module, var_ref, span);
    CG_TEST_ASSERT(runner, deref_unknown != NULL && deref_unknown->type == NULL);

    CG_TEST_ASSERT(runner, cg_ir_variable_new(module, NULL, int_type, span) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_variable_new(module, "x", NULL, span) == NULL);

    cg_ir_expr_t *index =
        cg_ir_expr_index(module, addr, cg_ir_expr_const_int(module, 0, int_type, span), span);
    CG_TEST_ASSERT(runner, index != NULL && index->kind == CG_IR_EXPR_INDEX);
    CG_TEST_ASSERT(runner, index->type == int_type);
    CG_TEST_ASSERT(runner, cg_ir_expr_index(module, NULL, NULL, span) == NULL);

    cg_ir_module_free(module);
    return 0;
}

static int test_field_and_cast_expressions(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    const cg_ir_type_t *char_ptr = cg_ir_type_pointer(module, cg_ir_type_integer(module, 8, false));
    cg_ir_span_t span = make_span("test_ir.c", 30, 3);

    cg_ir_field_t fields[2];
    fields[0].name = "id";
    fields[0].type = int_type;
    fields[0].offset_bytes = 0;
    fields[1].name = "next";
    fields[1].type = char_ptr;
    fields[1].offset_bytes = 8;
    const cg_ir_type_t *record = cg_ir_type_composite(module, CG_IR_TYPE_STRUCT, fields, 2);
    CG_TEST_ASSERT(runner, record != NULL);

    cg_ir_variable_t *record_var = cg_ir_variable_new(module, "node", record, span);
    CG_TEST_ASSERT(runner, record_var != NULL);

    cg_ir_expr_t *record_ref = cg_ir_expr_var_ref(module, record_var, span);
    cg_ir_expr_t *field_expr = cg_ir_expr_field(module, record_ref, 1, span);
    CG_TEST_ASSERT(runner, field_expr != NULL && field_expr->kind == CG_IR_EXPR_FIELD);
    CG_TEST_ASSERT(runner, field_expr->type == char_ptr);
    CG_TEST_ASSERT(runner, field_expr->as.field.field_index == 1);
    CG_TEST_ASSERT(runner, field_expr->as.field.base == record_ref);
    CG_TEST_ASSERT(runner, cg_ir_expr_field(module, record_ref, 2, span) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_expr_field(module, NULL, 0, span) == NULL);

    cg_ir_expr_t *cast = cg_ir_expr_cast(module, char_ptr, record_ref, span);
    CG_TEST_ASSERT(runner, cast != NULL && cast->kind == CG_IR_EXPR_CAST);
    CG_TEST_ASSERT(runner, cast->type == char_ptr);
    CG_TEST_ASSERT(runner, cast->as.cast.target == char_ptr);
    CG_TEST_ASSERT(runner, cast->as.cast.operand == record_ref);
    CG_TEST_ASSERT(runner, cg_ir_expr_cast(module, NULL, record_ref, span) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_expr_cast(module, char_ptr, NULL, span) == NULL);

    cg_ir_module_free(module);
    return 0;
}

static int test_arithmetic_and_call_expressions(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    const cg_ir_type_t *bool_type = cg_ir_type_bool(module);
    cg_ir_span_t span = make_span("test_ir.c", 40, 9);

    cg_ir_expr_t *lhs = cg_ir_expr_const_int(module, 10, int_type, span);
    cg_ir_expr_t *rhs = cg_ir_expr_const_int(module, 4, int_type, span);
    CG_TEST_ASSERT(runner, lhs != NULL && rhs != NULL);

    cg_ir_expr_t *sum = cg_ir_expr_binary(module, CG_IR_BINOP_ADD, lhs, rhs, span);
    CG_TEST_ASSERT(runner, sum != NULL && sum->kind == CG_IR_EXPR_BINARY);
    CG_TEST_ASSERT(runner, sum->as.binary.op == CG_IR_BINOP_ADD);
    CG_TEST_ASSERT(runner, sum->as.binary.lhs == lhs && sum->as.binary.rhs == rhs);
    CG_TEST_ASSERT(runner, sum->type == int_type);

    cg_ir_expr_t *cmp = cg_ir_expr_binary(module, CG_IR_BINOP_LT, lhs, rhs, span);
    CG_TEST_ASSERT(runner, cmp != NULL && cmp->type == bool_type);
    CG_TEST_ASSERT(runner, cg_ir_expr_binary(module, CG_IR_BINOP_ADD, NULL, rhs, span) == NULL);

    cg_ir_expr_t *neg = cg_ir_expr_unary(module, CG_IR_UNOP_MINUS, lhs, span);
    CG_TEST_ASSERT(runner, neg != NULL && neg->kind == CG_IR_EXPR_UNARY);
    CG_TEST_ASSERT(runner, neg->type == int_type);
    cg_ir_expr_t *not_expr = cg_ir_expr_unary(module, CG_IR_UNOP_LOGICAL_NOT, lhs, span);
    CG_TEST_ASSERT(runner, not_expr != NULL && not_expr->type == bool_type);
    CG_TEST_ASSERT(runner, cg_ir_expr_unary(module, CG_IR_UNOP_MINUS, NULL, span) == NULL);

    const cg_ir_type_t *param_types[] = {int_type};
    const cg_ir_type_t *callee_type = cg_ir_type_function(module, int_type, param_types, 1);
    CG_TEST_ASSERT(runner, callee_type != NULL);

    cg_ir_variable_t *func_var = cg_ir_variable_new(module, "compute", callee_type, span);
    CG_TEST_ASSERT(runner, func_var != NULL);
    cg_ir_expr_t *callee = cg_ir_expr_var_ref(module, func_var, span);
    cg_ir_expr_t *args[1] = {lhs};
    cg_ir_expr_t *call = cg_ir_expr_call(module, callee, args, 1, span);
    CG_TEST_ASSERT(runner, call != NULL && call->kind == CG_IR_EXPR_CALL);
    CG_TEST_ASSERT(runner, call->type == int_type);
    CG_TEST_ASSERT(runner, call->as.call.arg_count == 1);
    CG_TEST_ASSERT(runner, call->as.call.args[0] == lhs);
    CG_TEST_ASSERT(runner, cg_ir_expr_call(module, NULL, args, 1, span) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_expr_call(module, callee, args, 0, span) != NULL);

    cg_ir_expr_t *bad_args[1] = {NULL};
    CG_TEST_ASSERT(runner, cg_ir_expr_call(module, callee, bad_args, 1, span) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_expr_call(module, callee, NULL, 2, span) == NULL);

    cg_ir_expr_t *func_ref = cg_ir_expr_func_ref(module, "helper", callee_type, span);
    CG_TEST_ASSERT(runner, func_ref != NULL && func_ref->kind == CG_IR_EXPR_FUNC_REF);
    CG_TEST_ASSERT(runner, strcmp(func_ref->as.func_ref.func_name, "helper") == 0);
    CG_TEST_ASSERT(runner, func_ref->type == callee_type);
    CG_TEST_ASSERT(runner, cg_ir_expr_func_ref(module, "helper", NULL, span) != NULL);
    CG_TEST_ASSERT(runner, cg_ir_expr_func_ref(module, NULL, callee_type, span) == NULL);
    cg_ir_expr_t *external_call =
        cg_ir_expr_call(module, cg_ir_expr_func_ref(module, "malloc", NULL, span), args, 1, span);
    CG_TEST_ASSERT(runner, external_call != NULL);
    /* A call through an untyped reference has no inferable result type. */
    CG_TEST_ASSERT(runner, external_call->type == NULL);

    cg_ir_module_free(module);
    return 0;
}

static int test_unknown_nodes(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *unknown_type = cg_ir_type_unknown(module);
    cg_ir_span_t span = make_span("test_ir.c", 58, 3);

    cg_ir_expr_t *unknown_expr = cg_ir_expr_unknown(module, span);
    CG_TEST_ASSERT(runner, unknown_expr != NULL && unknown_expr->kind == CG_IR_EXPR_UNKNOWN);
    CG_TEST_ASSERT(runner, unknown_expr->type == unknown_type);
    CG_TEST_ASSERT(runner, unknown_expr->span.begin.line == 58);

    cg_ir_stmt_t *unknown_stmt = cg_ir_stmt_unknown(module, span);
    CG_TEST_ASSERT(runner, unknown_stmt != NULL && unknown_stmt->kind == CG_IR_STMT_UNKNOWN);
    CG_TEST_ASSERT(runner, unknown_stmt->span.begin.line == 58);

    cg_ir_module_free(module);
    return 0;
}

static int test_stmt_empty_and_block(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    cg_ir_span_t span = make_span("test_ir.c", 50, 2);

    cg_ir_stmt_t *empty = cg_ir_stmt_empty(module, span);
    CG_TEST_ASSERT(runner, empty != NULL && empty->kind == CG_IR_STMT_EMPTY);

    cg_ir_stmt_t *expr_stmt =
        cg_ir_stmt_expr(module, cg_ir_expr_const_int(module, 1, int_type, span), span);
    cg_ir_stmt_t *ret =
        cg_ir_stmt_return(module, cg_ir_expr_const_int(module, 7, int_type, span), span);
    CG_TEST_ASSERT(runner, expr_stmt != NULL && ret != NULL);

    cg_ir_stmt_t *block_stmts[3] = {empty, expr_stmt, ret};
    cg_ir_stmt_t *block = cg_ir_stmt_block(module, block_stmts, 3, span);
    CG_TEST_ASSERT(runner, block != NULL && block->kind == CG_IR_STMT_BLOCK);
    CG_TEST_ASSERT(runner, block->as.block.count == 3);
    CG_TEST_ASSERT(runner, block->as.block.stmts[1] == expr_stmt);
    CG_TEST_ASSERT(runner, block->as.block.stmts[2] == ret);

    cg_ir_stmt_t *empty_block = cg_ir_stmt_block(module, NULL, 0, span);
    CG_TEST_ASSERT(runner, empty_block != NULL && empty_block->as.block.count == 0);
    CG_TEST_ASSERT(runner, cg_ir_stmt_block(module, NULL, 2, span) == NULL);

    cg_ir_module_free(module);
    return 0;
}

static int test_stmt_decl_and_assign(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    cg_ir_span_t span = make_span("test_ir.c", 51, 2);

    cg_ir_variable_t *var = cg_ir_variable_new(module, "slot", int_type, span);
    cg_ir_expr_t *value = cg_ir_expr_const_int(module, 7, int_type, span);
    CG_TEST_ASSERT(runner, var != NULL && value != NULL);

    cg_ir_stmt_t *decl = cg_ir_stmt_decl(module, var, span);
    CG_TEST_ASSERT(runner, decl != NULL && decl->kind == CG_IR_STMT_DECL);
    CG_TEST_ASSERT(runner, decl->as.decl.variable == var);
    CG_TEST_ASSERT(runner, cg_ir_stmt_decl(module, NULL, span) == NULL);

    cg_ir_expr_t *target = cg_ir_expr_var_ref(module, var, span);
    CG_TEST_ASSERT(runner, target != NULL);
    cg_ir_stmt_t *assign = cg_ir_stmt_assign(module, target, value, span);
    CG_TEST_ASSERT(runner, assign != NULL && assign->kind == CG_IR_STMT_ASSIGN);
    CG_TEST_ASSERT(runner, assign->as.assign.target == target);
    CG_TEST_ASSERT(runner, assign->as.assign.value == value);
    CG_TEST_ASSERT(runner, cg_ir_stmt_assign(module, NULL, value, span) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_stmt_assign(module, target, NULL, span) == NULL);

    cg_ir_module_free(module);
    return 0;
}

static int test_stmt_expr_and_return(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    cg_ir_span_t span = make_span("test_ir.c", 52, 2);

    cg_ir_expr_t *cond = cg_ir_expr_const_int(module, 1, int_type, span);
    cg_ir_expr_t *value = cg_ir_expr_const_int(module, 7, int_type, span);
    CG_TEST_ASSERT(runner, cond != NULL && value != NULL);

    cg_ir_stmt_t *expr_stmt = cg_ir_stmt_expr(module, cond, span);
    CG_TEST_ASSERT(runner, expr_stmt != NULL && expr_stmt->kind == CG_IR_STMT_EXPR);
    CG_TEST_ASSERT(runner, expr_stmt->as.expr_stmt.expr == cond);
    CG_TEST_ASSERT(runner, cg_ir_stmt_expr(module, NULL, span) == NULL);

    cg_ir_stmt_t *ret = cg_ir_stmt_return(module, value, span);
    CG_TEST_ASSERT(runner, ret != NULL && ret->kind == CG_IR_STMT_RETURN);
    CG_TEST_ASSERT(runner, ret->as.ret.value == value);

    cg_ir_stmt_t *bare_ret = cg_ir_stmt_return(module, NULL, span);
    CG_TEST_ASSERT(runner, bare_ret != NULL && bare_ret->as.ret.value == NULL);

    cg_ir_module_free(module);
    return 0;
}

static int test_stmt_if(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    cg_ir_span_t span = make_span("test_ir.c", 53, 2);

    cg_ir_expr_t *cond = cg_ir_expr_const_int(module, 1, int_type, span);
    cg_ir_stmt_t *then_branch = cg_ir_stmt_empty(module, span);
    cg_ir_stmt_t *else_branch = cg_ir_stmt_empty(module, span);
    CG_TEST_ASSERT(runner, cond != NULL && then_branch != NULL && else_branch != NULL);

    cg_ir_stmt_t *if_stmt = cg_ir_stmt_if(module, cond, then_branch, else_branch, span);
    CG_TEST_ASSERT(runner, if_stmt != NULL && if_stmt->kind == CG_IR_STMT_IF);
    CG_TEST_ASSERT(runner, if_stmt->as.if_stmt.cond == cond);
    CG_TEST_ASSERT(runner, if_stmt->as.if_stmt.then_branch == then_branch);
    CG_TEST_ASSERT(runner, if_stmt->as.if_stmt.else_branch == else_branch);

    cg_ir_stmt_t *if_no_else = cg_ir_stmt_if(module, cond, then_branch, NULL, span);
    CG_TEST_ASSERT(runner, if_no_else != NULL && if_no_else->as.if_stmt.else_branch == NULL);
    CG_TEST_ASSERT(runner, cg_ir_stmt_if(module, NULL, then_branch, NULL, span) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_stmt_if(module, cond, NULL, NULL, span) == NULL);

    cg_ir_module_free(module);
    return 0;
}

static int test_stmt_loops(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    cg_ir_span_t span = make_span("test_ir.c", 54, 2);

    cg_ir_expr_t *cond = cg_ir_expr_const_int(module, 1, int_type, span);
    cg_ir_stmt_t *body = cg_ir_stmt_empty(module, span);
    cg_ir_stmt_t *init = cg_ir_stmt_empty(module, span);
    CG_TEST_ASSERT(runner, cond != NULL && body != NULL && init != NULL);

    cg_ir_stmt_t *while_stmt = cg_ir_stmt_while(module, cond, body, span);
    CG_TEST_ASSERT(runner, while_stmt != NULL && while_stmt->kind == CG_IR_STMT_WHILE);
    CG_TEST_ASSERT(runner, while_stmt->as.while_stmt.cond == cond);
    CG_TEST_ASSERT(runner, while_stmt->as.while_stmt.body == body);
    CG_TEST_ASSERT(runner, cg_ir_stmt_while(module, cond, NULL, span) == NULL);

    cg_ir_expr_t *step_value = cg_ir_expr_unary(module, CG_IR_UNOP_MINUS, cond, span);
    CG_TEST_ASSERT(runner, step_value != NULL);
    cg_ir_stmt_t *step_stmt = cg_ir_stmt_expr(module, step_value, span);
    CG_TEST_ASSERT(runner, step_stmt != NULL);
    cg_ir_stmt_t *for_stmt = cg_ir_stmt_for(module, init, cond, step_stmt, body, span);
    CG_TEST_ASSERT(runner, for_stmt != NULL && for_stmt->kind == CG_IR_STMT_FOR);
    CG_TEST_ASSERT(runner, for_stmt->as.for_stmt.init == init);
    CG_TEST_ASSERT(runner, for_stmt->as.for_stmt.cond == cond);
    CG_TEST_ASSERT(runner, for_stmt->as.for_stmt.step == step_stmt);
    CG_TEST_ASSERT(runner, for_stmt->as.for_stmt.body == body);
    CG_TEST_ASSERT(runner, cg_ir_stmt_for(module, NULL, NULL, NULL, NULL, span) == NULL);

    cg_ir_stmt_t *bare_for = cg_ir_stmt_for(module, NULL, NULL, NULL, body, span);
    CG_TEST_ASSERT(runner, bare_for != NULL && bare_for->as.for_stmt.init == NULL);

    cg_ir_module_free(module);
    return 0;
}

static int test_stmt_jump_and_label(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    cg_ir_span_t span = make_span("test_ir.c", 55, 2);

    cg_ir_stmt_t *break_stmt = cg_ir_stmt_break(module, span);
    cg_ir_stmt_t *continue_stmt = cg_ir_stmt_continue(module, span);
    CG_TEST_ASSERT(runner, break_stmt != NULL && break_stmt->kind == CG_IR_STMT_BREAK);
    CG_TEST_ASSERT(runner, continue_stmt != NULL && continue_stmt->kind == CG_IR_STMT_CONTINUE);

    cg_ir_stmt_t *goto_stmt = cg_ir_stmt_goto(module, "done", span);
    CG_TEST_ASSERT(runner, goto_stmt != NULL && goto_stmt->kind == CG_IR_STMT_GOTO);
    CG_TEST_ASSERT(runner, strcmp(goto_stmt->as.goto_stmt.label, "done") == 0);
    CG_TEST_ASSERT(runner, cg_ir_stmt_goto(module, NULL, span) == NULL);

    cg_ir_stmt_t *label_stmt = cg_ir_stmt_label(module, "done", span);
    CG_TEST_ASSERT(runner, label_stmt != NULL && label_stmt->kind == CG_IR_STMT_LABEL);
    CG_TEST_ASSERT(runner, strcmp(label_stmt->as.label_stmt.label, "done") == 0);
    CG_TEST_ASSERT(runner, cg_ir_stmt_label(module, NULL, span) == NULL);
    CG_TEST_ASSERT(runner,
                   cg_ir_module_intern_str(module, "done") == goto_stmt->as.goto_stmt.label);

    cg_ir_module_free(module);
    return 0;
}

static int test_stmt_switch(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    cg_ir_span_t span = make_span("test_ir.c", 56, 2);

    cg_ir_expr_t *cond = cg_ir_expr_const_int(module, 1, int_type, span);
    cg_ir_expr_t *value = cg_ir_expr_const_int(module, 7, int_type, span);
    cg_ir_stmt_t *body = cg_ir_stmt_empty(module, span);
    CG_TEST_ASSERT(runner, cond != NULL && value != NULL && body != NULL);

    cg_ir_expr_t *case_values[2] = {value, cond};
    const cg_ir_case_t cases[2] = {
        {case_values, 2, body},
        {NULL, 0, body},
    };
    cg_ir_stmt_t *switch_stmt = cg_ir_stmt_switch(module, cond, cases, 2, span);
    CG_TEST_ASSERT(runner, switch_stmt != NULL && switch_stmt->kind == CG_IR_STMT_SWITCH);
    CG_TEST_ASSERT(runner, switch_stmt->as.switch_stmt.cond == cond);
    CG_TEST_ASSERT(runner, switch_stmt->as.switch_stmt.case_count == 2);
    CG_TEST_ASSERT(runner, switch_stmt->as.switch_stmt.cases[0].values[0] == value);
    CG_TEST_ASSERT(runner, switch_stmt->as.switch_stmt.cases[0].values[1] == cond);
    CG_TEST_ASSERT(runner, switch_stmt->as.switch_stmt.cases[1].value_count == 0);
    CG_TEST_ASSERT(runner, switch_stmt->as.switch_stmt.cases[1].stmt == body);

    cg_ir_stmt_t *no_cases = cg_ir_stmt_switch(module, cond, NULL, 0, span);
    CG_TEST_ASSERT(runner, no_cases != NULL && no_cases->as.switch_stmt.case_count == 0);
    CG_TEST_ASSERT(runner, cg_ir_stmt_switch(module, NULL, cases, 2, span) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_stmt_switch(module, cond, NULL, 1, span) == NULL);

    cg_ir_module_free(module);
    return 0;
}

static int test_variable_initializer(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *bool_type = cg_ir_type_bool(module);
    cg_ir_span_t span = make_span("test_ir.c", 57, 2);

    cg_ir_variable_t *var = cg_ir_variable_new(module, "flag", bool_type, span);
    cg_ir_expr_t *value = cg_ir_expr_const_int(module, 1, bool_type, span);
    CG_TEST_ASSERT(runner, var != NULL && value != NULL);
    CG_TEST_ASSERT(runner, var->initializer == NULL);

    CG_TEST_ASSERT(runner, cg_ir_variable_set_initializer(var, value));
    CG_TEST_ASSERT(runner, var->initializer == value);
    CG_TEST_ASSERT(runner, !cg_ir_variable_set_initializer(NULL, value));

    cg_ir_module_free(module);
    return 0;
}

static int test_function_construction(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    const cg_ir_type_t *char_ptr = cg_ir_type_pointer(module, cg_ir_type_integer(module, 8, false));
    const cg_ir_type_t *param_types[] = {char_ptr};
    const cg_ir_type_t *func_type = cg_ir_type_function(module, int_type, param_types, 1);
    cg_ir_span_t span = make_span("test_ir.c", 60, 1);
    CG_TEST_ASSERT(runner, func_type != NULL);

    cg_ir_function_t *function = cg_ir_function_new(module, "copy_buffer", func_type, span);
    CG_TEST_ASSERT(runner, function != NULL);
    CG_TEST_ASSERT(runner, strcmp(function->name, "copy_buffer") == 0);
    CG_TEST_ASSERT(runner, function->type == func_type);
    CG_TEST_ASSERT(runner, !function->is_definition);
    CG_TEST_ASSERT_EQ_INT(runner, 1, (int)cg_ir_module_function_count(module));
    CG_TEST_ASSERT(runner, cg_ir_module_function_at(module, 0) == function);

    cg_ir_variable_t *param = cg_ir_variable_new(module, "src", char_ptr, span);
    CG_TEST_ASSERT(runner, param != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_add_param(function, param));
    CG_TEST_ASSERT_EQ_INT(runner, 1, (int)function->param_count);
    CG_TEST_ASSERT(runner, function->params[0] == param);
    CG_TEST_ASSERT(runner, !cg_ir_function_add_param(function, NULL));
    CG_TEST_ASSERT(runner, !cg_ir_function_add_param(NULL, param));

    cg_ir_variable_t *local = cg_ir_variable_new(module, "cursor", char_ptr, span);
    CG_TEST_ASSERT(runner, local != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_add_local(function, local));
    CG_TEST_ASSERT_EQ_INT(runner, 1, (int)function->local_count);

    cg_ir_stmt_t *body =
        cg_ir_stmt_return(module, cg_ir_expr_const_int(module, 0, int_type, span), span);
    CG_TEST_ASSERT(runner, body != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(function, body));
    CG_TEST_ASSERT(runner, function->body == body);
    CG_TEST_ASSERT(runner, function->is_definition);
    CG_TEST_ASSERT(runner, !cg_ir_function_set_body(NULL, body));

    const cg_ir_type_t *not_a_function = cg_ir_type_integer(module, 32, true);
    CG_TEST_ASSERT(runner, cg_ir_function_new(module, "bad", not_a_function, span) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_new(module, NULL, func_type, span) == NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_new(module, "bad", NULL, span) == NULL);

    cg_ir_module_free(module);
    return 0;
}

static int test_span_defaults(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    cg_ir_span_t span;
    span.begin.file = "span.c";
    span.begin.line = 3;
    span.begin.column = 7;
    span.end.file = NULL;
    span.end.line = 0;
    span.end.column = 0;

    cg_ir_expr_t *expr = cg_ir_expr_const_int(module, 1, int_type, span);
    CG_TEST_ASSERT(runner, expr != NULL);
    CG_TEST_ASSERT(runner, expr->span.begin.line == 3);
    CG_TEST_ASSERT(runner, expr->span.end.file == expr->span.begin.file);

    cg_ir_span_t zero_span;
    memset(&zero_span, 0, sizeof(zero_span));
    cg_ir_expr_t *zero_expr = cg_ir_expr_const_int(module, 2, int_type, zero_span);
    CG_TEST_ASSERT(runner, zero_expr != NULL);
    CG_TEST_ASSERT(runner, zero_expr->span.begin.file == NULL);
    CG_TEST_ASSERT(runner, zero_expr->span.begin.line == 0);

    cg_ir_module_free(module);
    return 0;
}

static int test_full_function_build_and_teardown(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    const cg_ir_type_t *char_ptr = cg_ir_type_pointer(module, cg_ir_type_integer(module, 8, false));
    const cg_ir_type_t *param_types[] = {char_ptr, int_type};
    const cg_ir_type_t *func_type = cg_ir_type_function(module, int_type, param_types, 2);
    cg_ir_span_t span = make_span("full.c", 1, 1);
    CG_TEST_ASSERT(runner, func_type != NULL);

    cg_ir_function_t *function = cg_ir_function_new(module, "process", func_type, span);
    CG_TEST_ASSERT(runner, function != NULL);

    cg_ir_variable_t *buffer = cg_ir_variable_new(module, "buffer", char_ptr, span);
    cg_ir_variable_t *count = cg_ir_variable_new(module, "count", int_type, span);
    CG_TEST_ASSERT(runner, buffer != NULL && count != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_add_param(function, buffer));
    CG_TEST_ASSERT(runner, cg_ir_function_add_param(function, count));

    cg_ir_expr_t *buffer_ref = cg_ir_expr_var_ref(module, buffer, span);
    cg_ir_expr_t *count_ref = cg_ir_expr_var_ref(module, count, span);
    CG_TEST_ASSERT(runner, buffer_ref != NULL && count_ref != NULL);

    cg_ir_variable_t *local = cg_ir_variable_new(module, "total", int_type, span);
    CG_TEST_ASSERT(runner, local != NULL);
    cg_ir_expr_t *local_ref = cg_ir_expr_var_ref(module, local, span);
    CG_TEST_ASSERT(runner, cg_ir_variable_set_initializer(local, local_ref));
    CG_TEST_ASSERT(runner, cg_ir_function_add_local(function, local));

    cg_ir_stmt_t *decl_stmt = cg_ir_stmt_decl(module, local, span);
    cg_ir_stmt_t *assign_stmt =
        cg_ir_stmt_assign(module, local_ref, cg_ir_expr_const_int(module, 0, int_type, span), span);

    const cg_ir_type_t *helper_param_types[] = {int_type};
    const cg_ir_type_t *helper_type = cg_ir_type_function(module, int_type, helper_param_types, 1);
    cg_ir_variable_t *helper_var = cg_ir_variable_new(module, "emit", helper_type, span);
    CG_TEST_ASSERT(runner, helper_type != NULL && helper_var != NULL);
    cg_ir_expr_t *callee = cg_ir_expr_var_ref(module, helper_var, span);
    cg_ir_expr_t *call_args[1] = {count_ref};
    cg_ir_expr_t *call_expr = cg_ir_expr_call(module, callee, call_args, 1, span);
    CG_TEST_ASSERT(runner, call_expr != NULL && call_expr->type == int_type);

    cg_ir_stmt_t *expr_stmt = cg_ir_stmt_expr(module, call_expr, span);
    cg_ir_stmt_t *ret_stmt = cg_ir_stmt_return(module, local_ref, span);
    CG_TEST_ASSERT(runner, decl_stmt != NULL && assign_stmt != NULL && expr_stmt != NULL &&
                               ret_stmt != NULL);

    cg_ir_stmt_t *body_stmts[4] = {decl_stmt, assign_stmt, expr_stmt, ret_stmt};
    cg_ir_stmt_t *body = cg_ir_stmt_block(module, body_stmts, 4, span);
    CG_TEST_ASSERT(runner, body != NULL);
    CG_TEST_ASSERT(runner, cg_ir_function_set_body(function, body));

    cg_ir_expr_t *deref_expr = cg_ir_expr_deref(module, buffer_ref, span);
    CG_TEST_ASSERT(runner, deref_expr != NULL && deref_expr->type->kind == CG_IR_TYPE_INTEGER);

    cg_ir_module_free(module);
    return 0;
}

static int test_module_globals(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);
    CG_TEST_ASSERT_EQ_INT(runner, 0, (int)cg_ir_module_global_count(module));
    CG_TEST_ASSERT(runner, cg_ir_module_global_at(module, 0) == NULL);
    CG_TEST_ASSERT_EQ_INT(runner, 0, (int)cg_ir_module_global_count(NULL));
    CG_TEST_ASSERT(runner, cg_ir_module_global_at(NULL, 0) == NULL);
    CG_TEST_ASSERT(runner, !cg_ir_module_add_global(module, NULL));
    CG_TEST_ASSERT(runner, !cg_ir_module_add_global(NULL, NULL));

    cg_ir_span_t span = {0};
    const cg_ir_type_t *int_type = cg_ir_type_integer(module, 32, true);
    const cg_ir_type_t *ptr_type = cg_ir_type_pointer(module, int_type);
    CG_TEST_ASSERT(runner, int_type != NULL && ptr_type != NULL);
    cg_ir_variable_t *counter = cg_ir_variable_new(module, "counter", int_type, span);
    cg_ir_variable_t *buffer = cg_ir_variable_new(module, "buffer", ptr_type, span);
    CG_TEST_ASSERT(runner, counter != NULL && buffer != NULL);
    CG_TEST_ASSERT(runner, cg_ir_module_add_global(module, counter));
    CG_TEST_ASSERT(runner, cg_ir_module_add_global(module, buffer));
    CG_TEST_ASSERT_EQ_INT(runner, 2, (int)cg_ir_module_global_count(module));
    CG_TEST_ASSERT(runner, cg_ir_module_global_at(module, 0) == counter);
    CG_TEST_ASSERT(runner, cg_ir_module_global_at(module, 1) == buffer);
    CG_TEST_ASSERT(runner, cg_ir_module_global_at(module, 2) == NULL);
    const cg_ir_variable_t *first = cg_ir_module_global_at(module, 0);
    CG_TEST_ASSERT(runner,
                   first != NULL && first->name != NULL && strcmp(first->name, "counter") == 0);
    CG_TEST_ASSERT(runner, cg_ir_module_function_count(module) == 0);

    cg_ir_module_free(module);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};
    CG_TEST_RUN(&runner, test_module_lifecycle);
    CG_TEST_RUN(&runner, test_module_globals);
    CG_TEST_RUN(&runner, test_string_interning);
    CG_TEST_RUN(&runner, test_primitive_types);
    CG_TEST_RUN(&runner, test_pointer_and_array_types);
    CG_TEST_RUN(&runner, test_composite_and_function_types);
    CG_TEST_RUN(&runner, test_constant_expressions);
    CG_TEST_RUN(&runner, test_pointer_operation_expressions);
    CG_TEST_RUN(&runner, test_field_and_cast_expressions);
    CG_TEST_RUN(&runner, test_arithmetic_and_call_expressions);
    CG_TEST_RUN(&runner, test_unknown_nodes);
    CG_TEST_RUN(&runner, test_stmt_empty_and_block);
    CG_TEST_RUN(&runner, test_stmt_decl_and_assign);
    CG_TEST_RUN(&runner, test_stmt_expr_and_return);
    CG_TEST_RUN(&runner, test_stmt_if);
    CG_TEST_RUN(&runner, test_stmt_loops);
    CG_TEST_RUN(&runner, test_stmt_jump_and_label);
    CG_TEST_RUN(&runner, test_stmt_switch);
    CG_TEST_RUN(&runner, test_variable_initializer);
    CG_TEST_RUN(&runner, test_function_construction);
    CG_TEST_RUN(&runner, test_span_defaults);
    CG_TEST_RUN(&runner, test_full_function_build_and_teardown);
    // NOLINTEND(readability-function-cognitive-complexity)

    (void)fprintf(stdout, "unit_ir: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}