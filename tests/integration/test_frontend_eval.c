#include "../unit/test_harness.h"
#include "cguard/frontend.h"
#include "cguard/ir.h"
#include "cguard/project.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef struct expected_eval_sym {
    const char *name;
    cg_symbol_kind_t kind;
    bool is_pointer;
    unsigned int line;
    const char *type_substr;
    const char *file_substr;
} expected_eval_sym_t;

static const cg_ast_symbol_t *find_eval_symbol(const cg_frontend_unit_t *unit, const char *name,
                                               cg_symbol_kind_t kind) {
    for (size_t idx = 0; idx < unit->symbol_count; ++idx) {
        const cg_ast_symbol_t *sym = &unit->symbols[idx];
        if (sym->kind == kind && sym->name != NULL && strcmp(sym->name, name) == 0) {
            return sym;
        }
    }
    return NULL;
}

static int verify_single_symbol(cg_test_runner_t *runner, const cg_frontend_unit_t *unit,
                                const expected_eval_sym_t *exp) {
    const cg_ast_symbol_t *sym = find_eval_symbol(unit, exp->name, exp->kind);
    CG_TEST_ASSERT(runner, sym != NULL);
    CG_TEST_ASSERT_EQ_INT(runner, exp->is_pointer ? 1 : 0, sym->is_pointer ? 1 : 0);
    CG_TEST_ASSERT_EQ_INT(runner, (int)exp->line, (int)sym->location.line);
    CG_TEST_ASSERT_STR_CONTAINS(runner, sym->type_name, exp->type_substr);
    CG_TEST_ASSERT_STR_CONTAINS(runner, sym->location.file, exp->file_substr);
    return 0;
}

static int verify_eval_symbols(cg_test_runner_t *runner, const cg_frontend_unit_t *unit,
                               const expected_eval_sym_t *expected, size_t count) {
    for (size_t idx = 0; idx < count; ++idx) {
        if (verify_single_symbol(runner, unit, &expected[idx]) != 0) {
            return 1;
        }
    }
    return 0;
}

static int parse_fixture_with_args(cg_test_runner_t *runner, const char *fixture_name,
                                   const char *const *args, size_t arg_count,
                                   cg_frontend_unit_t *out_unit) {
    char fixture_path[512];
    (void)snprintf(fixture_path, sizeof(fixture_path), "%s/%s", CGUARD_TEST_FIXTURES_DIR,
                   fixture_name);

    cg_translation_unit_t trans_unit = {
        .file = fixture_path,
        .directory = NULL,
        .arguments = (char **)args,
        .argument_count = arg_count,
    };

    char err_buf[256] = {0};
    CG_TEST_ASSERT(runner, cg_frontend_parse_unit(&trans_unit, out_unit, err_buf, sizeof(err_buf)));
    if (out_unit->has_errors || out_unit->diagnostic_count > 0) {
        for (size_t idx = 0; idx < out_unit->diagnostic_count; ++idx) {
            (void)fprintf(stderr, "diag[%zu]: %s\n", idx, out_unit->diagnostics[idx].message);
        }
    }
    CG_TEST_ASSERT(runner, !out_unit->has_errors);
    CG_TEST_ASSERT_EQ_INT(runner, 0, (int)out_unit->diagnostic_count);
    return 0;
}

static int test_eval_macros_enabled(cg_test_runner_t *runner) {
    static const expected_eval_sym_t expected[] = {
        {"extra_fn", CG_SYMBOL_FUNCTION, false, 20, "int", "eval_macros.c"},
        {"macro_user", CG_SYMBOL_FUNCTION, false, 25, "int", "eval_macros.c"},
        {"buf", CG_SYMBOL_VARIABLE, true, 26, "char *", "eval_macros.c"},
        {"tmp_swap", CG_SYMBOL_VARIABLE, true, 27, "void *", "eval_macros.c"},
        {"got", CG_SYMBOL_VARIABLE, false, 29, "int", "eval_macros.c"},
        {"int_get", CG_SYMBOL_FUNCTION, false, 17, "int", "eval_macros.c"},
    };
    const char *args[] = {"cc", "-std=c17", "-DENABLE_EXTRA=1", "-c", "eval_macros.c"};

    cg_frontend_unit_t unit;
    cg_frontend_unit_init(&unit);
    if (parse_fixture_with_args(runner, "eval_macros.c", args, sizeof(args) / sizeof(args[0]),
                                &unit) != 0) {
        cg_frontend_unit_free(&unit);
        return 1;
    }

    int status =
        verify_eval_symbols(runner, &unit, expected, sizeof(expected) / sizeof(expected[0]));
    cg_frontend_unit_free(&unit);
    return status;
}

