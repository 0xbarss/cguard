#include "cguard/contracts.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/*
 * The built-in standard-library models. The allocation and release primitives
 * (malloc, calloc, realloc, free) carry dedicated recognition in the
 * ownership layer — their kinds drive engine semantics (realloc replacement)
 * the contract vocabulary does not express — so their entries here mirror
 * those facts for a consistent contract lookup. The library models
 * (strdup, strndup, aligned_alloc, fopen, fclose, memcpy, memmove) extend the
 * recognition: an owned return makes the call an allocation primitive, a
 * consumed parameter makes it a release primitive, and borrowed parameters
 * keep the call from escaping or consuming the arguments passed there.
 * Allocator families beyond the built-ins (arenas, pools, project-specific
 * allocators) are modeled through user contracts in the registry: an
 * owned-return contract makes the call an allocation primitive like any
 * built-in.
 */

static const cg_contract_parameter_t PARAM_BORROW_0[] = {{0, CG_CONTRACT_PARAM_BORROW}};

static const cg_contract_parameter_t PARAM_CONSUME_0[] = {{0, CG_CONTRACT_PARAM_CONSUME}};

static const cg_contract_parameter_t PARAM_BORROW_0_1[] = {
    {0, CG_CONTRACT_PARAM_BORROW},
    {1, CG_CONTRACT_PARAM_BORROW},
};

static const cg_contract_t BUILTIN_CONTRACTS[] = {
    {.name = "malloc", .has_return = true, .return_behavior = CG_CONTRACT_RETURN_OWNED},
    {.name = "calloc", .has_return = true, .return_behavior = CG_CONTRACT_RETURN_OWNED},
    {.name = "realloc", .has_return = true, .return_behavior = CG_CONTRACT_RETURN_OWNED},
    {.name = "free", .parameters = PARAM_CONSUME_0, .parameter_count = 1},
    {
        .name = "strdup",
        .has_return = true,
        .return_behavior = CG_CONTRACT_RETURN_OWNED,
        .parameters = PARAM_BORROW_0,
        .parameter_count = 1,
    },
    {
        .name = "strndup",
        .has_return = true,
        .return_behavior = CG_CONTRACT_RETURN_OWNED,
        .parameters = PARAM_BORROW_0,
        .parameter_count = 1,
    },
    {.name = "aligned_alloc", .has_return = true, .return_behavior = CG_CONTRACT_RETURN_OWNED},
    {.name = "fopen", .has_return = true, .return_behavior = CG_CONTRACT_RETURN_OWNED},
    {.name = "fclose", .parameters = PARAM_CONSUME_0, .parameter_count = 1},
    {.name = "memcpy", .parameters = PARAM_BORROW_0_1, .parameter_count = 2},
    {.name = "memmove", .parameters = PARAM_BORROW_0_1, .parameter_count = 2},
};

#define BUILTIN_CONTRACT_COUNT (sizeof(BUILTIN_CONTRACTS) / sizeof(BUILTIN_CONTRACTS[0]))

const cg_contract_t *cg_contract_find_builtin(const char *name) {
    if (name == NULL) {
        return NULL;
    }
    for (size_t idx = 0; idx < BUILTIN_CONTRACT_COUNT; idx++) {
        if (strcmp(BUILTIN_CONTRACTS[idx].name, name) == 0) {
            return &BUILTIN_CONTRACTS[idx];
        }
    }
    return NULL;
}

const cg_contract_t *cg_contract_find(const cg_contract_registry_t *registry, const char *name) {
    if (name == NULL) {
        return NULL;
    }
    if (registry != NULL) {
        for (size_t idx = 0; idx < registry->count; idx++) {
            if (registry->contracts[idx].name != NULL &&
                strcmp(registry->contracts[idx].name, name) == 0) {
                return &registry->contracts[idx];
            }
        }
    }
    return cg_contract_find_builtin(name);
}

void cg_contract_registry_free(cg_contract_registry_t *registry) {
    if (registry == NULL) {
        return;
    }
    if (registry->contracts != NULL) {
        for (size_t idx = 0; idx < registry->count; idx++) {
            free((void *)registry->contracts[idx].name);
            free((void *)registry->contracts[idx].parameters);
        }
        free(registry->contracts);
    }
    registry->contracts = NULL;
    registry->count = 0;
    free(registry);
}
