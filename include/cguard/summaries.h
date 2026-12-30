#ifndef CGUARD_SUMMARIES_H
#define CGUARD_SUMMARIES_H

#include "cguard/cfg.h"
#include "cguard/ir.h"
#include "cguard/ownership.h"

#include <stdbool.h>
#include <stddef.h>

/*
 * Interprocedural function summaries: what each analyzed function does to
 * the resources flowing through its parameters and its return value, inferred
 * from the function body — never from naming conventions.
 *
 * A summary of a function covers:
 *
 *  - Parameter behavior: for every parameter, whether the body may release
 *    the incoming value (the caller's resource is consumed by the call) and
 *    whether the body may read it (a borrowed parameter). Evidence names the
 *    operation sites: a release operation acting on a value that may be the
 *    incoming one, or a call site forwarding the value to a consuming
 *    function.
 *  - Return ownership: whether the function may return a newly allocated
 *    resource whose ownership transfers to the caller, with the allocation
 *    sites that flow to a return statement (directly, or propagated from a
 *    callee that returns owned).
 *  - Call-site consumption linkages: for every call site passing one of this
 *    function's own resources to a consuming callee, the resource the
 *    argument may reference and the call's program location. A resource
 *    linked this way is released by the call even though the function itself
 *    contains no release of it.
 *
 * Inference mechanics (the may-hold analysis): each function body is walked
 * over its CFG with a per-variable set of abstract value sources — the
 * incoming values of the parameters, the resources the function's own body
 * allocates, and the owned returns of the functions it calls. An assignment
 * kills the target's set (the assigned value replaces it); a parameter's
 * incoming value is seeded at the function entry. A release or read operation
 * whose operand variable may hold a parameter's incoming value records the
 * parameter as released/read; an allocation whose object flows to a return
 * statement records the return as owned. The analysis is a monotone
 * forward dataflow (finite lattice, OR-merge), so the fixed point is unique
 * and runs are deterministic.
 *
 * Call-graph order: functions are processed callee-first (a topological
 * order over the direct call edges), so consumption forwarding (a function
 * forwarding a parameter to a consuming callee) and transitive owned returns
 * (a function returning another function's owned result) propagate through
 * chains of calls. Functions that participate in call cycles keep their
 * body-local summaries: propagation inside a cycle needs the fixed-point
 * summary iteration, and their summaries are conservative (they can understate
 * consumption and owned returns, never invent them).
 *
 * Known limitations (documented boundaries of this layer):
 *
 *  - Values loaded through dereferences do not propagate may-hold sources
 *    (`q = *p` gives q no sources): modeling what was stored into the
 *    pointed-to object needs store/load tracking, which belongs to escape
 *    analysis. A release of such a loaded value records nothing (the
 *    conservative direction for consumption is understatement, which surfaces
 *    as a caller-side leak finding rather than a silent suppression).
 *  - Stores through pointers (`*p = q`) do not move may-hold sources: the
 *    incoming value stored into an object is an out-parameter effect, not a
 *    consumption of p.
 *  - Calls to functions without a body (external names) carry no summary:
 *    their parameters are not consumption-modeled here. Library models cover
 *    them.
 *  - Assignments from expressions the analysis does not classify (arbitrary
 *    calls, dereference loads, binary operations) give the target no sources;
 *    an unclassifiable value simply holds no tracked source.
 *  - Borrowed returns (a function returning a parameter or a global) are not
 *    modeled: only newly allocated resources and owned returns propagate.
 *  - NULL-ability of returned pointers is a value-domain concern; the summary
 *    tracks ownership of the non-NULL result only.
 *  - Resources released across function boundaries are linked to their
 *    allocation site as may-facts: the linkage says the call may release the
 *    resource, not that every path does.
 *  - Constructs hidden in CG_IR_STMT_UNKNOWN / CG_IR_EXPR_UNKNOWN nodes carry
 *    no visible operations; their blocks are opaque to this analysis and no
 *    conclusion is drawn from them.
 *
 * All solution data borrows the module, the CFGs, and the resource solution;
 * everything remains valid until cg_sum_solution_free is called.
 */

/* Sentinel for "no function" / "no resource" in summary fields. */
#define CG_SUM_NO_FUNCTION ((size_t)-1)
#define CG_SUM_NO_RESOURCE ((size_t)-1)