static int test_eval_macros_disabled(cg_test_runner_t *runner) {
    const char *args[] = {"cc", "-std=c17", "-c", "eval_macros.c"};

    cg_frontend_unit_t unit;
    cg_frontend_unit_init(&unit);
    if (parse_fixture_with_args(runner, "eval_macros.c", args, sizeof(args) / sizeof(args[0]),
                                &unit) != 0) {
        cg_frontend_unit_free(&unit);
        return 1;
    }

    const cg_ast_symbol_t *missing = find_eval_symbol(&unit, "extra_fn", CG_SYMBOL_FUNCTION);
    const cg_ast_symbol_t *present = find_eval_symbol(&unit, "macro_user", CG_SYMBOL_FUNCTION);
    CG_TEST_ASSERT(runner, missing == NULL);
    CG_TEST_ASSERT(runner, present != NULL);
    cg_frontend_unit_free(&unit);
    return 0;
}

static int test_eval_complex_types(cg_test_runner_t *runner) {
    /*
     * Note: typedef-wrapped function pointer `cg_cmp_fn` has CXType_Typedef rather than
     * CXType_Pointer without canonicalization, whereas direct `int (*direct_cb)(int)` has
     * CXType_Pointer. This observed libclang behavior is documented in docs/frontend.md.
     */
    static const expected_eval_sym_t expected[] = {
        {"node_next", CG_SYMBOL_FUNCTION, false, 20, "cg_node_t *", "eval_complex.c"},
        {"node", CG_SYMBOL_PARAMETER, true, 20, "const cg_node_t *", "eval_complex.c"},
        {"eval_compare_nodes", CG_SYMBOL_FUNCTION, false, 24, "int", "eval_complex.c"},
        {"first", CG_SYMBOL_PARAMETER, true, 24, "const cg_node_t *", "eval_complex.c"},
        {"cmp", CG_SYMBOL_PARAMETER, false, 24, "cg_cmp_fn", "eval_complex.c"},
        {"direct_cb", CG_SYMBOL_PARAMETER, true, 25, "int (*)(int)", "eval_complex.c"},
        {"nxt", CG_SYMBOL_VARIABLE, true, 29, "const cg_node_t *", "eval_complex.c"},
    };
    const char *args[] = {"cc", "-std=c17", "-Wall", "-Wextra", "-c", "eval_complex.c"};

    cg_frontend_unit_t unit;
    cg_frontend_unit_init(&unit);
    if (parse_fixture_with_args(runner, "eval_complex.c", args, sizeof(args) / sizeof(args[0]),
                                &unit) != 0) {
        cg_frontend_unit_free(&unit);
        return 1;
    }

    int status =
        verify_eval_symbols(runner, &unit, expected, sizeof(expected) / sizeof(expected[0]));
    cg_frontend_unit_free(&unit);
    return status;
}

static int write_eval_compile_commands(const char *json_path, const char *proj_dir) {
    FILE *out_file = fopen(json_path, "w");
    if (out_file == NULL) {
        return 1;
    }
    (void)fprintf(out_file,
                  "[\n"
                  "  {\n"
                  "    \"directory\": \"%s\",\n"
                  "    \"file\": \"src/main.c\",\n"
                  "    \"arguments\": [\"cc\", \"-std=c17\", \"-Iinclude\", "
                  "\"-DEVAL_MACRO_VAL=42\", \"-c\", \"src/main.c\"]\n"
                  "  },\n"
                  "  {\n"
                  "    \"directory\": \"%s\",\n"
                  "    \"file\": \"src/worker.c\",\n"
                  "    \"arguments\": [\"cc\", \"-std=c17\", \"-Iinclude\", "
                  "\"-DEVAL_MACRO_VAL=42\", \"-c\", \"src/worker.c\"]\n"
                  "  }\n"
                  "]\n",
                  proj_dir, proj_dir);
    (void)fclose(out_file);
    return 0;
}

static int check_project_unit_symbols(const cg_frontend_unit_t *unit, const char *file_path) {
    /* Header declarations must not leak into main-file symbols. */
    if (strstr(file_path, "main.c") != NULL) {
        bool has_main = find_eval_symbol(unit, "eval_run_main", CG_SYMBOL_FUNCTION) != NULL;
        bool has_worker = find_eval_symbol(unit, "eval_worker_score", CG_SYMBOL_FUNCTION) != NULL;
        return (has_main && !has_worker) ? 0 : 1;
    }
    bool has_worker = find_eval_symbol(unit, "eval_worker_score", CG_SYMBOL_FUNCTION) != NULL;
    bool has_item = find_eval_symbol(unit, "item", CG_SYMBOL_PARAMETER) != NULL;
    return (has_worker && has_item) ? 0 : 1;
}

static int check_project_unit(cg_test_runner_t *runner, const cg_translation_unit_t *trans_unit) {
    cg_frontend_unit_t unit;
    cg_frontend_unit_init(&unit);
    char err_buf[256] = {0};

    bool parsed = cg_frontend_parse_unit(trans_unit, &unit, err_buf, sizeof(err_buf));
    int status = 1;
    if (parsed && !unit.has_errors && unit.diagnostic_count == 0U) {
        status = check_project_unit_symbols(&unit, trans_unit->file);
    }

    cg_frontend_unit_free(&unit);
    CG_TEST_ASSERT_EQ_INT(runner, 0, status);
    return 0;
}

