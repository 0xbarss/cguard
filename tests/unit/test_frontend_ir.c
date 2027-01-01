#include "cguard/frontend.h"
#include "cguard/ir.h"
#include "cguard/project.h"
#include "test_harness.h"

#include <stdio.h>
#include <string.h>

/*
 * End-to-end lowering tests: libclang parses tests/fixtures/frontend_ir_sample.c,
 * the frontend AST is lowered into a fresh IR module, and the resulting IR is
 * checked for construct mapping and source-location fidelity. Every test frees
 * both the unit and the module so ASan/UBSan leak checks stay meaningful.
 */

/*
 * Test bodies are flat, assert-dense sequences by design. Each CG_TEST_ASSERT
 * and CG_TEST_RUN expansion adds control flow that dominates the
 * cognitive-complexity metric without reflecting real branching logic, so the
 * check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

typedef struct ir_test_env {
    cg_frontend_unit_t unit;
    cg_ir_module_t *module;
} ir_test_env_t;

static int setup_ir_env_named(cg_test_runner_t *runner, ir_test_env_t *env,
                              const char *fixture_name) {
    char fixture_path[512];
    (void)snprintf(fixture_path, sizeof(fixture_path), "%s/%s", CGUARD_TEST_FIXTURES_DIR,
                   fixture_name);

    const char *args[] = {
        "cc", "-std=c17", "-Wall", "-Wextra", "-c", "-o", "frontend_sample.o", fixture_path,
    };
    cg_translation_unit_t trans_unit = {
        .file = fixture_path,
        .directory = NULL,
        .arguments = (char **)args,
        .argument_count = sizeof(args) / sizeof(args[0]),
    };

    cg_frontend_unit_init(&env->unit);
    char err_buf[256] = {0};
    CG_TEST_ASSERT(runner,
                   cg_frontend_parse_unit(&trans_unit, &env->unit, err_buf, sizeof(err_buf)));
    CG_TEST_ASSERT(runner, !env->unit.has_errors);
    CG_TEST_ASSERT_EQ_INT(runner, 0, (int)env->unit.diagnostic_count);

    env->module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, env->module != NULL);
    CG_TEST_ASSERT(runner,
                   cg_frontend_lower_unit(&env->unit, env->module, err_buf, sizeof(err_buf)));
    return 0;
}

static int setup_ir_env(cg_test_runner_t *runner, ir_test_env_t *env) {
    return setup_ir_env_named(runner, env, "frontend_ir_sample.c");
}

static void teardown_ir_env(ir_test_env_t *env) {
    cg_ir_module_free(env->module);
    env->module = NULL;
    cg_frontend_unit_free(&env->unit);
}

static cg_ir_function_t *find_function(cg_ir_module_t *module, const char *name) {
    for (size_t idx = 0; idx < cg_ir_module_function_count(module); idx++) {
        cg_ir_function_t *function = cg_ir_module_function_at(module, idx);
        if (function != NULL && function->name != NULL && strcmp(function->name, name) == 0) {
            return function;
        }
    }
    return NULL;
}

static bool type_is_integer(const cg_ir_type_t *type, unsigned int width_bits, bool is_signed) {
    return type != NULL && type->kind == CG_IR_TYPE_INTEGER && type->width_bits == width_bits &&
           type->is_signed == is_signed;
}

static int test_lower_fixture_overview(cg_test_runner_t *runner) {
    ir_test_env_t env;
    if (setup_ir_env(runner, &env) != 0) {
        return 1;
    }

    static const char *expected_names[] = {
        "clamp_value", "sum_buffers", "make_account", "release_account",
        "switch_demo", "goto_demo",   "while_demo",   "unsupported_demo",
    };
    CG_TEST_ASSERT_EQ_INT(runner, 8, (int)cg_ir_module_function_count(env.module));
    CG_TEST_ASSERT_EQ_INT(runner, 8, sizeof(expected_names) / sizeof(expected_names[0]));
    for (size_t idx = 0; idx < cg_ir_module_function_count(env.module); idx++) {
        cg_ir_function_t *function = cg_ir_module_function_at(env.module, idx);
        CG_TEST_ASSERT(runner, function != NULL);
        CG_TEST_ASSERT(runner, function->name != NULL);
        if (function == NULL || function->name == NULL) {
            break;
        }
        CG_TEST_ASSERT(runner, strcmp(function->name, expected_names[idx]) == 0);
        CG_TEST_ASSERT(runner, function->is_definition);
        CG_TEST_ASSERT(runner, function->body != NULL);
        CG_TEST_ASSERT(runner,
                       function->type != NULL && function->type->kind == CG_IR_TYPE_FUNCTION);
    }

    cg_ir_function_t *clamp = find_function(env.module, "clamp_value");
    CG_TEST_ASSERT(runner, clamp != NULL);
    CG_TEST_ASSERT(runner, clamp != NULL && clamp->span.begin.line == 9);
    CG_TEST_ASSERT(runner, clamp != NULL && clamp->span.begin.file != NULL &&
                               strstr(clamp->span.begin.file, "frontend_ir_sample.c") != NULL);
    cg_ir_function_t *unsupported = find_function(env.module, "unsupported_demo");
    CG_TEST_ASSERT(runner, unsupported != NULL && unsupported->span.begin.line == 83);

    teardown_ir_env(&env);
    return 0;
}

static int test_lower_globals(cg_test_runner_t *runner) {
    ir_test_env_t env;
    if (setup_ir_env_named(runner, &env, "frontend_globals_sample.c") != 0) {
        return 1;
    }

    CG_TEST_ASSERT_EQ_INT(runner, 3, (int)cg_ir_module_function_count(env.module));
    CG_TEST_ASSERT_EQ_INT(runner, 2, (int)cg_ir_module_global_count(env.module));
    const cg_ir_variable_t *counter = cg_ir_module_global_at(env.module, 0);
    const cg_ir_variable_t *buffer = cg_ir_module_global_at(env.module, 1);
    CG_TEST_ASSERT(runner, counter != NULL && counter->name != NULL &&
                               strcmp(counter->name, "shared_counter") == 0);
    CG_TEST_ASSERT(runner, buffer != NULL && buffer->name != NULL &&
                               strcmp(buffer->name, "shared_buffer") == 0);
    CG_TEST_ASSERT(runner, counter != NULL && counter->type != NULL &&
                               counter->type->kind == CG_IR_TYPE_INTEGER);
    CG_TEST_ASSERT(runner, buffer != NULL && buffer->type != NULL &&
                               buffer->type->kind == CG_IR_TYPE_POINTER);

    /* In-body references resolve to the global, not to unknown. */
    cg_ir_function_t *bump = find_function(env.module, "bump_counter");
    CG_TEST_ASSERT(runner, bump != NULL && bump->body != NULL &&
                               bump->body->kind == CG_IR_STMT_BLOCK &&
                               bump->body->as.block.count == 2);
    if (bump != NULL && bump->body != NULL && bump->body->as.block.count == 2) {
        cg_ir_stmt_t *assign = bump->body->as.block.stmts[0];
        CG_TEST_ASSERT(runner, assign->kind == CG_IR_STMT_ASSIGN &&
                                   assign->as.assign.target != NULL &&
                                   assign->as.assign.target->kind == CG_IR_EXPR_VAR_REF &&
                                   assign->as.assign.target->as.var == counter);
        cg_ir_stmt_t *ret = bump->body->as.block.stmts[1];
        CG_TEST_ASSERT(runner, ret->kind == CG_IR_STMT_RETURN && ret->as.ret.value != NULL &&
                                   ret->as.ret.value->kind == CG_IR_EXPR_VAR_REF &&
                                   ret->as.ret.value->as.var == counter);
    }

    /* A local shadows a global of the same name. */
    cg_ir_function_t *shadow = find_function(env.module, "shadow_counter");
    CG_TEST_ASSERT(runner, shadow != NULL && shadow->body != NULL &&
                               shadow->body->kind == CG_IR_STMT_BLOCK &&
                               shadow->body->as.block.count == 2);
    if (shadow != NULL && shadow->body != NULL && shadow->body->as.block.count == 2) {
        cg_ir_stmt_t *decl = shadow->body->as.block.stmts[0];
        cg_ir_stmt_t *ret = shadow->body->as.block.stmts[1];
        CG_TEST_ASSERT(runner, decl->kind == CG_IR_STMT_DECL && decl->as.decl.variable != NULL &&
                                   decl->as.decl.variable != counter);
        CG_TEST_ASSERT(runner, ret->kind == CG_IR_STMT_RETURN && ret->as.ret.value != NULL &&
                                   ret->as.ret.value->kind == CG_IR_EXPR_VAR_REF &&
                                   ret->as.ret.value->as.var != counter &&
                                   ret->as.ret.value->as.var == decl->as.decl.variable);
    }

    /* A store into the global targets the global variable. */
    cg_ir_function_t *store = find_function(env.module, "store_buffer");
    CG_TEST_ASSERT(runner, store != NULL && store->body != NULL &&
                               store->body->kind == CG_IR_STMT_BLOCK &&
                               store->body->as.block.count == 1);
    if (store != NULL && store->body != NULL && store->body->as.block.count == 1) {
        cg_ir_stmt_t *assign = store->body->as.block.stmts[0];
        CG_TEST_ASSERT(runner, assign->kind == CG_IR_STMT_ASSIGN &&
                                   assign->as.assign.target != NULL &&
                                   assign->as.assign.target->kind == CG_IR_EXPR_VAR_REF &&
                                   assign->as.assign.target->as.var == buffer);
    }

    teardown_ir_env(&env);
    return 0;
}

