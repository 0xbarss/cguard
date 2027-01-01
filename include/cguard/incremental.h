#ifndef CGUARD_INCREMENTAL_H
#define CGUARD_INCREMENTAL_H

#include "cguard/contracts.h"
#include "cguard/diagnostic.h"
#include "cguard/project.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Per-translation-unit incremental analysis.
 *
 * The layer combines three pieces:
 *
 *  1. A content fingerprint per translation unit: FNV-1a 64 over the compile
 *     arguments, the working directory, the source file bytes, and — in
 *     sorted path order — each file of the unit's inclusion closure (path +
 *     bytes). The fingerprint is a change detector, not a cryptographic
 *     hash: a collision would require an astronomically improbable content
 *     change, and the direction of every failure mode is conservative (an
 *     unreadable or missing file fails the fingerprint check, forcing a
 *     re-analysis).
 *
 *  2. A cache of per-unit results keyed by unit file path. Each entry stores
 *     the fingerprint, the include path list recorded at the last parse (so
 *     later runs re-fingerprint the dependencies without re-parsing), a
 *     caller-supplied config fingerprint, and the analysis findings as
 *     deep-copied self-contained records. On a re-analysis whose fingerprint
 *     and config fingerprint match, the cached findings are returned and
 *     libclang is not invoked for that unit at all.
 *
 *  3. A per-unit analysis pipeline driver, run only on cache misses:
 *     frontend parse (the include closure is collected during the parse and
 *     recorded with the entry) -> lower into a fresh IR module -> one CFG per
 *     function -> flow-sensitive points-to -> resource model -> ownership
 *     inference -> function summaries -> memory-safety scan with summaries.
 *     The findings of that scan are deep-copied into the cache entry.
 *
 * Units whose parse produces frontend errors are never cached: an
 * unresolvable include is a frontend error, and the unit must be re-analyzed
 * when the missing file later appears.
 *
 * Boundaries (documented scope decisions):
 *  - The cache lives in memory for one process; there is no serialization
 *    or cross-process persistence.
 *  - The granularity is the translation unit. Each unit is analyzed in its
 *    own IR module (the engine's per-module semantics are unchanged), and
 *    the module-wide solvers re-run in full for every analyzed unit; there
 *    is no function-granular caching and no cross-TU linking.
 *  - A config change (contracts, policies) is the caller's dimension: the
 *    caller supplies a nullable 64-bit config fingerprint; entries recorded
 *    under a different fingerprint never hit.
 *  - Cached findings are lean identity records (kind, severity, confidence,
 *    category, function name, primary line, expression). Rendering full
 *    explanations requires a fresh analysis against the live solution.
 */

/* One cached finding: a self-contained deep copy of the observable output
 * of one unit's analysis. `function` and `expression` are owned strings
 * (NULL when the finding carries no such identity). */
typedef struct cg_incr_finding {
    cg_diag_finding_kind_t kind;
    cg_diag_finding_severity_t severity;
    cg_diag_confidence_t confidence;
    cg_diag_category_t category;
    char *function;
    unsigned int line;
    char *expression;
} cg_incr_finding_t;

typedef struct cg_incr_findings {
    cg_incr_finding_t *items;
    size_t count;
} cg_incr_findings_t;

/*
 * Per-phase wall-clock timing of one unit's analysis, in nanoseconds from
 * CLOCK_MONOTONIC. On a cache hit only `total_ns` is meaningful (the cost
 * of the fingerprint check); the phase fields stay zero.
 */
typedef struct cg_incr_timing {
    uint64_t parse_ns;
    uint64_t lower_ns;
    uint64_t cfg_ns;
    uint64_t points_to_ns;
    uint64_t resources_ns;
    uint64_t ownership_ns;
    uint64_t summaries_ns;
    uint64_t scan_ns;
    uint64_t total_ns;
} cg_incr_timing_t;

/* One cache entry; the fields are internal — read them through the accessors
 * below. */
typedef struct cg_incr_entry cg_incr_entry_t;

/*
 * The cache. Fields are public only so the struct is stack-allocatable; the
 * accessors are the sanctioned read path. Entries are keyed by unit file
 * path (linear scan; project-sized workloads). Entries are allocated
 * individually and the array stores pointers, so entries (and the findings
 * results borrowing them) stay valid across array growth.
 */
typedef struct cg_incr_cache {
    cg_incr_entry_t **entries;
    size_t entry_count;
    size_t entry_capacity;
    size_t hit_count;
    size_t miss_count;
} cg_incr_cache_t;

void cg_incr_cache_init(cg_incr_cache_t *cache);
void cg_incr_cache_free(cg_incr_cache_t *cache);

/* Drops every entry (the cache stays usable; counters are NOT reset). */
void cg_incr_cache_invalidate_all(cg_incr_cache_t *cache);

size_t cg_incr_cache_entry_count(const cg_incr_cache_t *cache);
size_t cg_incr_cache_hit_count(const cg_incr_cache_t *cache);
size_t cg_incr_cache_miss_count(const cg_incr_cache_t *cache);

/* The outcome of analyzing one unit. `findings` borrows the cache entry and
 * stays valid until that entry is replaced or the cache is freed. */
typedef struct cg_incr_unit_result {
    const cg_incr_findings_t *findings;
    bool cache_hit;
    cg_incr_timing_t timing;
} cg_incr_unit_result_t;

/*
 * Analyzes one translation unit through `cache`. On a fingerprint and
 * config-fingerprint match the cached findings are returned without parsing;
 * otherwise the full pipeline runs and the entry is stored (replacing any
 * prior entry for the same path). `config_fingerprint` may be NULL (no
 * config dimension). Returns false with a message in `err_buf` when the
 * arguments are invalid or the unit fails to parse/lower/analyze; failed
 * units are never cached.
 */
bool cg_incr_analyze_unit(const cg_translation_unit_t *unit,
                          const cg_contract_registry_t *contracts,
                          const uint64_t *config_fingerprint, cg_incr_cache_t *cache,
                          cg_incr_unit_result_t *out_result, char *err_buf, size_t err_buf_size);

/*
 * Analyzes every unit in `units` (in order) through `cache`, writing one
 * result per unit into the caller-provided `out_results` array. Stops at
 * the first failure and returns false; results for the units analyzed up to
 * that point are filled in.
 */
bool cg_incr_analyze_units(const cg_translation_unit_t *units, size_t unit_count,
                           const cg_contract_registry_t *contracts,
                           const uint64_t *config_fingerprint, cg_incr_cache_t *cache,
                           cg_incr_unit_result_t *out_results, char *err_buf, size_t err_buf_size);

#endif /* CGUARD_INCREMENTAL_H */
