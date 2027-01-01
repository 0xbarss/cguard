#ifndef CGUARD_DIAGNOSTIC_H
#define CGUARD_DIAGNOSTIC_H

#include "cguard/ir.h"
#include "cguard/ownership.h"

#include <stdbool.h>
#include <stddef.h>

/*
 * Diagnostic findings: the classification vocabulary (finding kind,
 * severity, confidence, category), the finding record a scan produces, and
 * the report carrying the findings with the analysis solution they were
 * derived from.
 *
 * A finding separates two independent dimensions (see the project
 * specification):
 *
 *  - Confidence answers "how certain is the analysis?": the levels run from
 *    Proven under model (the conclusion follows from the modeled program
 *    behavior and the stated assumptions — not a formal proof of the whole
 *    program) through High confidence and Potential down to Unknown.
 *  - Category answers "what kind of finding is it?": a native
 *    memory-safety defect, a potential (path-qualified) memory-safety
 *    defect, an ownership policy violation, or an analysis limitation.
 *
 * The confidence the detectors assign follows the evidence the inference
 * layers can actually carry:
 *
 *  - Proven under model: the finding rests on program order inside one
 *    basic block. Blocks carry no internal branching, so a modeled release
 *    recorded before a use in the block's statement order provably precedes
 *    the use on every execution through the block.
 *  - Potential: the finding rests on may-facts across blocks — a release
 *    reaches the use block along some path, and the used pointer may
 *    reference the resource. The all-paths release dimension is not used
 *    to upgrade such findings: it summarizes block-resolved may-effects and
 *    can overclaim definite release when an operation's action depends on
 *    merged path states, so may-release is the conservative direction.
 *
 * Explanations are generated from analysis facts (the ownership
 * explanation of the finding's resource at the finding's program point,
 * the recorded operation sites), never from hardcoded message templates.
 */

/* Sentinel: the finding involves no resource identity. */
#define CG_DIAG_NO_RESOURCE ((size_t)-1)

/*
 * What kind of finding was identified (the finding vocabulary of the
 * analysis layers: the memory-safety detectors and the lifetime scan emit
 * the native-defect kinds, the borrow scan emits the policy kind).
 */
typedef enum cg_diag_finding_kind {
    /* A pointer may reference a resource after its release. */
    CG_DIAG_USE_AFTER_FREE = 0,
    /* A resource is released more than once. */
    CG_DIAG_DOUBLE_FREE,
    /* A resource is not released on every path reaching the end of its
     * function (a likely leak). */
    CG_DIAG_MEMORY_LEAK,
    /* A release acts on storage that is not a live heap allocation: a
     * replaced allocation or storage that was never allocated. */
    CG_DIAG_INVALID_FREE,
    /* A pointer still references the old allocation after a successful
     * replacement moved the allocation's lifetime (a stale pointer). */
    CG_DIAG_USE_AFTER_INVALIDATION,
    /* Overlapping accesses of one resource through different pointers
     * violate the exclusive-borrow policy (an ownership-policy violation,
     * not a native memory-safety defect). */
    CG_DIAG_CONFLICTING_BORROW,
    /* A returned pointer references storage whose lifetime ends with the
     * function (a native C lifetime defect: the storage is a local variable
     * or parameter of the returned-from function). */
    CG_DIAG_DANGLING_REFERENCE,
} cg_diag_finding_kind_t;

/* How severe the finding is. */
typedef enum cg_diag_finding_severity {
    /* Undefined behavior or a resource-management error. */
    CG_DIAG_SEVERITY_ERROR = 0,
    /* A probable defect under the analyzed execution assumptions. */
    CG_DIAG_SEVERITY_WARNING,
    /* Informational (an analysis limitation). */
    CG_DIAG_SEVERITY_NOTE,
} cg_diag_finding_severity_t;

/* How certain the analysis is (see the confidence doctrine above). */
typedef enum cg_diag_confidence {
    /* The conclusion follows from the modeled behavior within one basic
     * block's program order. */
    CG_DIAG_PROVEN = 0,
    /* Strong static evidence supports the conclusion. */
    CG_DIAG_HIGH,
    /* A problematic execution path may exist (may-facts). */
    CG_DIAG_POTENTIAL,
    /* Insufficient information to determine the relationship. */
    CG_DIAG_UNKNOWN,
} cg_diag_confidence_t;

/* What kind of finding it is (the specification's four categories). The
 * ownership-policy and analysis-limitation categories complete the
 * vocabulary; the memory-safety detectors and the lifetime scan emit the
 * native-defect categories and the borrow scan emits the ownership-policy
 * category. */
typedef enum cg_diag_category {
    /* A native memory-safety defect. */
    CG_DIAG_CATEGORY_NATIVE = 0,
    /* A potential (path-qualified) memory-safety defect. */
    CG_DIAG_CATEGORY_POTENTIAL_DEFECT,
    /* An ownership policy violation. */
    CG_DIAG_CATEGORY_OWNERSHIP,
    /* An analysis limitation. */
    CG_DIAG_CATEGORY_LIMITATION,
} cg_diag_category_t;