static int test_lower_clamp_value(cg_test_runner_t *runner) {
    ir_test_env_t env;
    if (setup_ir_env(runner, &env) != 0) {
        return 1;
    }

    cg_ir_function_t *function = find_function(env.module, "clamp_value");
    CG_TEST_ASSERT(runner, function != NULL);
    if (function == NULL) {
        teardown_ir_env(&env);
        return 1;
    }

    CG_TEST_ASSERT_EQ_INT(runner, 3, (int)function->param_count);
    static const char *param_names[] = {"value", "low", "high"};
    for (size_t idx = 0; idx < function->param_count; idx++) {
        CG_TEST_ASSERT(runner, function->params[idx] != NULL);
        CG_TEST_ASSERT(runner, function->params[idx] != NULL &&
                                   strcmp(function->params[idx]->name, param_names[idx]) == 0);
        CG_TEST_ASSERT(runner, function->params[idx] != NULL &&
                                   type_is_integer(function->params[idx]->type, 32, true));
    }

    cg_ir_stmt_t *body = function->body;
    CG_TEST_ASSERT(runner, body != NULL && body->kind == CG_IR_STMT_BLOCK);
    CG_TEST_ASSERT(runner, body != NULL && body->as.block.count == 3);
    if (body == NULL || body->as.block.count != 3) {
        teardown_ir_env(&env);
        return 1;
    }

    cg_ir_stmt_t *first_if = body->as.block.stmts[0];
    CG_TEST_ASSERT(runner, first_if->kind == CG_IR_STMT_IF);
    CG_TEST_ASSERT(runner, first_if->as.if_stmt.cond != NULL &&
                               first_if->as.if_stmt.cond->kind == CG_IR_EXPR_BINARY);
    CG_TEST_ASSERT(runner, first_if->as.if_stmt.cond->as.binary.op == CG_IR_BINOP_LT);
    CG_TEST_ASSERT(runner, first_if->as.if_stmt.cond->type != NULL &&
                               first_if->as.if_stmt.cond->type->kind == CG_IR_TYPE_BOOL);
    cg_ir_expr_t *cond_lhs = first_if->as.if_stmt.cond->as.binary.lhs;
    cg_ir_expr_t *cond_rhs = first_if->as.if_stmt.cond->as.binary.rhs;
    CG_TEST_ASSERT(runner, cond_lhs->kind == CG_IR_EXPR_VAR_REF && cond_lhs->as.var != NULL &&
                               strcmp(cond_lhs->as.var->name, "value") == 0);
    CG_TEST_ASSERT(runner, cond_rhs->kind == CG_IR_EXPR_VAR_REF && cond_rhs->as.var != NULL &&
                               strcmp(cond_rhs->as.var->name, "low") == 0);
    CG_TEST_ASSERT(runner, first_if->as.if_stmt.then_branch != NULL &&
                               first_if->as.if_stmt.then_branch->kind == CG_IR_STMT_BLOCK);
    cg_ir_stmt_t *then_body = first_if->as.if_stmt.then_branch;
    CG_TEST_ASSERT(runner, then_body->as.block.count == 1);
    cg_ir_stmt_t *then_ret = then_body->as.block.stmts[0];
    CG_TEST_ASSERT(runner, then_ret->kind == CG_IR_STMT_RETURN);
    CG_TEST_ASSERT(runner, then_ret->as.ret.value != NULL &&
                               then_ret->as.ret.value->kind == CG_IR_EXPR_VAR_REF &&
                               strcmp(then_ret->as.ret.value->as.var->name, "low") == 0);
    CG_TEST_ASSERT(runner, first_if->as.if_stmt.else_branch == NULL);

    cg_ir_stmt_t *last_ret = body->as.block.stmts[2];
    CG_TEST_ASSERT(runner, last_ret->kind == CG_IR_STMT_RETURN);
    CG_TEST_ASSERT(runner, last_ret->as.ret.value != NULL &&
                               last_ret->as.ret.value->kind == CG_IR_EXPR_VAR_REF &&
                               strcmp(last_ret->as.ret.value->as.var->name, "value") == 0);

    teardown_ir_env(&env);
    return 0;
}

