#ifndef CGUARD_SUMMARIES_H
#define CGUARD_SUMMARIES_H

#include "cguard/cfg.h"
#include "cguard/contracts.h"
#include "cguard/escape.h"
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
 *    the incoming value (the caller's resource is consumed by the call), may
 *    read it (a borrowed parameter), and may write through it (a store into
 *    the object the parameter's incoming value points to). Evidence names the
 *    operation sites: a release operation acting on a value that may be the
 *    incoming one, a call site forwarding the value to a consuming function,
 *    a dereference of the value, or a store through it.
 *  - Return ownership: whether the function may return a newly allocated
 *    resource whose ownership transfers to the caller, with the allocation
 *    sites that flow to a return statement (directly, or propagated from a
 *    callee that returns owned).
 *  - Call-site consumption linkages: for every call site passing one of this
 *    function's own resources to a consuming callee, the resource the
 *    argument may reference and the call's program location. A resource
 *    linked this way is released by the call even though the function itself
 *    contains no release of it.
 *  - Escapes: the resources that leave the function without an
 *    intraprocedural release — via the return, via a store through an
 *    out-parameter, or via a call to an external/unresolved callee (see
 *    cguard/escape.h).
 *  - Unresolved calls: the call sites whose callee the analysis could not
 *    resolve to a module function (external names, indirect calls whose
 *    target set is empty or incomplete, unclassifiable callee
 *    expressions). They record explicit uncertainty: no consumption is
 *    modeled for them, and their pointer arguments may escape. A built-in
 *    contract model (cguard/contracts.h) resolves the ownership behavior of
 *    a contracted external call — one without a module declaration or a call
 *    to a declaration (which carries no body facts): such a call records no
 *    unresolved call site, and arguments passed to its contracted parameters
 *    keep their default uncertainty (borrowed parameters neither escape nor
 *    consume).
 *
 * Inference mechanics (the may-hold analysis): each function body is walked
 * over its CFG with a per-variable set of abstract value sources — the
 * incoming values of the parameters, the resources the function's own body
 * allocates, and the owned returns of the functions it calls. An assignment
 * kills the target's set (the assigned value replaces it); a parameter's
 * incoming value is seeded at the function entry. A release or read operation
 * whose operand variable may hold a parameter's incoming value records the
 * parameter as released/read; a store through such a variable records it as
 * written and escapes the function's own resources stored into it; an
 * allocation whose object flows to a return statement records the return as
 * owned. The analysis is a monotone forward dataflow (finite lattice,
 * OR-merge), so the fixed point is unique and runs are deterministic.
 *
 * Call-graph order: strongly connected components of the direct call edges
 * (calls resolved through a function pointer count as direct edges) are
 * processed callee-first — an SCC is analyzed only after every SCC it calls —
 * so consumption forwarding (a function forwarding a parameter to a consuming
 * callee) and transitive owned returns (a function returning another
 * function's owned result) propagate through chains of calls. Within an SCC,
 * the member summaries are iterated to the least fixed point: a deterministic
 * FIFO worklist re-analyzes members whose stored summary changed, re-enqueueing
 * their in-SCC callers (invalidation). The summary map is monotone in the
 * callee summaries it reads, so the iteration converges; summaries can
 * understate consumption and owned returns, never invent them.
 *
 * Indirect calls resolve through a per-function function-pointer may-set: the
 * function references assigned (or declared with) to a function-pointer
 * variable within the body, flow-insensitively. A may-set whose members all
 * resolve to module functions applies their consuming-callee facts (a
 * may-union over the targets); an empty may-set, a may-set with an external
 * member, or an unclassifiable callee expression records an unresolved call
 * site instead.
 *
 * Known limitations (documented boundaries of this layer):
 *
 *  - Values loaded through dereferences do not propagate may-hold sources
 *    (`q = *p` gives q no sources): modeling what was stored into the
 *    pointed-to object needs store/load tracking across functions. A release
 *    of such a loaded value records nothing (the conservative direction for
 *    consumption is understatement, which surfaces as a caller-side leak
 *    finding rather than a silent suppression).
 *  - Stores through pointers (`*p = q`) do not move may-hold sources: the
 *    incoming value stored into an object is an out-parameter effect, not a
 *    consumption of p. The store itself is recorded (parameter written, own
 *    resources escaping through the out-parameter).
 *  - The function-pointer may-set is per body: a pointer assigned or passed
 *    by another function (or stored into a global) does not contribute, so
 *    calls through such pointers stay unresolved.
 *  - Calls to functions without a body (external names) carry no summary:
 *    their parameters are not consumption-modeled here. The built-in library
 *    models cover the common standard-library functions (an owned return
 *    makes the call an allocation primitive, a consumed parameter a release
 *    primitive, and borrowed parameters keep the call from escaping or
 *    consuming the arguments passed there); every other external call records
 *    the uncertainty and escapes its pointer arguments. User contracts loaded
 *    from configuration extend these models (a user contract replaces the
 *    built-in model of the same name); a contract for a name the module also
 *    defines with a body still applies by name at the call site while the
 *    body's own facts coexist, and the contract-validation pass reports
 *    contradictions (cguard/contract_validation.h).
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
    /* The body writes through the incoming value (a store into the object it
     * points to). */
    CG_SUM_EVIDENCE_WRITTEN,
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

/* --- Unresolved calls --- */

/*
 * A call site whose callee the analysis could not resolve to a module
 * function: an external name, an indirect call whose function-pointer may-set
 * is empty or carries an external member, or an unclassifiable callee
 * expression. The record is the explicit uncertainty of the call: no
 * consumption is modeled for it.
 */
typedef struct cg_sum_unresolved_call {
    /* Borrowed name of the callee for an external direct call or an indirect
     * call with a resolvable external target; NULL when the target is wholly
     * unknown. */
    const char *callee_name;
    /* True when the call goes through a function pointer (resolved wholly,
     * partially, or not at all); false for a direct call to an external
     * name. */
    bool indirect;
    /* Source-location span of the call site. */
    cg_ir_span_t site;
    /* Borrowed anchor expression: the call site. */
    const cg_ir_expr_t *anchor;
} cg_sum_unresolved_call_t;

/* --- Function summaries --- */

/*
 * The summary of one module function. Parameter facts are indexed by the
 * function's parameter order; evidence is grouped per parameter (parameter `i`
 * owns evidence [evidence_offsets[i], evidence_offsets[i + 1]), in
 * deterministic recording order). `escapes` lists the records of the
 * resources leaving the function (see cguard/escape.h); `unresolved_calls`
 * lists the call sites whose callee stays unknown. Functions without a body
 * (declarations) and functions without a CFG get empty summaries.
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
    /* [param_count] The body may write through the parameter's incoming value
     * (a store into the object it points to). */
    bool *param_writes;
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
    /* Resources escaping the function (return, out-parameter store, external
     * call), in deterministic recording order. */
    cg_escape_list_t escapes;
    /* Unresolved call sites in deterministic recording order. */
    cg_sum_unresolved_call_t *unresolved_calls;
    size_t unresolved_call_count;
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
 * over its CFG, with the strongly connected components of the direct call
 * edges processed callee-first and the member summaries of each component
 * iterated to the least fixed point (a changed summary re-analyzes its
 * in-component callers).
 *
 * `contracts` is the user contract registry the allocator/release recognizers
 * and the external-call contract lookups are consulted under (NULL consults
 * the built-in models alone); it is borrowed and must outlive the solution.
 *
 * Returns NULL when arguments are invalid (`module` or `resources` NULL,
 * `cfg_count` mismatching the module function count, a CFG not belonging to
 * its function, or a function with duplicate CFGs) or memory allocation fails.
 */
cg_sum_solution_t *cg_sum_solve(const cg_ir_module_t *module, const cg_cfg_t *const *cfgs,
                                size_t cfg_count, const cg_resource_solution_t *resources,
                                const cg_contract_registry_t *contracts);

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

/* True when the body of the function at `function` may write through the
 * incoming value of parameter `param` (a store into the object it points to).
 * False for invalid input. */
bool cg_sum_param_writes(const cg_sum_solution_t *solution, size_t function, size_t param);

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

/* True when the resource at `resource` escapes the function at `function`
 * under any mechanism (the return, an out-parameter store, an external or
 * unresolved call). */
bool cg_sum_escapes(const cg_sum_solution_t *solution, size_t function, size_t resource);

/* Number of escape records of the function at `function` (recording order). */
size_t cg_sum_escape_count(const cg_sum_solution_t *solution, size_t function);

/* Returns the escape record at `position` (recording order), or NULL for
 * invalid input or an out-of-range position. */
const cg_escape_record_t *cg_sum_escape_at(const cg_sum_solution_t *solution, size_t function,
                                           size_t position);

/* Number of unresolved call sites of the function at `function` (recording
 * order). */
size_t cg_sum_unresolved_call_count(const cg_sum_solution_t *solution, size_t function);

/* Returns the unresolved call record at `position` (recording order), or NULL
 * for invalid input or an out-of-range position. */
const cg_sum_unresolved_call_t *cg_sum_unresolved_call_at(const cg_sum_solution_t *solution,
                                                          size_t function, size_t position);

/*
 * A human-readable explanation of the summary of the function at `function`:
 * the parameter behavior with evidence sites, the return ownership with its
 * evidence, the call-site consumption linkages, the escapes with their
 * mechanisms, and the unresolved call sites.
 *
 * Returns the owned explanation string (free with free()), or NULL for
 * invalid input or memory allocation failure.
 */
char *cg_sum_explain(const cg_sum_solution_t *solution, size_t function);

#endif /* CGUARD_SUMMARIES_H */
