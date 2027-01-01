#include "test_harness.h"

#include "cguard/config.h"
#include "cguard/contracts.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Built-in contract model tests: the standard-library lookups pin the
 * ownership facts the analyses act upon — the allocation primitives return
 * owned, free consumes its parameter, the library models (strdup, strndup,
 * aligned_alloc, fopen, fclose, memcpy, memmove) carry their documented
 * behavior, and every name without a model stays unresolved.
 *
 * The registry tests pin the user-contract overlay: a NULL or empty registry
 * consults the built-in models alone, a user contract is found by its exact
 * name, a user contract replaces the built-in model of the same name, the
 * registry owns its copies so the configuration document can be freed first,
 * and allocator families beyond the built-ins (arenas, pools) are modeled
 * through the registry.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

/* Builds a registry from a configuration document; the document is freed
 * before the registry is returned (the registry owns its copies). */
static cg_contract_registry_t *registry_from_text(const char *text) {
    cg_config_t *config = cg_config_parse_string(text, NULL, NULL);
    if (config == NULL) {
        return NULL;
    }
    cg_contract_registry_t *registry = cg_contract_registry_from_config(config);
    cg_config_free(config);
    return registry;
}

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

    const cg_contract_t *strndup_contract = cg_contract_find_builtin("strndup");
    CG_TEST_ASSERT(runner, strndup_contract != NULL);
    if (strndup_contract == NULL) {
        return 1;
    }
    CG_TEST_ASSERT(runner, strndup_contract->has_return);
    CG_TEST_ASSERT(runner, strndup_contract->return_behavior == CG_CONTRACT_RETURN_OWNED);
    CG_TEST_ASSERT(runner, strndup_contract->parameter_count == 1);
    CG_TEST_ASSERT(runner, strndup_contract->parameters[0].index == 0);
    CG_TEST_ASSERT(runner, strndup_contract->parameters[0].behavior == CG_CONTRACT_PARAM_BORROW);

    const cg_contract_t *aligned_contract = cg_contract_find_builtin("aligned_alloc");
    CG_TEST_ASSERT(runner, aligned_contract != NULL);
    if (aligned_contract == NULL) {
        return 1;
    }
    CG_TEST_ASSERT(runner, aligned_contract->has_return);
    CG_TEST_ASSERT(runner, aligned_contract->return_behavior == CG_CONTRACT_RETURN_OWNED);
    CG_TEST_ASSERT(runner, aligned_contract->parameter_count == 0);

    const cg_contract_t *fopen_contract = cg_contract_find_builtin("fopen");
    CG_TEST_ASSERT(runner, fopen_contract != NULL);
    if (fopen_contract == NULL) {
        return 1;
    }
    CG_TEST_ASSERT(runner, fopen_contract->has_return);
    CG_TEST_ASSERT(runner, fopen_contract->return_behavior == CG_CONTRACT_RETURN_OWNED);
    return 0;
}

/* Allocator families beyond the built-ins (arenas, pools) are user-contract
 * territory: the registry models them like any library model. */