static int test_lower_sum_buffers(cg_test_runner_t *runner) {
    ir_test_env_t env;
    if (setup_ir_env(runner, &env) != 0) {
        return 1;
    }

    cg_ir_function_t *function = find_function(env.module, "sum_buffers");
    CG_TEST_ASSERT(runner, function != NULL);
    if (function == NULL) {
        teardown_ir_env(&env);
        return 1;
    }
    CG_TEST_ASSERT_EQ_INT(runner, 2, (int)function->param_count);
    CG_TEST_ASSERT(runner, function->params[0]->type != NULL &&
                               function->params[0]->type->kind == CG_IR_TYPE_POINTER);
    CG_TEST_ASSERT(runner, function->params[0]->type->child != NULL &&
                               type_is_integer(function->params[0]->type->child, 32, true));

    cg_ir_stmt_t *body = function->body;
    CG_TEST_ASSERT(runner, body != NULL && body->kind == CG_IR_STMT_BLOCK);
    CG_TEST_ASSERT(runner, body != NULL && body->as.block.count == 3);
    if (body == NULL || body->as.block.count != 3) {
        teardown_ir_env(&env);
        return 1;
    }

    cg_ir_stmt_t *total_decl = body->as.block.stmts[0];
    CG_TEST_ASSERT(runner, total_decl->kind == CG_IR_STMT_DECL);
    CG_TEST_ASSERT(runner, total_decl->as.decl.variable != NULL &&
                               strcmp(total_decl->as.decl.variable->name, "total") == 0);
    CG_TEST_ASSERT(runner,
                   total_decl->as.decl.variable->initializer != NULL &&
                       total_decl->as.decl.variable->initializer->kind == CG_IR_EXPR_CONST_INT &&
                       total_decl->as.decl.variable->initializer->as.const_int == 0);

    cg_ir_stmt_t *for_stmt = body->as.block.stmts[1];
    CG_TEST_ASSERT(runner, for_stmt->kind == CG_IR_STMT_FOR);
    CG_TEST_ASSERT(runner,
                   for_stmt->as.for_stmt.init != NULL &&
                       for_stmt->as.for_stmt.init->kind == CG_IR_STMT_DECL &&
                       strcmp(for_stmt->as.for_stmt.init->as.decl.variable->name, "idx") == 0);
    CG_TEST_ASSERT(runner, for_stmt->as.for_stmt.cond != NULL &&
                               for_stmt->as.for_stmt.cond->kind == CG_IR_EXPR_BINARY &&
                               for_stmt->as.for_stmt.cond->as.binary.op == CG_IR_BINOP_LT);

    /* `++idx` must survive as an assignment step, not an unknown node. */
    cg_ir_stmt_t *step = for_stmt->as.for_stmt.step;
    CG_TEST_ASSERT(runner, step != NULL && step->kind == CG_IR_STMT_ASSIGN);
    CG_TEST_ASSERT(runner, step->as.assign.target != NULL &&
                               step->as.assign.target->kind == CG_IR_EXPR_VAR_REF &&
                               strcmp(step->as.assign.target->as.var->name, "idx") == 0);
    CG_TEST_ASSERT(runner, step->as.assign.value != NULL &&
                               step->as.assign.value->kind == CG_IR_EXPR_BINARY &&
                               step->as.assign.value->as.binary.op == CG_IR_BINOP_ADD);

    cg_ir_stmt_t *loop_body = for_stmt->as.for_stmt.body;
    CG_TEST_ASSERT(runner, loop_body != NULL && loop_body->kind == CG_IR_STMT_BLOCK &&
                               loop_body->as.block.count == 1);
    cg_ir_stmt_t *loop_assign = loop_body->as.block.stmts[0];
    CG_TEST_ASSERT(runner, loop_assign->kind == CG_IR_STMT_ASSIGN);
    CG_TEST_ASSERT(runner, loop_assign->as.assign.value != NULL &&
                               loop_assign->as.assign.value->kind == CG_IR_EXPR_BINARY &&
                               loop_assign->as.assign.value->as.binary.op == CG_IR_BINOP_ADD);
    cg_ir_expr_t *sum_rhs = loop_assign->as.assign.value->as.binary.rhs;
    CG_TEST_ASSERT(runner, sum_rhs != NULL && sum_rhs->kind == CG_IR_EXPR_INDEX);
    CG_TEST_ASSERT(runner, sum_rhs->as.index.base != NULL &&
                               sum_rhs->as.index.base->kind == CG_IR_EXPR_VAR_REF &&
                               strcmp(sum_rhs->as.index.base->as.var->name, "values") == 0);
    CG_TEST_ASSERT(runner, sum_rhs->as.index.index != NULL &&
                               sum_rhs->as.index.index->kind == CG_IR_EXPR_VAR_REF);
    CG_TEST_ASSERT(runner, sum_rhs->type != NULL && type_is_integer(sum_rhs->type, 32, true));

    CG_TEST_ASSERT(runner, body->as.block.stmts[2]->kind == CG_IR_STMT_RETURN);

    /* Source spans: for header on line 21, body assignment on line 22. */
    CG_TEST_ASSERT(runner, for_stmt->span.begin.line == 21);
    CG_TEST_ASSERT(runner, loop_assign->span.begin.line == 22);

    teardown_ir_env(&env);
    return 0;
}