/* --- Evidence --- */

/*
 * What a summary fact is grounded in. The kinds separate the two ways a
 * parameter's incoming value can be released (a release operation in the
 * body; a call site forwarding it to a consuming function) from the read
 * behavior (the body dereferences the incoming value — a borrowed parameter).
 */
typedef enum cg_sum_evidence_kind {
    /* A release operation in the body acts on the incoming value. */
    CG_SUM_EVIDENCE_RELEASED = 0,
    /* The value is passed to a call site of a function consuming it. */
    CG_SUM_EVIDENCE_FORWARDED,
    /* The body reads the incoming value (dereference/field/index). */
    CG_SUM_EVIDENCE_READ,
} cg_sum_evidence_kind_t;

typedef struct cg_sum_evidence {
    cg_sum_evidence_kind_t kind;
    /* Source-location span of the evidence site (the operation or the call). */
    cg_ir_span_t site;
    /* Module function index of the callee for CG_SUM_EVIDENCE_FORWARDED;
     * CG_SUM_NO_FUNCTION otherwise. */
    size_t callee;
    /* Borrowed anchor expression the evidence was recorded at (the release
     * operation, the forwarding call site, or the use); explanations name
     * the operation from it. */
    const cg_ir_expr_t *anchor;
} cg_sum_evidence_t;

/* --- Return ownership --- */

/*
 * One piece of evidence that the function returns an owned resource: either a
 * newly allocated resource of this function flowing to a return statement, or
 * the owned return of a callee propagating through this function's return.
 */
typedef struct cg_sum_return {
    /* True: the ownership propagates from `callee`; false: this function's
     * own newly allocated resource (`resource`, or CG_SUM_NO_RESOURCE when
     * the allocation has no resource identity — a direct `return malloc(...)`
     * the points-to engine did not turn into a resource). */
    bool via_callee;
    /* Resource index for direct named allocations; CG_SUM_NO_RESOURCE
     * otherwise. */
    size_t resource;
    /* Module function index for propagated returns; CG_SUM_NO_FUNCTION
     * otherwise. */
    size_t callee;
    /* Source-location span of the return statement. */
    cg_ir_span_t site;
} cg_sum_return_t;

/* --- Call-site consumption linkage --- */

/*
 * A call site of this function passing one of its own resources to a
 * consuming callee: the call may release `resource` (the argument may
 * reference it) through `callee`'s parameter `argument`. The program location
 * (block and statement index within the caller's CFG) lets consumers order
 * the release against the caller's own operations.
 */
typedef struct cg_sum_release {
    /* Module function index of the consuming callee. */
    size_t callee;
    /* Parameter index of the callee consuming the argument. */
    size_t argument;
    /* Resource the argument may reference (allocated in this function). */
    size_t resource;
    /* Caller block holding the call site. */
    size_t block;
    /* Statement index of the call within the block. */
    size_t stmt;
    /* Source-location span of the call site. */
    cg_ir_span_t site;
} cg_sum_release_t;

/* --- Function summaries --- */

/*
 * The summary of one module function. Parameter facts are indexed by the
 * function's parameter order; evidence is grouped per parameter (parameter `i`
 * owns evidence [evidence_offsets[i], evidence_offsets[i + 1]), in
 * deterministic recording order. `escaped` lists the resources whose objects
 * flow to a return statement (the function's own allocations that leave with
 * the caller). Functions without a body (declarations) and functions without
 * a CFG get empty summaries.
 */
typedef struct cg_sum_function_summary {
    /* Module function index. */
    size_t function;
    size_t param_count;
    /* [param_count] The body may read the parameter's incoming value. */
    bool *param_reads;
    /* [param_count] The body may release the parameter's incoming value
     * (directly or by forwarding to a consuming call). */
    bool *param_releases;
    /* Evidence grouped per parameter (layout above); NULL when empty. */
    cg_sum_evidence_t *evidence;
    size_t *evidence_offsets;
    /* Return ownership: true when the function may return an owned resource. */
    bool returns_owned;
    /* Return evidence in deterministic recording order. */
    cg_sum_return_t *returns;
    size_t return_count;
    /* Call-site consumption linkages of this function. */
    cg_sum_release_t *releases;
    size_t release_count;
    /* Resources escaping via the return (deduplicated, resource order). */
    size_t *escaped;
    size_t escaped_count;
} cg_sum_function_summary_t;