static int test_registry_allocator_family(cg_test_runner_t *runner) {
    cg_contract_registry_t *registry =
        registry_from_text("[functions.arena_alloc]\n"
                           "return = \"owned\"\n"
                           "\n"
                           "[functions.pool_release]\n"
                           "parameters = [{ index = 0, behavior = \"consume\" }]\n");
    CG_TEST_ASSERT(runner, registry != NULL);
    if (registry == NULL) {
        return 1;
    }
    const cg_contract_t *arena = cg_contract_find(registry, "arena_alloc");
    CG_TEST_ASSERT(runner, arena != NULL && arena->has_return);
    CG_TEST_ASSERT(runner, arena != NULL && arena->return_behavior == CG_CONTRACT_RETURN_OWNED);
    const cg_contract_t *pool = cg_contract_find(registry, "pool_release");
    CG_TEST_ASSERT(runner, pool != NULL && pool->parameter_count == 1);
    CG_TEST_ASSERT(runner,
                   pool != NULL && pool->parameters[0].behavior == CG_CONTRACT_PARAM_CONSUME);
    /* Family names are not built-ins: without the registry they stay
     * unresolved. */
    CG_TEST_ASSERT(runner, cg_contract_find_builtin("arena_alloc") == NULL);
    CG_TEST_ASSERT(runner, cg_contract_find_builtin("pool_release") == NULL);
    cg_contract_registry_free(registry);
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

/* --- User-contract registry --- */

static int test_registry_null_and_empty(cg_test_runner_t *runner) {
    /* A NULL registry consults the built-in models alone. */
    CG_TEST_ASSERT(runner, cg_contract_find(NULL, "malloc") == cg_contract_find_builtin("malloc"));
    CG_TEST_ASSERT(runner, cg_contract_find(NULL, "my_alloc") == NULL);
    /* An empty registry (no function entries) behaves the same. */
    cg_contract_registry_t *empty = registry_from_text("# no functions\n");
    CG_TEST_ASSERT(runner, empty != NULL);
    CG_TEST_ASSERT(runner, empty->count == 0);
    CG_TEST_ASSERT(runner, cg_contract_find(empty, "malloc") == cg_contract_find_builtin("malloc"));
    CG_TEST_ASSERT(runner, cg_contract_find(empty, "my_alloc") == NULL);
    cg_contract_registry_free(empty);
    /* Freeing a NULL registry is ignored. */
    cg_contract_registry_free(NULL);
    return 0;
}

static int test_registry_user_contract(cg_test_runner_t *runner) {
    cg_contract_registry_t *registry =
        registry_from_text("[functions.my_alloc]\nreturn = \"owned\"\n");
    CG_TEST_ASSERT(runner, registry != NULL);
    CG_TEST_ASSERT(runner, registry->count == 1);
    const cg_contract_t *contract = cg_contract_find(registry, "my_alloc");
    CG_TEST_ASSERT(runner, contract != NULL);
    if (contract == NULL) {
        cg_contract_registry_free(registry);
        return 1;
    }
    CG_TEST_ASSERT(runner, strcmp(contract->name, "my_alloc") == 0);
    CG_TEST_ASSERT(runner, contract->has_return);
    CG_TEST_ASSERT(runner, contract->return_behavior == CG_CONTRACT_RETURN_OWNED);
    /* A name the registry does not cover falls through to the built-ins. */
    CG_TEST_ASSERT(runner,
                   cg_contract_find(registry, "malloc") == cg_contract_find_builtin("malloc"));
    /* Unknown and NULL names resolve to nothing. */
    CG_TEST_ASSERT(runner, cg_contract_find(registry, "unknown") == NULL);
    CG_TEST_ASSERT(runner, cg_contract_find(registry, NULL) == NULL);
    cg_contract_registry_free(registry);
    return 0;
}

static int test_registry_user_overrides_builtin(cg_test_runner_t *runner) {
    /* A user contract for a built-in name replaces the built-in model. */
    cg_contract_registry_t *registry =
        registry_from_text("[functions.malloc]\nreturn = \"borrowed\"\n");
    CG_TEST_ASSERT(runner, registry != NULL);
    const cg_contract_t *contract = cg_contract_find(registry, "malloc");
    CG_TEST_ASSERT(runner, contract != NULL);
    if (contract == NULL) {
        cg_contract_registry_free(registry);
        return 1;
    }
    CG_TEST_ASSERT(runner, contract->has_return);
    CG_TEST_ASSERT(runner, contract->return_behavior == CG_CONTRACT_RETURN_BORROWED);
    /* The built-in table itself is unchanged by the registry. */
    CG_TEST_ASSERT(runner,
                   cg_contract_find_builtin("malloc")->return_behavior == CG_CONTRACT_RETURN_OWNED);
    cg_contract_registry_free(registry);
    return 0;
}

static int test_registry_outlives_document(cg_test_runner_t *runner) {
    /* The registry owns its copies: the document can be freed first. */
    cg_config_t *config = cg_config_parse_string(
        "[functions.my_free]\nparameters = [\n{ index = 0, behavior = \"consume\" }\n]\n", NULL,
        NULL);
    CG_TEST_ASSERT(runner, config != NULL);
    cg_contract_registry_t *registry = cg_contract_registry_from_config(config);
    CG_TEST_ASSERT(runner, registry != NULL);
    cg_config_free(config);
    const cg_contract_t *contract = cg_contract_find(registry, "my_free");
    CG_TEST_ASSERT(runner, contract != NULL);
    if (contract == NULL) {
        cg_contract_registry_free(registry);
        return 1;
    }
    CG_TEST_ASSERT(runner, contract->parameter_count == 1);
    CG_TEST_ASSERT(runner, contract->parameters[0].index == 0);
    CG_TEST_ASSERT(runner, contract->parameters[0].behavior == CG_CONTRACT_PARAM_CONSUME);
    cg_contract_registry_free(registry);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};

    CG_TEST_RUN(&runner, test_unknown_lookup);
    CG_TEST_RUN(&runner, test_allocation_primitives);
    CG_TEST_RUN(&runner, test_release_primitive);
    CG_TEST_RUN(&runner, test_library_allocators);
    CG_TEST_RUN(&runner, test_registry_allocator_family);
    CG_TEST_RUN(&runner, test_library_releaser);
    CG_TEST_RUN(&runner, test_borrow_models);
    CG_TEST_RUN(&runner, test_registry_null_and_empty);
    CG_TEST_RUN(&runner, test_registry_user_contract);
    CG_TEST_RUN(&runner, test_registry_user_overrides_builtin);
    CG_TEST_RUN(&runner, test_registry_outlives_document);

    (void)printf("unit_contracts: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}
// NOLINTEND(readability-function-cognitive-complexity)