static int test_lower_make_account(cg_test_runner_t *runner) {
    ir_test_env_t env;
    if (setup_ir_env(runner, &env) != 0) {
        return 1;
    }

    cg_ir_function_t *function = find_function(env.module, "make_account");
    CG_TEST_ASSERT(runner, function != NULL);
    if (function == NULL) {
        teardown_ir_env(&env);
        return 1;
    }

    cg_ir_stmt_t *body = function->body;
    CG_TEST_ASSERT(runner, body != NULL && body->kind == CG_IR_STMT_BLOCK);
    CG_TEST_ASSERT(runner, body != NULL && body->as.block.count == 6);
    if (body == NULL || body->as.block.count != 6) {
        teardown_ir_env(&env);
        return 1;
    }

    /* struct account *account = (struct account *)malloc(sizeof(struct account)); */
    cg_ir_stmt_t *account_decl = body->as.block.stmts[0];
    CG_TEST_ASSERT(runner, account_decl->kind == CG_IR_STMT_DECL);
    const cg_ir_variable_t *account = account_decl->as.decl.variable;
    CG_TEST_ASSERT(runner, account != NULL && strcmp(account->name, "account") == 0);
    CG_TEST_ASSERT(runner, account != NULL && account->type != NULL &&
                               account->type->kind == CG_IR_TYPE_POINTER);
    CG_TEST_ASSERT(runner, account != NULL && account->type != NULL &&
                               account->type->child != NULL &&
                               account->type->child->kind == CG_IR_TYPE_STRUCT);
    CG_TEST_ASSERT(runner, account != NULL && account->type != NULL &&
                               account->type->child != NULL &&
                               account->type->child->field_count == 3);
    if (account == NULL || account->type == NULL || account->type->child == NULL) {
        teardown_ir_env(&env);
        return 1;
    }
    const cg_ir_type_t *account_struct = account->type->child;
    CG_TEST_ASSERT(runner, strcmp(account_struct->fields[0].name, "id") == 0 &&
                               type_is_integer(account_struct->fields[0].type, 32, true));
    CG_TEST_ASSERT(runner, strcmp(account_struct->fields[1].name, "balance") == 0 &&
                               account_struct->fields[1].type->kind == CG_IR_TYPE_FLOAT &&
                               account_struct->fields[1].type->width_bits == 64);
    CG_TEST_ASSERT(runner, strcmp(account_struct->fields[2].name, "owner") == 0 &&
                               account_struct->fields[2].type->kind == CG_IR_TYPE_POINTER);

    cg_ir_expr_t *init = account->initializer;
    CG_TEST_ASSERT(runner, init != NULL && init->kind == CG_IR_EXPR_CAST);
    CG_TEST_ASSERT(runner, init->as.cast.target != NULL &&
                               init->as.cast.target->kind == CG_IR_TYPE_POINTER);
    CG_TEST_ASSERT(runner, init->as.cast.target->child == account_struct);
    cg_ir_expr_t *malloc_call = init->as.cast.operand;
    CG_TEST_ASSERT(runner, malloc_call != NULL && malloc_call->kind == CG_IR_EXPR_CALL);
    CG_TEST_ASSERT(runner,
                   malloc_call->as.call.callee != NULL &&
                       malloc_call->as.call.callee->kind == CG_IR_EXPR_FUNC_REF &&
                       strcmp(malloc_call->as.call.callee->as.func_ref.func_name, "malloc") == 0);
    CG_TEST_ASSERT(runner, malloc_call->as.call.callee->type->kind == CG_IR_TYPE_UNKNOWN);
    CG_TEST_ASSERT_EQ_INT(runner, 1, (int)malloc_call->as.call.arg_count);
    CG_TEST_ASSERT(runner, malloc_call->as.call.args[0]->kind == CG_IR_EXPR_UNKNOWN);

    /* account == NULL: the NULL macro expands through a void* cast, and the
     * comparison inserts a void* -> struct account* conversion. */
    cg_ir_stmt_t *null_if = body->as.block.stmts[1];
    CG_TEST_ASSERT(runner, null_if->kind == CG_IR_STMT_IF);
    cg_ir_expr_t *null_cond = null_if->as.if_stmt.cond;
    CG_TEST_ASSERT(runner, null_cond != NULL && null_cond->kind == CG_IR_EXPR_BINARY &&
                               null_cond->as.binary.op == CG_IR_BINOP_EQ);
    cg_ir_expr_t *null_rhs = null_cond->as.binary.rhs;
    CG_TEST_ASSERT(runner, null_rhs != NULL && null_rhs->kind == CG_IR_EXPR_CAST);
    CG_TEST_ASSERT(runner, null_rhs->as.cast.target != NULL &&
                               null_rhs->as.cast.target->kind == CG_IR_TYPE_POINTER);
    cg_ir_expr_t *null_inner = null_rhs->as.cast.operand;
    CG_TEST_ASSERT(runner, null_inner != NULL && null_inner->kind == CG_IR_EXPR_CAST);
    CG_TEST_ASSERT(runner, null_inner->as.cast.target != NULL &&
                               null_inner->as.cast.target->kind == CG_IR_TYPE_POINTER &&
                               null_inner->as.cast.target->child != NULL &&
                               null_inner->as.cast.target->child->kind == CG_IR_TYPE_VOID);
    CG_TEST_ASSERT(runner, null_inner->as.cast.operand != NULL &&
                               null_inner->as.cast.operand->kind == CG_IR_EXPR_CONST_INT &&
                               null_inner->as.cast.operand->as.const_int == 0);

    /* account->id = id; account->balance = 0.0; account->owner = owner; */
    static const size_t expected_field_indexes[] = {0, 1, 2};
    for (size_t idx = 0; idx < 3; idx++) {
        cg_ir_stmt_t *field_assign = body->as.block.stmts[2 + idx];
        CG_TEST_ASSERT(runner, field_assign->kind == CG_IR_STMT_ASSIGN);
        CG_TEST_ASSERT(runner, field_assign->as.assign.target != NULL &&
                                   field_assign->as.assign.target->kind == CG_IR_EXPR_FIELD);
        CG_TEST_ASSERT(runner, field_assign->as.assign.target->as.field.field_index ==
                                   expected_field_indexes[idx]);
        /* `account->id` dereferences the pointer before the field access. */
        CG_TEST_ASSERT(runner,
                       field_assign->as.assign.target->as.field.base->kind == CG_IR_EXPR_DEREF);
        CG_TEST_ASSERT(runner,
                       field_assign->as.assign.target->as.field.base->as.operand != NULL &&
                           field_assign->as.assign.target->as.field.base->as.operand->kind ==
                               CG_IR_EXPR_VAR_REF &&
                           field_assign->as.assign.target->as.field.base->as.operand->as.var ==
                               account);
    }
    CG_TEST_ASSERT(runner,
                   body->as.block.stmts[3]->as.assign.value->kind == CG_IR_EXPR_CONST_FLOAT);
    CG_TEST_ASSERT(runner, body->as.block.stmts[5]->kind == CG_IR_STMT_RETURN);

    teardown_ir_env(&env);
    return 0;
}