typedef struct cg_sum_solution {
    /* Borrowed module the summaries were built from. */
    const cg_ir_module_t *module;
    /* Borrowed resource solution supplying the modeled allocation sites. */
    const cg_resource_solution_t *resources;
    /* Borrowed per-function CFGs, indexed like module functions (NULL
     * entries allowed for functions without a CFG). */
    const cg_cfg_t *const *cfgs;
    size_t cfg_count;
    /* One summary per module function, indexed like the functions. */
    cg_sum_function_summary_t *summaries;
    size_t summary_count;
    /* Always true for successfully solved instances: every per-function
     * analysis is a monotone finite-lattice fixed point and the processing
     * order is deterministic. */
    bool converged;
} cg_sum_solution_t;

/*
 * Builds the function summaries for `module`: a may-hold analysis per function
 * over its CFG, processed callee-first in a topological order over the direct
 * call edges (functions in call cycles keep body-local summaries).
 *
 * Returns NULL when arguments are invalid (`module` or `resources` NULL,
 * `cfg_count` mismatching the module function count, a CFG not belonging to
 * its function, or a function with duplicate CFGs) or memory allocation fails.
 */
cg_sum_solution_t *cg_sum_solve(const cg_ir_module_t *module, const cg_cfg_t *const *cfgs,
                                size_t cfg_count, const cg_resource_solution_t *resources);

/* Releases solution-owned storage; the module, CFGs, and resource solution
 * stay owned by their creators. */
void cg_sum_solution_free(cg_sum_solution_t *solution);

/* Returns the summary of the module function at `function`, or NULL for
 * invalid input or an out-of-range index. */
const cg_sum_function_summary_t *cg_sum_at(const cg_sum_solution_t *solution, size_t function);

/* True when the body of the function at `function` may release the incoming
 * value of parameter `param`. False for invalid input. */
bool cg_sum_param_releases(const cg_sum_solution_t *solution, size_t function, size_t param);

/* True when the body of the function at `function` may read the incoming
 * value of parameter `param` (a borrowed parameter when it does not release
 * it). False for invalid input. */
bool cg_sum_param_reads(const cg_sum_solution_t *solution, size_t function, size_t param);

/* True when the function at `function` may return an owned resource. */
bool cg_sum_returns_owned(const cg_sum_solution_t *solution, size_t function);

/* Number of evidence entries of the parameter at `function`/`param`. */
size_t cg_sum_param_evidence_count(const cg_sum_solution_t *solution, size_t function,
                                   size_t param);

/* Returns the evidence at `position` among the parameter's evidence entries
 * (recording order), or NULL for invalid input or an out-of-range position. */
const cg_sum_evidence_t *cg_sum_param_evidence_at(const cg_sum_solution_t *solution,
                                                  size_t function, size_t param, size_t position);

/* Number of return-ownership evidence entries of the function at `function`. */
size_t cg_sum_return_count(const cg_sum_solution_t *solution, size_t function);

/* Returns the return evidence at `position` (recording order), or NULL for
 * invalid input or an out-of-range position. */
const cg_sum_return_t *cg_sum_return_at(const cg_sum_solution_t *solution, size_t function,
                                        size_t position);

/* Number of call-site consumption linkages of the function at `function`. */
size_t cg_sum_release_count(const cg_sum_solution_t *solution, size_t function);

/* Returns the consumption linkage at `position` (recording order), or NULL
 * for invalid input or an out-of-range position. */
const cg_sum_release_t *cg_sum_release_at(const cg_sum_solution_t *solution, size_t function,
                                          size_t position);

/* True when the resource at `resource` escapes via the return of the function
 * at `function` (its object flows to a return statement). */
bool cg_sum_escapes(const cg_sum_solution_t *solution, size_t function, size_t resource);

/*
 * A human-readable explanation of the summary of the function at `function`:
 * the parameter behavior with evidence sites, the return ownership with its
 * evidence, and the call-site consumption linkages.
 *
 * Returns the owned explanation string (free with free()), or NULL for
 * invalid input or memory allocation failure.
 */
char *cg_sum_explain(const cg_sum_solution_t *solution, size_t function);

#endif /* CGUARD_SUMMARIES_H */
