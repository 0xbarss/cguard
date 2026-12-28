#include "cguard/frontend.h"
#include "cguard/project.h"
#include "test_harness.h"

#include <stdio.h>
#include <string.h>

static const cg_ast_symbol_t *find_symbol(const cg_frontend_unit_t *unit, const char *name,
                                          cg_symbol_kind_t kind) {
    for (size_t idx = 0; idx < unit->symbol_count; ++idx) {
        if (unit->symbols[idx].kind == kind && unit->symbols[idx].name != NULL &&
            strcmp(unit->symbols[idx].name, name) == 0) {
            return &unit->symbols[idx];
        }
    }
    return NULL;
}

typedef struct expected_symbol {
    const char *name;
    cg_symbol_kind_t kind;
    bool is_pointer;
    int line;
    const char *type_substr;
} expected_symbol_t;

static int check_expected_symbol(cg_test_runner_t *runner, const cg_frontend_unit_t *unit,
                                 const expected_symbol_t *exp) {
    const cg_ast_symbol_t *sym = find_symbol(unit, exp->name, exp->kind);
    CG_TEST_ASSERT(runner, sym != NULL);
    CG_TEST_ASSERT_EQ_INT(runner, exp->is_pointer ? 1 : 0, sym->is_pointer ? 1 : 0);
    CG_TEST_ASSERT_EQ_INT(runner, exp->line, (int)sym->location.line);
    CG_TEST_ASSERT_STR_CONTAINS(runner, sym->type_name, exp->type_substr);
    CG_TEST_ASSERT_STR_CONTAINS(runner, sym->location.file, "frontend_valid.c");
    return 0;
}

static int check_valid_symbols(cg_test_runner_t *runner, const cg_frontend_unit_t *unit) {
    static const expected_symbol_t expected[] = {
        {"global_count", CG_SYMBOL_VARIABLE, false, 1, "int"},
        {"sum_ptr", CG_SYMBOL_FUNCTION, false, 3, "int"},
        {"values", CG_SYMBOL_PARAMETER, true, 3, "const int *"},
        {"count", CG_SYMBOL_PARAMETER, false, 3, "int"},
        {"total", CG_SYMBOL_VARIABLE, false, 4, "int"},
        {"idx", CG_SYMBOL_VARIABLE, false, 8, "int"},
    };
    size_t count = sizeof(expected) / sizeof(expected[0]);
    for (size_t idx = 0; idx < count; ++idx) {
        if (check_expected_symbol(runner, unit, &expected[idx]) != 0) {
            return 1;
        }
    }
    return 0;
}

static int test_frontend_valid_fixture(cg_test_runner_t *runner) {
    char fixture_path[512];
    (void)snprintf(fixture_path, sizeof(fixture_path), "%s/frontend_valid.c",
                   CGUARD_TEST_FIXTURES_DIR);

    const char *args[] = {
        "cc", "-std=c17", "-Wall", "-Wextra", "-c", "-o", "frontend_valid.o", fixture_path,
    };
    cg_translation_unit_t trans_unit = {
        .file = fixture_path,
        .directory = NULL,
        .arguments = (char **)args,
        .argument_count = sizeof(args) / sizeof(args[0]),
    };

    cg_frontend_unit_t unit;
    cg_frontend_unit_init(&unit);
    char err_buf[256] = {0};

    CG_TEST_ASSERT(runner, cg_frontend_parse_unit(&trans_unit, &unit, err_buf, sizeof(err_buf)));
    CG_TEST_ASSERT(runner, !unit.has_errors);
    CG_TEST_ASSERT_EQ_INT(runner, 0, (int)unit.diagnostic_count);

    int sym_status = check_valid_symbols(runner, &unit);
    cg_frontend_unit_free(&unit);
    return sym_status;
}

static const cg_diagnostic_t *find_first_error_diag(const cg_frontend_unit_t *unit) {
    for (size_t idx = 0; idx < unit->diagnostic_count; ++idx) {
        if (unit->diagnostics[idx].severity == CG_DIAG_ERROR ||
            unit->diagnostics[idx].severity == CG_DIAG_FATAL) {
            return &unit->diagnostics[idx];
        }
    }
    return NULL;
}

static int test_frontend_error_fixture(cg_test_runner_t *runner) {
    char fixture_path[512];
    (void)snprintf(fixture_path, sizeof(fixture_path), "%s/frontend_error.c",
                   CGUARD_TEST_FIXTURES_DIR);

    cg_translation_unit_t trans_unit = {
        .file = fixture_path,
        .directory = NULL,
        .arguments = NULL,
        .argument_count = 0,
    };

    cg_frontend_unit_t unit;
    cg_frontend_unit_init(&unit);
    char err_buf[256] = {0};

    CG_TEST_ASSERT(runner, cg_frontend_parse_unit(&trans_unit, &unit, err_buf, sizeof(err_buf)));
    CG_TEST_ASSERT(runner, unit.has_errors);
    CG_TEST_ASSERT(runner, unit.diagnostic_count >= 1);

    const cg_diagnostic_t *err_diag = find_first_error_diag(&unit);
    CG_TEST_ASSERT(runner, err_diag != NULL);
    CG_TEST_ASSERT(runner, err_diag->message != NULL);
    CG_TEST_ASSERT(runner, err_diag->message[0] != '\0');
    CG_TEST_ASSERT(runner, err_diag->location.line > 0);

    cg_frontend_unit_free(&unit);
    return 0;
}

static int test_frontend_invalid_inputs(cg_test_runner_t *runner) {
    cg_frontend_unit_t unit;
    cg_frontend_unit_init(&unit);
    char err_buf[256] = {0};

    CG_TEST_ASSERT(runner, !cg_frontend_parse_unit(NULL, &unit, err_buf, sizeof(err_buf)));
    CG_TEST_ASSERT(runner, err_buf[0] != '\0');

    char missing_path[512];
    (void)snprintf(missing_path, sizeof(missing_path), "%s/does_not_exist_12345.c",
                   CGUARD_TEST_FIXTURES_DIR);
    cg_translation_unit_t trans_unit = {
        .file = missing_path,
        .directory = NULL,
        .arguments = NULL,
        .argument_count = 0,
    };

    err_buf[0] = '\0';
    CG_TEST_ASSERT(runner, !cg_frontend_parse_unit(&trans_unit, &unit, err_buf, sizeof(err_buf)));
    CG_TEST_ASSERT(runner, err_buf[0] != '\0');

    cg_frontend_unit_free(&unit);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};
    CG_TEST_RUN(&runner, test_frontend_valid_fixture);
    CG_TEST_RUN(&runner, test_frontend_error_fixture);
    CG_TEST_RUN(&runner, test_frontend_invalid_inputs);
    (void)fprintf(stdout, "unit_frontend: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}