static int test_lower_switch_demo(cg_test_runner_t *runner) {
    ir_test_env_t env;
    if (setup_ir_env(runner, &env) != 0) {
        return 1;
    }

    cg_ir_function_t *function = find_function(env.module, "switch_demo");
    CG_TEST_ASSERT(runner, function != NULL);
    if (function == NULL) {
        teardown_ir_env(&env);
        return 1;
    }

    cg_ir_stmt_t *body = function->body;
    CG_TEST_ASSERT(runner, body != NULL && body->as.block.count == 3);
    cg_ir_stmt_t *switch_stmt = body->as.block.stmts[1];
    CG_TEST_ASSERT(runner, switch_stmt != NULL && switch_stmt->kind == CG_IR_STMT_SWITCH);
    CG_TEST_ASSERT(runner, switch_stmt->as.switch_stmt.cond != NULL &&
                               switch_stmt->as.switch_stmt.cond->kind == CG_IR_EXPR_VAR_REF);
    CG_TEST_ASSERT_EQ_INT(runner, 3, (int)switch_stmt->as.switch_stmt.case_count);
    if (switch_stmt->as.switch_stmt.case_count != 3) {
        teardown_ir_env(&env);
        return 1;
    }

    cg_ir_case_t *case_one = &switch_stmt->as.switch_stmt.cases[0];
    CG_TEST_ASSERT_EQ_INT(runner, 1, (int)case_one->value_count);
    CG_TEST_ASSERT(runner, case_one->values[0] != NULL &&
                               case_one->values[0]->kind == CG_IR_EXPR_CONST_INT &&
                               case_one->values[0]->as.const_int == 1);
    CG_TEST_ASSERT(runner, case_one->stmt != NULL && case_one->stmt->kind == CG_IR_STMT_BLOCK &&
                               case_one->stmt->as.block.count == 2);
    CG_TEST_ASSERT(runner, case_one->stmt->as.block.stmts[0]->kind == CG_IR_STMT_ASSIGN);
    CG_TEST_ASSERT(runner, case_one->stmt->as.block.stmts[1]->kind == CG_IR_STMT_BREAK);

    /* `case 2: case 3:` fall-through labels merge into one IR case. */
    cg_ir_case_t *case_fallthrough = &switch_stmt->as.switch_stmt.cases[1];
    CG_TEST_ASSERT_EQ_INT(runner, 2, (int)case_fallthrough->value_count);
    CG_TEST_ASSERT(runner, case_fallthrough->values[0]->as.const_int == 2 &&
                               case_fallthrough->values[1]->as.const_int == 3);
    CG_TEST_ASSERT(runner, case_fallthrough->stmt->as.block.count == 2);

    /* default: no values, statements still attached. */
    cg_ir_case_t *case_default = &switch_stmt->as.switch_stmt.cases[2];
    CG_TEST_ASSERT_EQ_INT(runner, 0, (int)case_default->value_count);
    CG_TEST_ASSERT(runner, case_default->stmt != NULL && case_default->stmt->as.block.count == 2);
    CG_TEST_ASSERT(runner, case_default->stmt->as.block.stmts[0]->kind == CG_IR_STMT_ASSIGN);

    teardown_ir_env(&env);
    return 0;
}

