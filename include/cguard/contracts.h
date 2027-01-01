#ifndef CGUARD_CONTRACTS_H
#define CGUARD_CONTRACTS_H

#include <stdbool.h>
#include <stddef.h>

/*
 * Function contracts: ownership models of functions whose bodies the analysis
 * cannot see — external library functions in particular. A contract describes
 * what a call does to the resources flowing through its parameters and its
 * return value, so the analyses can model the call instead of treating it as
 * an unmodeled boundary.
 *
 * The contract vocabulary covers the two ownership questions the current
 * engines act upon:
 *
 *  - Parameter behavior: a consumed parameter's incoming value is taken over
 *    by the callee (the caller's resource dies with the call — the call acts
 *    as a release primitive over that argument); a borrowed parameter is only
 *    read (the callee takes no ownership, so arguments passed there neither
 *    escape to nor are consumed by the callee).
 *  - Return behavior: an owned return is a newly allocated resource whose
 *    ownership transfers to the caller (the call acts as an allocation
 *    primitive, producing a resource identity for its result); a borrowed
 *    return references a resource owned elsewhere (the result carries no new
 *    resource — the current engines model it like any other untracked value).
 *
 * The built-in contracts describe the common standard-library functions the
 * resource models recognize (the allocation and release primitives of
 * cguard/ownership.h) plus the library functions whose ownership behavior the
 * analyses should know: strdup, strndup, aligned_alloc, and fopen allocate,
 * fclose consumes, and memcpy/memmove borrow their pointer parameters.
 *
 * The fixed allocation/release primitives keep their dedicated recognition in
 * the ownership layer (their kinds carry engine semantics — realloc
 * replacement — that the contract vocabulary does not express); the contract
 * table mirrors them so a contract lookup answers consistently for every
 * modeled name, and extends the recognition to the library models above.
 *
 * A contract is data, never a conclusion: the analyses apply it to calls it
 * recognizes by name, and everything the contract does not describe stays at
 * its previous uncertainty.
 */

/* What a call does to the incoming value of one parameter. */
typedef enum cg_contract_param_behavior {
    /* The callee takes ownership of the value: the call releases the
     * argument's resource on the caller's side. */
    CG_CONTRACT_PARAM_CONSUME = 0,
    /* The callee only reads the value: it takes no ownership of the
     * argument's resource. */
    CG_CONTRACT_PARAM_BORROW,
} cg_contract_param_behavior_t;

/* What a call does to the resource its result may reference. */
typedef enum cg_contract_return_behavior {
    /* The result is a newly allocated resource owned by the caller. */
    CG_CONTRACT_RETURN_OWNED = 0,
    /* The result references a resource owned elsewhere. */
    CG_CONTRACT_RETURN_BORROWED,
} cg_contract_return_behavior_t;

typedef struct cg_contract_parameter {
    /* The parameter's position in the callee's parameter list. */
    size_t index;
    cg_contract_param_behavior_t behavior;
} cg_contract_parameter_t;

/*
 * One function contract. `name` and `parameters` are borrowed; a zeroed
 * parameter list describes a function whose parameters carry no contract
 * facts (every parameter keeps its default treatment). `has_return` reports
 * whether the contract describes the return value at all.
 */
typedef struct cg_contract {
    const char *name;
    bool has_return;
    cg_contract_return_behavior_t return_behavior;
    const cg_contract_parameter_t *parameters;
    size_t parameter_count;
} cg_contract_t;

/*
 * The built-in contract for `name`, or NULL when no built-in model covers it
 * (NULL `name` included). The lookup is on the exact function name.
 */
const cg_contract_t *cg_contract_find_builtin(const char *name);

/* --- User-defined contract registry --- */

/*
 * A contract registry: the user-defined contracts loaded from a
 * configuration document, overlaid on the built-in models. A lookup
 * (cg_contract_find) consults the user contracts first — a user contract
 * replaces the built-in model of the same name — and then the built-in
 * table; a NULL registry behaves like the built-in models alone.
 *
 * The registry owns its storage: every contract's name and parameter array
 * are owned copies, so the configuration document can be freed independently
 * of the registry (cg_contract_registry_free releases everything). The
 * registry is built by cg_contract_registry_from_config (cguard/config.h).
 */
typedef struct cg_contract_registry {
    /* Owned user contracts, in configuration order. Each entry's name and
     * parameter array are owned copies. */
    cg_contract_t *contracts;
    size_t count;
} cg_contract_registry_t;

/*
 * The contract for `name`: a user contract from `registry` when one is
 * registered under that exact name, otherwise the built-in model for the
 * name, otherwise NULL (NULL `name` included). A NULL registry consults the
 * built-in models alone.
 */
const cg_contract_t *cg_contract_find(const cg_contract_registry_t *registry, const char *name);

/* Releases registry-owned storage (each contract's name and parameter array,
 * then the array and the registry itself); a NULL registry is ignored. */
void cg_contract_registry_free(cg_contract_registry_t *registry);

#endif /* CGUARD_CONTRACTS_H */