/*
 * One diagnostic finding. `resource` is the index of the resource the
 * finding is about (CG_DIAG_NO_RESOURCE when the finding involves no
 * resource, e.g., a release of non-heap storage); `function`/`block` are
 * the finding's program location (the module function index and the block
 * within its CFG) — the point an explanation queries the ownership
 * inference at. `location` is the finding's primary source location (the
 * use, the second release, the release site, or the allocation site);
 * `related` (when `has_related`) is the supporting location (the release
 * that invalidates, the first release, or the replacement). `expression`
 * names the pointer expression involved (a variable name), or NULL when no
 * single expression carries the finding.
 */
typedef struct cg_diag_finding {
    cg_diag_finding_kind_t kind;
    cg_diag_finding_severity_t severity;
    cg_diag_confidence_t confidence;
    cg_diag_category_t category;
    size_t resource;
    size_t function;
    size_t block;
    cg_ir_span_t location;
    bool has_related;
    cg_ir_span_t related;
    const char *expression;
} cg_diag_finding_t;

/*
 * The findings one scan produced, in emission order (deterministic: effect
 * order, function order, block order, statement order). `ownership` is
 * borrowed and must outlive the report: explanations render the findings
 * against it.
 */
typedef struct cg_diag_report {
    /* Borrowed ownership solution the findings were derived from. */
    const cg_own_solution_t *ownership;
    cg_diag_finding_t *findings;
    size_t finding_count;
} cg_diag_report_t;

/* Releases report-owned storage; the ownership solution stays owned by
 * its creator. */
void cg_diag_report_free(cg_diag_report_t *report);

/*
 * The stable finding identifier of `kind` (e.g., "CGRD-USE-AFTER-FREE"),
 * or NULL for an invalid kind.
 */
const char *cg_diag_id(cg_diag_finding_kind_t kind);

/*
 * The human-readable explanation of the finding at `index`: identifier,
 * severity, confidence (with a gloss of what the confidence tier means),
 * category, the resource identity and its fact-based ownership explanation
 * at the finding's program point, the related source locations, the model
 * assumptions the finding rests on, and a suggested correction.
 *
 * Returns the owned explanation string (free with free()), or NULL for
 * invalid input or memory allocation failure.
 */
char *cg_diag_explain(const cg_diag_report_t *report, size_t index);

/* --- Machine-readable rendering (stable schemas) --- */

/*
 * One finding as a self-contained record: the fields both a fresh report and
 * a cached lean finding supply. `file` is the owning unit's path; `function`
 * and `expression` are nullable (NULL renders as a JSON null / is omitted
 * from the text qualifiers). The renderers below are the stable output
 * contract: their schemas are versioned and pinned by tests.
 */
typedef struct cg_diag_record {
    const char *file;
    cg_diag_finding_kind_t kind;
    cg_diag_finding_severity_t severity;
    cg_diag_confidence_t confidence;
    cg_diag_category_t category;
    const char *function;
    unsigned int line;
    const char *expression;
} cg_diag_record_t;

/* The JSON schema version of cg_diag_render_json's document (consumers pin
 * it; a schema change bumps it). */
#define CG_DIAG_JSON_SCHEMA_VERSION 1

/*
 * Renders the JSON findings document: a versioned object carrying the tool
 * identity, per-severity totals, and the findings in input order with their
 * stable machine tokens (severity "error"/"warning"/"note", confidence
 * "proven"/"high"/"potential"/"unknown", category tokens, the finding
 * identifier, and the record's locations). Strings are JSON-escaped; an
 * out-of-range classification tag renders as "unknown" and an invalid kind
 * as "CGRD-UNKNOWN" (defensive: a corrupted record must not break the
 * document).
 *
 * Returns the owned JSON string (free with free()), or NULL for invalid
 * input (NULL records with a non-zero count; `err_buf` is NULL or too small
 * for the message) or memory allocation failure.
 */
char *cg_diag_render_json(const cg_diag_record_t *records, size_t count, char *err_buf,
                          size_t err_buf_size);

/*
 * Renders the text summary: one deterministic line per finding
 * ("<file>:<line>: <severity>: <identifier>: <message>" with the function
 * qualifier when the record carries one) followed by a totals line. An empty
 * corpus renders the totals line alone.
 *
 * Returns the owned string (free with free()), or NULL for invalid input or
 * memory allocation failure (message in `err_buf` as above).
 */
char *cg_diag_render_text(const cg_diag_record_t *records, size_t count, char *err_buf,
                          size_t err_buf_size);

/* --- Finding-identifier knowledge base --- */

/*
 * The static knowledge about one finding identifier (the explanation
 * surface for identifier questions): what the finding means and the
 * suggested correction. Documentation, not a finding template: it describes
 * the kind, never an individual finding. The pointers borrow static storage
 * and stay valid for the program's lifetime.
 */
typedef struct cg_diag_id_info {
    const char *id;
    const char *description;
    const char *correction;
} cg_diag_id_info_t;

/* The number of knowledge-base entries (one per finding kind). */
size_t cg_diag_id_info_count(void);

/* Fills `out` with the knowledge-base entry for `identifier` (exact match);
 * returns true when the identifier is known. */
bool cg_diag_id_info_lookup(const char *identifier, cg_diag_id_info_t *out);

/* Fills `out` with the entry at `index` for enumeration; returns false
 * past the end. */
bool cg_diag_id_info_at(size_t index, cg_diag_id_info_t *out);

#endif /* CGUARD_DIAGNOSTIC_H */