static int test_lower_goto_demo(cg_test_runner_t *runner) {
    ir_test_env_t env;
    if (setup_ir_env(runner, &env) != 0) {
        return 1;
    }

    cg_ir_function_t *function = find_function(env.module, "goto_demo");
    CG_TEST_ASSERT(runner, function != NULL);
    if (function == NULL) {
        teardown_ir_env(&env);
        return 1;
    }

    cg_ir_stmt_t *body = function->body;
    CG_TEST_ASSERT(runner, body != NULL && body->as.block.count == 4);
    if (body == NULL || body->as.block.count != 4) {
        teardown_ir_env(&env);
        return 1;
    }

    cg_ir_stmt_t *guard_if = body->as.block.stmts[1];
    CG_TEST_ASSERT(runner, guard_if->kind == CG_IR_STMT_IF);
    CG_TEST_ASSERT(runner, guard_if->as.if_stmt.then_branch != NULL &&
                               guard_if->as.if_stmt.then_branch->as.block.count == 1);
    cg_ir_stmt_t *goto_stmt = guard_if->as.if_stmt.then_branch->as.block.stmts[0];
    CG_TEST_ASSERT(runner, goto_stmt->kind == CG_IR_STMT_GOTO);
    CG_TEST_ASSERT(runner, strcmp(goto_stmt->as.goto_stmt.label, "bail") == 0);
    CG_TEST_ASSERT(runner, goto_stmt->span.begin.line == 65);

    cg_ir_stmt_t *assign_stmt = body->as.block.stmts[2];
    CG_TEST_ASSERT(runner, assign_stmt->kind == CG_IR_STMT_ASSIGN);

    /* The labeled statement flattens into a block: [LABEL, return]. */
    cg_ir_stmt_t *label_block = body->as.block.stmts[3];
    CG_TEST_ASSERT(runner, label_block->kind == CG_IR_STMT_BLOCK);
    CG_TEST_ASSERT(runner, label_block->as.block.count == 2);
    CG_TEST_ASSERT(runner, label_block->as.block.stmts[0]->kind == CG_IR_STMT_LABEL);
    CG_TEST_ASSERT(runner,
                   strcmp(label_block->as.block.stmts[0]->as.label_stmt.label, "bail") == 0);
    CG_TEST_ASSERT(runner, label_block->as.block.stmts[0]->span.begin.line == 68);
    CG_TEST_ASSERT(runner, label_block->as.block.stmts[1]->kind == CG_IR_STMT_RETURN);

    teardown_ir_env(&env);
    return 0;
}