static int test_eval_compile_commands_project(cg_test_runner_t *runner) {
    char proj_dir[512];
    char json_path[512];
    (void)snprintf(proj_dir, sizeof(proj_dir), "%s/eval_project", CGUARD_TEST_FIXTURES_DIR);
    (void)snprintf(json_path, sizeof(json_path), "%s/eval_compile_commands.json",
                   CGUARD_TEST_BINARY_DIR);

    CG_TEST_ASSERT_EQ_INT(runner, 0, write_eval_compile_commands(json_path, proj_dir));

    cg_project_t project;
    cg_project_init(&project);
    char err_buf[256] = {0};
    CG_TEST_ASSERT(runner,
                   cg_project_discover(proj_dir, json_path, &project, err_buf, sizeof(err_buf)));
    CG_TEST_ASSERT_EQ_INT(runner, 2, (int)project.unit_count);

    for (size_t idx = 0; idx < project.unit_count; ++idx) {
        if (check_project_unit(runner, &project.units[idx]) != 0) {
            cg_project_free(&project);
            (void)remove(json_path);
            return 1;
        }
    }

    cg_project_free(&project);
    (void)remove(json_path);
    return 0;
}

static cg_ir_function_t *find_eval_ir_function(cg_ir_module_t *module, const char *name) {
    for (size_t idx = 0; idx < cg_ir_module_function_count(module); idx++) {
        cg_ir_function_t *function = cg_ir_module_function_at(module, idx);
        if (function != NULL && function->name != NULL && strcmp(function->name, name) == 0) {
            return function;
        }
    }
    return NULL;
}

/*
 * The self-referential `struct cg_node` must lower to a struct whose `next`
 * pointer resolves to an unknown pointee instead of recursing forever.
 */
static int check_node_type_cycle_guard(cg_test_runner_t *runner, const cg_ir_type_t *node_type) {
    CG_TEST_ASSERT(runner, node_type != NULL && node_type->kind == CG_IR_TYPE_POINTER);
    CG_TEST_ASSERT(runner, node_type != NULL && node_type->child != NULL &&
                               node_type->child->kind == CG_IR_TYPE_STRUCT);
    CG_TEST_ASSERT(runner, node_type != NULL && node_type->child != NULL &&
                               node_type->child->field_count == 3);
    if (node_type == NULL || node_type->child == NULL || node_type->child->field_count != 3) {
        return 0;
    }
    const cg_ir_type_t *next_type = node_type->child->fields[0].type;
    CG_TEST_ASSERT(runner, next_type != NULL && next_type->kind == CG_IR_TYPE_POINTER);
    CG_TEST_ASSERT(runner, next_type != NULL && next_type->child != NULL &&
                               next_type->child->kind == CG_IR_TYPE_UNKNOWN);
    return 0;
}

static int check_eval_complex_node_next(cg_test_runner_t *runner, cg_ir_module_t *module) {
    cg_ir_function_t *node_next = find_eval_ir_function(module, "node_next");
    CG_TEST_ASSERT(runner, node_next != NULL);
    CG_TEST_ASSERT(runner, node_next != NULL && node_next->is_definition);
    CG_TEST_ASSERT(runner, node_next != NULL && node_next->param_count == 1);
    if (node_next == NULL || node_next->param_count != 1) {
        return 0;
    }
    return check_node_type_cycle_guard(runner, node_next->params[0]->type);
}

/*
 * Lowers eval_complex.c (typedef-wrapped pointers, a self-referential struct,
 * an embedded union, and function-pointer parameters) end to end.
 */
static int test_eval_complex_lowering(cg_test_runner_t *runner) {
    const char *args[] = {"cc", "-std=c17", "-c", "eval_complex.c"};

    cg_frontend_unit_t unit;
    cg_frontend_unit_init(&unit);
    if (parse_fixture_with_args(runner, "eval_complex.c", args, sizeof(args) / sizeof(args[0]),
                                &unit) != 0) {
        cg_frontend_unit_free(&unit);
        return 1;
    }

    cg_ir_module_t *module = cg_ir_module_new();
    char err_buf[256] = {0};
    bool lowered =
        module != NULL && cg_frontend_lower_unit(&unit, module, err_buf, sizeof(err_buf));
    CG_TEST_ASSERT(runner, lowered);
    CG_TEST_ASSERT(runner, lowered && cg_ir_module_function_count(module) == 2);
    if (!lowered || cg_ir_module_function_count(module) != 2) {
        cg_ir_module_free(module);
        cg_frontend_unit_free(&unit);
        return 1;
    }

    int status = check_eval_complex_node_next(runner, module);
    CG_TEST_ASSERT(runner, find_eval_ir_function(module, "eval_compare_nodes") != NULL);

    cg_ir_module_free(module);
    cg_frontend_unit_free(&unit);
    return status;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};

    CG_TEST_RUN(&runner, test_eval_macros_enabled);
    CG_TEST_RUN(&runner, test_eval_macros_disabled);
    CG_TEST_RUN(&runner, test_eval_complex_types);
    CG_TEST_RUN(&runner, test_eval_complex_lowering);
    CG_TEST_RUN(&runner, test_eval_compile_commands_project);

    (void)printf("frontend_eval integration tests: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}
