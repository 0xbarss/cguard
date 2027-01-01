#ifndef CGUARD_CONTRACT_VALIDATION_H
#define CGUARD_CONTRACT_VALIDATION_H

#include "cguard/contracts.h"
#include "cguard/ir.h"
#include "cguard/summaries.h"

#include <stdbool.h>
#include <stddef.h>

/*
 * Contract validation: cross-checking user-defined contracts against the
 * behavior inferred from function bodies.
 *
 * A contract is an assumption about a function the analyzer cannot see. When
 * the function IS defined in the module, the summaries infer its actual
 * behavior, and a contract that contradicts that behavior is suspect: either
 * the contract is wrong or the body violates the intended ownership policy.
 * This pass reports such contradictions as explicit conflict diagnostics
 * (the specification requires that a contract contradicting an analyzed body
 * produce a warning or an explicit conflict, and that an unverified contract
 * never be silently treated as proven behavior).
 *
 * Only POSITIVE contradictions are reported — the body affirmatively does
 * what the contract forbids:
 *
 *  - a parameter declared borrowed whose incoming value the body may release
 *    (the contract says the callee takes no ownership; the body consumes it);
 *  - a borrowed return whose result the body may return as an owned resource;
 *  - a declared parameter index the function does not have (structural).
 *
 * Absence-based mismatch is deliberately NOT reported: the summaries
 * understate consumption and owned returns by design (a release through a
 * loaded value, or an owned return through an unmodeled construct, is not
 * recorded), so "the contract declares the parameter consumed but no release
 * was observed" is not a contradiction — it is the conservative direction the
 * inference documents. Only a contract naming a function the module defines
 * (a body or a declaration) is validated; a contract naming no module
 * function is an external model with nothing to check.
 *
 * All validation data borrows the module and the summaries; everything
 * remains valid until cg_contract_validation_free is called.
 */

/* Sentinel: the conflict involves no parameter (a return conflict). */
#define CG_CONTRACT_NO_PARAM ((size_t)-1)

/* What kind of contract/body contradiction was identified. */
typedef enum cg_contract_conflict_kind {
    /* The contract declares the parameter borrowed, but the body may release
     * the parameter's incoming value. */
    CG_CONTRACT_CONFLICT_PARAM_RELEASE = 0,
    /* The contract declares a borrowed return, but the body may return an
     * owned resource. */
    CG_CONTRACT_CONFLICT_RETURN_OWNED,
    /* The contract declares a parameter index the function does not have. */
    CG_CONTRACT_CONFLICT_PARAM_INDEX,
} cg_contract_conflict_kind_t;

/*
 * One conflict between a user contract and the inferred behavior of the
 * function the contract names. `function` is the module function index;
 * `param` is the parameter index (CG_CONTRACT_NO_PARAM for a return
 * conflict); `site` is the evidence location — the release/read operation or
 * return statement that contradicts the contract, or the function's span for
 * a structural (parameter-index) conflict.
 */
typedef struct cg_contract_conflict {
    cg_contract_conflict_kind_t kind;
    size_t function;
    size_t param;
    cg_ir_span_t site;
} cg_contract_conflict_t;

/*
 * The conflicts one validation produced, in deterministic order: contract
 * order (configuration order), parameter order within a contract, then the
 * return check. `module` is borrowed and must outlive the validation: the
 * explanation renders the conflict against it.
 */
typedef struct cg_contract_validation {
    const cg_ir_module_t *module;
    cg_contract_conflict_t *conflicts;
    size_t conflict_count;
} cg_contract_validation_t;

/*
 * Validates the user contracts of `registry` against the inferred summaries
 * of `module`. A contract naming a module function is checked for positive
 * contradictions against that function's summary (a declaration without a
 * body is checked for parameter-index validity only); a contract naming no
 * module function is an external model and produces nothing.
 *
 * Returns an owned validation (possibly with zero conflicts — a NULL
 * `registry` validates nothing) or NULL when `module` or `summaries` is NULL
 * or memory allocation fails.
 */
cg_contract_validation_t *cg_contract_validate(const cg_ir_module_t *module,
                                               const cg_sum_solution_t *summaries,
                                               const cg_contract_registry_t *registry);

/* Releases validation-owned storage; the module and summaries stay owned by
 * their creators. A NULL validation is ignored. */
void cg_contract_validation_free(cg_contract_validation_t *validation);

/*
 * The stable conflict identifier of `kind` (e.g., "CGRD-CONTRACT-PARAM-
 * RELEASE"), or NULL for an invalid kind.
 */
const char *cg_contract_conflict_id(cg_contract_conflict_kind_t kind);

/*
 * A human-readable explanation of the conflict at `index`: identifier, the
 * contracted function, the declared behavior, the contradicting observed
 * behavior with its evidence site, and a suggested correction.
 *
 * Returns the owned explanation string (free with free()), or NULL for
 * invalid input or memory allocation failure.
 */
char *cg_contract_conflict_explain(const cg_contract_validation_t *validation, size_t index);

#endif /* CGUARD_CONTRACT_VALIDATION_H */