static int test_lower_while_demo(cg_test_runner_t *runner) {
    ir_test_env_t env;
    if (setup_ir_env(runner, &env) != 0) {
        return 1;
    }

    cg_ir_function_t *function = find_function(env.module, "while_demo");
    CG_TEST_ASSERT(runner, function != NULL);
    if (function == NULL) {
        teardown_ir_env(&env);
        return 1;
    }

    cg_ir_stmt_t *body = function->body;
    CG_TEST_ASSERT(runner, body != NULL && body->as.block.count == 6);
    if (body == NULL || body->as.block.count != 6) {
        teardown_ir_env(&env);
        return 1;
    }

    /* const char *tag = "ready"; */
    cg_ir_stmt_t *tag_decl = body->as.block.stmts[0];
    CG_TEST_ASSERT(runner, tag_decl->kind == CG_IR_STMT_DECL);
    cg_ir_expr_t *tag_init = tag_decl->as.decl.variable->initializer;
    CG_TEST_ASSERT(runner, tag_init != NULL && tag_init->kind == CG_IR_EXPR_CONST_STRING);
    CG_TEST_ASSERT(runner, strcmp(tag_init->as.const_string, "ready") == 0);
    CG_TEST_ASSERT(runner, tag_init->type != NULL && tag_init->type->kind == CG_IR_TYPE_ARRAY);
    CG_TEST_ASSERT(runner, tag_init->type->array_length == 6);
    CG_TEST_ASSERT(runner, tag_init->type->child != NULL &&
                               type_is_integer(tag_init->type->child, 8, true));
    CG_TEST_ASSERT(runner, tag_decl->span.begin.line == 73);

    /* while (count < 3) { count += 1; } */
    cg_ir_stmt_t *while_stmt = body->as.block.stmts[2];
    CG_TEST_ASSERT(runner, while_stmt->kind == CG_IR_STMT_WHILE);
    CG_TEST_ASSERT(runner, while_stmt->as.while_stmt.cond != NULL &&
                               while_stmt->as.while_stmt.cond->kind == CG_IR_EXPR_BINARY &&
                               while_stmt->as.while_stmt.cond->as.binary.op == CG_IR_BINOP_LT);
    CG_TEST_ASSERT(runner, while_stmt->span.begin.line == 75);
    cg_ir_stmt_t *while_body = while_stmt->as.while_stmt.body;
    CG_TEST_ASSERT(runner, while_body->as.block.count == 1);
    cg_ir_stmt_t *count_assign = while_body->as.block.stmts[0];
    CG_TEST_ASSERT(runner, count_assign->kind == CG_IR_STMT_ASSIGN);
    CG_TEST_ASSERT(runner, count_assign->as.assign.value != NULL &&
                               count_assign->as.assign.value->kind == CG_IR_EXPR_BINARY &&
                               count_assign->as.assign.value->as.binary.op == CG_IR_BINOP_ADD);

    /* (void)tag; becomes an explicit cast expression statement. */
    cg_ir_stmt_t *void_cast = body->as.block.stmts[3];
    CG_TEST_ASSERT(runner, void_cast->kind == CG_IR_STMT_EXPR);
    CG_TEST_ASSERT(runner, void_cast->as.expr_stmt.expr != NULL &&
                               void_cast->as.expr_stmt.expr->kind == CG_IR_EXPR_CAST);
    CG_TEST_ASSERT(runner,
                   void_cast->as.expr_stmt.expr->as.cast.target != NULL &&
                       void_cast->as.expr_stmt.expr->as.cast.target->kind == CG_IR_TYPE_VOID);

    teardown_ir_env(&env);
    return 0;
}

