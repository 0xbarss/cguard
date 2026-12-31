#include "test_harness.h"

#include "cguard/contracts.h"

#include <stddef.h>
#include <stdio.h>

/*
 * Built-in contract model tests: the standard-library lookups pin the
 * ownership facts the analyses act upon — the allocation primitives return
 * owned, free consumes its parameter, the library models (strdup, fopen,
 * fclose, memcpy, memmove) carry their documented behavior, and every name
 * without a model stays unresolved.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

static int test_unknown_lookup(cg_test_runner_t *runner) {
    CG_TEST_ASSERT(runner, cg_contract_find_builtin(NULL) == NULL);
    CG_TEST_ASSERT(runner, cg_contract_find_builtin("") == NULL);
    CG_TEST_ASSERT(runner, cg_contract_find_builtin("not_a_model") == NULL);
    CG_TEST_ASSERT(runner, cg_contract_find_builtin("Malloc") == NULL);
    return 0;
}

static int test_allocation_primitives(cg_test_runner_t *runner) {
    const char *const names[] = {"malloc", "calloc", "realloc"};
    for (size_t idx = 0; idx < sizeof(names) / sizeof(names[0]); idx++) {
        const cg_contract_t *contract = cg_contract_find_builtin(names[idx]);
        CG_TEST_ASSERT(runner, contract != NULL);
        if (contract == NULL) {
            return 1;
        }
        CG_TEST_ASSERT(runner, contract->has_return);
        CG_TEST_ASSERT(runner, contract->return_behavior == CG_CONTRACT_RETURN_OWNED);
        CG_TEST_ASSERT(runner, contract->parameter_count == 0);
    }
    return 0;
}

static int test_release_primitive(cg_test_runner_t *runner) {
    const cg_contract_t *contract = cg_contract_find_builtin("free");
    CG_TEST_ASSERT(runner, contract != NULL);
    if (contract == NULL) {
        return 1;
    }
    CG_TEST_ASSERT(runner, !contract->has_return);
    CG_TEST_ASSERT(runner, contract->parameter_count == 1);
    CG_TEST_ASSERT(runner, contract->parameters[0].index == 0);
    CG_TEST_ASSERT(runner, contract->parameters[0].behavior == CG_CONTRACT_PARAM_CONSUME);
    return 0;
}

static int test_library_allocators(cg_test_runner_t *runner) {
    const cg_contract_t *strdup_contract = cg_contract_find_builtin("strdup");
    CG_TEST_ASSERT(runner, strdup_contract != NULL);
    if (strdup_contract == NULL) {
        return 1;
    }
    CG_TEST_ASSERT(runner, strdup_contract->has_return);
    CG_TEST_ASSERT(runner, strdup_contract->return_behavior == CG_CONTRACT_RETURN_OWNED);
    CG_TEST_ASSERT(runner, strdup_contract->parameter_count == 1);
    CG_TEST_ASSERT(runner, strdup_contract->parameters[0].index == 0);
    CG_TEST_ASSERT(runner, strdup_contract->parameters[0].behavior == CG_CONTRACT_PARAM_BORROW);

    const cg_contract_t *fopen_contract = cg_contract_find_builtin("fopen");
    CG_TEST_ASSERT(runner, fopen_contract != NULL);
    if (fopen_contract == NULL) {
        return 1;
    }
    CG_TEST_ASSERT(runner, fopen_contract->has_return);
    CG_TEST_ASSERT(runner, fopen_contract->return_behavior == CG_CONTRACT_RETURN_OWNED);
    return 0;
}

static int test_library_releaser(cg_test_runner_t *runner) {
    const cg_contract_t *contract = cg_contract_find_builtin("fclose");
    CG_TEST_ASSERT(runner, contract != NULL);
    if (contract == NULL) {
        return 1;
    }
    CG_TEST_ASSERT(runner, contract->parameter_count == 1);
    CG_TEST_ASSERT(runner, contract->parameters[0].index == 0);
    CG_TEST_ASSERT(runner, contract->parameters[0].behavior == CG_CONTRACT_PARAM_CONSUME);
    return 0;
}

static int test_borrow_models(cg_test_runner_t *runner) {
    const char *const names[] = {"memcpy", "memmove"};
    for (size_t idx = 0; idx < sizeof(names) / sizeof(names[0]); idx++) {
        const cg_contract_t *contract = cg_contract_find_builtin(names[idx]);
        CG_TEST_ASSERT(runner, contract != NULL);
        if (contract == NULL) {
            return 1;
        }
        CG_TEST_ASSERT(runner, !contract->has_return);
        CG_TEST_ASSERT(runner, contract->parameter_count == 2);
        CG_TEST_ASSERT(runner, contract->parameters[0].index == 0);
        CG_TEST_ASSERT(runner, contract->parameters[0].behavior == CG_CONTRACT_PARAM_BORROW);
        CG_TEST_ASSERT(runner, contract->parameters[1].index == 1);
        CG_TEST_ASSERT(runner, contract->parameters[1].behavior == CG_CONTRACT_PARAM_BORROW);
    }
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};

    CG_TEST_RUN(&runner, test_unknown_lookup);
    CG_TEST_RUN(&runner, test_allocation_primitives);
    CG_TEST_RUN(&runner, test_release_primitive);
    CG_TEST_RUN(&runner, test_library_allocators);
    CG_TEST_RUN(&runner, test_library_releaser);
    CG_TEST_RUN(&runner, test_borrow_models);

    (void)printf("unit_contracts: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}
// NOLINTEND(readability-function-cognitive-complexity)