static int test_lower_unsupported_demo(cg_test_runner_t *runner) {
    ir_test_env_t env;
    if (setup_ir_env(runner, &env) != 0) {
        return 1;
    }

    cg_ir_function_t *function = find_function(env.module, "unsupported_demo");
    CG_TEST_ASSERT(runner, function != NULL);
    if (function == NULL) {
        teardown_ir_env(&env);
        return 1;
    }

    cg_ir_stmt_t *body = function->body;
    CG_TEST_ASSERT(runner, body != NULL && body->as.block.count == 4);
    if (body == NULL || body->as.block.count != 4) {
        teardown_ir_env(&env);
        return 1;
    }

    /* do { ... } while (0); has no IR counterpart and stays explicitly unknown. */
    cg_ir_stmt_t *do_stmt = body->as.block.stmts[1];
    CG_TEST_ASSERT(runner, do_stmt->kind == CG_IR_STMT_UNKNOWN);
    CG_TEST_ASSERT(runner, do_stmt->span.begin.line == 85);

    /* total = flag ? total : 0; — the ternary value stays explicitly unknown. */
    cg_ir_stmt_t *ternary_assign = body->as.block.stmts[2];
    CG_TEST_ASSERT(runner, ternary_assign->kind == CG_IR_STMT_ASSIGN);
    CG_TEST_ASSERT(runner, ternary_assign->as.assign.value != NULL &&
                               ternary_assign->as.assign.value->kind == CG_IR_EXPR_UNKNOWN);
    CG_TEST_ASSERT(runner, ternary_assign->as.assign.value->type != NULL &&
                               ternary_assign->as.assign.value->type->kind == CG_IR_TYPE_UNKNOWN);
    CG_TEST_ASSERT(runner, ternary_assign->as.assign.value->span.begin.line == 88);

    teardown_ir_env(&env);
    return 0;
}

static int test_lower_invalid_inputs(cg_test_runner_t *runner) {
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);
    cg_frontend_unit_t unit;
    cg_frontend_unit_init(&unit);

    char err_buf[256] = {0};
    CG_TEST_ASSERT(runner, !cg_frontend_lower_unit(NULL, module, err_buf, sizeof(err_buf)));
    CG_TEST_ASSERT(runner, err_buf[0] != '\0');

    err_buf[0] = '\0';
    CG_TEST_ASSERT(runner, !cg_frontend_lower_unit(&unit, NULL, err_buf, sizeof(err_buf)));
    CG_TEST_ASSERT(runner, err_buf[0] != '\0');

    cg_frontend_unit_free(&unit);
    cg_ir_module_free(module);
    return 0;
}

static int test_lower_empty_unit(cg_test_runner_t *runner) {
    cg_frontend_unit_t unit;
    cg_frontend_unit_init(&unit);
    cg_ir_module_t *module = cg_ir_module_new();
    CG_TEST_ASSERT(runner, module != NULL);

    char err_buf[256] = {0};
    CG_TEST_ASSERT(runner, cg_frontend_lower_unit(&unit, module, err_buf, sizeof(err_buf)));
    CG_TEST_ASSERT_EQ_INT(runner, 0, (int)cg_ir_module_function_count(module));

    cg_ir_module_free(module);
    cg_frontend_unit_free(&unit);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};
    CG_TEST_RUN(&runner, test_lower_fixture_overview);
    CG_TEST_RUN(&runner, test_lower_globals);
    CG_TEST_RUN(&runner, test_lower_clamp_value);
    CG_TEST_RUN(&runner, test_lower_sum_buffers);
    CG_TEST_RUN(&runner, test_lower_make_account);
    CG_TEST_RUN(&runner, test_lower_switch_demo);
    CG_TEST_RUN(&runner, test_lower_goto_demo);
    CG_TEST_RUN(&runner, test_lower_while_demo);
    CG_TEST_RUN(&runner, test_lower_unsupported_demo);
    CG_TEST_RUN(&runner, test_lower_invalid_inputs);
    CG_TEST_RUN(&runner, test_lower_empty_unit);
    (void)fprintf(stdout, "unit_frontend_ir: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}

// NOLINTEND(readability-function-cognitive-complexity)
