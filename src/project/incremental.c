#include "cguard/incremental.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "cguard/analysis.h"
#include "cguard/cfg.h"
#include "cguard/contracts.h"
#include "cguard/diagnostic.h"
#include "cguard/frontend.h"
#include "cguard/ir.h"
#include "cguard/memory_safety.h"
#include "cguard/ownership.h"
#include "cguard/project.h"
#include "cguard/summaries.h"

#include "project_internal.h"

/* --- FNV-1a 64 content fingerprinting --- */

#define CG_INCR_FNV_OFFSET ((uint64_t)14695981039346656037ULL)
#define CG_INCR_FNV_PRIME ((uint64_t)1099511628211ULL)

static uint64_t cg_incr_fnb_begin(void) {
    return CG_INCR_FNV_OFFSET;
}

static uint64_t cg_incr_fnb_bytes(uint64_t hash, const void *data, size_t len) {
    const unsigned char *bytes = (const unsigned char *)data;
    for (size_t idx = 0; idx < len; idx++) {
        hash ^= (uint64_t)bytes[idx];
        hash *= CG_INCR_FNV_PRIME;
    }
    return hash;
}

/* Folds a string (NUL included as a separator) or a NULL marker. */
static uint64_t cg_incr_fnb_str(uint64_t hash, const char *str) {
    if (str == NULL) {
        return cg_incr_fnb_bytes(hash, "\x01", 1);
    }
    return cg_incr_fnb_bytes(hash, str, strlen(str) + 1);
}

static bool cg_incr_fingerprint_file(const char *path, uint64_t *out_hash) {
    if (path == NULL || out_hash == NULL) {
        return false;
    }
    struct stat file_stat;
    if (stat(path, &file_stat) != 0 || !S_ISREG(file_stat.st_mode) || file_stat.st_size < 0) {
        return false;
    }
    size_t file_size = (size_t)file_stat.st_size;
    if (file_size == SIZE_MAX) {
        return false;
    }
    unsigned char *buffer = (unsigned char *)malloc(file_size + 1);
    if (buffer == NULL) {
        return false;
    }
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        free(buffer);
        return false;
    }
    size_t read_len = fread(buffer, 1, file_size, file);
    bool readable = read_len == file_size && !ferror(file);
    (void)fclose(file);
    uint64_t hash = cg_incr_fnb_begin();
    if (readable) {
        hash = cg_incr_fnb_bytes(hash, buffer, read_len);
    }
    free(buffer);
    if (!readable) {
        return false;
    }
    *out_hash = hash;
    return true;
}

static uint64_t cg_incr_fingerprint_arguments(uint64_t hash, const cg_translation_unit_t *unit) {
    hash = cg_incr_fnb_str(hash, unit->directory);
    hash = cg_incr_fnb_bytes(hash, &unit->argument_count, sizeof(unit->argument_count));
    for (size_t idx = 0; idx < unit->argument_count; idx++) {
        const char *arg = unit->arguments != NULL ? unit->arguments[idx] : NULL;
        hash = cg_incr_fnb_str(hash, arg);
    }
    return hash;
}

/*
 * Computes the unit fingerprint from the current file contents. Every
 * recorded include must be readable and hashable; one unreadable input
 * fails the whole check, which callers treat as a cache miss (the
 * conservative direction: re-analyze rather than serve a possibly stale
 * result).
 */
static bool cg_incr_fingerprint_unit(const cg_translation_unit_t *unit,
                                     const char *const *include_paths, size_t include_count,
                                     uint64_t *out_fingerprint) {
    if (unit == NULL || unit->file == NULL || out_fingerprint == NULL) {
        return false;
    }
    uint64_t hash = cg_incr_fingerprint_arguments(cg_incr_fnb_begin(), unit);
    uint64_t source_hash = 0;
    if (!cg_incr_fingerprint_file(unit->file, &source_hash)) {
        return false;
    }
    hash = cg_incr_fnb_bytes(hash, &source_hash, sizeof(source_hash));
    hash = cg_incr_fnb_bytes(hash, &include_count, sizeof(include_count));
    for (size_t idx = 0; idx < include_count; idx++) {
        hash = cg_incr_fnb_str(hash, include_paths[idx]);
        uint64_t dependency_hash = 0;
        if (!cg_incr_fingerprint_file(include_paths[idx], &dependency_hash)) {
            return false;
        }
        hash = cg_incr_fnb_bytes(hash, &dependency_hash, sizeof(dependency_hash));
    }
    *out_fingerprint = hash;
    return true;
}

static uint64_t cg_incr_now_ns(void) {
    struct timespec now;
    /* CLOCK_MONOTONIC comes from <time.h> under _POSIX_C_SOURCE (set for this
     * target); the include cleaner does not evaluate feature macros. */
    (void)clock_gettime(CLOCK_MONOTONIC, &now); // NOLINT(misc-include-cleaner)
    return ((uint64_t)now.tv_sec * 1000000000ULL) + (uint64_t)now.tv_nsec;
}

/* --- Cache entries --- */

struct cg_incr_entry {
    char *file;
    uint64_t fingerprint;
    bool has_config;
    uint64_t config_fingerprint;
    /* Include path list recorded at the last parse; the fingerprint check
     * re-hashes these files without re-parsing. */
    char **include_paths;
    size_t include_count;
    cg_incr_findings_t findings;
};

static cg_incr_entry_t *cg_incr_entry_find(cg_incr_cache_t *cache, const char *file) {
    if (cache == NULL || file == NULL) {
        return NULL;
    }
    for (size_t idx = 0; idx < cache->entry_count; idx++) {
        if (strcmp(cache->entries[idx]->file, file) == 0) {
            return cache->entries[idx];
        }
    }
    return NULL;
}

static cg_incr_entry_t *cg_incr_entry_append(cg_incr_cache_t *cache, const char *file) {
    if (cache == NULL || file == NULL) {
        return NULL;
    }
    if (cache->entry_count == cache->entry_capacity) {
        size_t next_capacity = cache->entry_capacity == 0 ? 8U : cache->entry_capacity * 2U;
        cg_incr_entry_t **resized =
            (cg_incr_entry_t **)realloc((void *)cache->entries, next_capacity * sizeof(*resized));
        if (resized == NULL) {
            return NULL;
        }
        cache->entries = resized;
        cache->entry_capacity = next_capacity;
    }
    /* Entries are allocated individually: growing the pointer array must
     * never move an entry, or results borrowing one would dangle. */
    cg_incr_entry_t *entry = (cg_incr_entry_t *)calloc(1, sizeof(*entry));
    if (entry == NULL) {
        return NULL;
    }
    entry->file = cg_strdup(file);
    if (entry->file == NULL) {
        free(entry);
        return NULL;
    }
    cache->entries[cache->entry_count] = entry;
    cache->entry_count++;
    return entry;
}

static void cg_incr_findings_clear(cg_incr_findings_t *findings) {
    if (findings == NULL) {
        return;
    }
    for (size_t idx = 0; idx < findings->count; idx++) {
        free(findings->items[idx].function);
        free(findings->items[idx].expression);
    }
    free(findings->items);
    findings->items = NULL;
    findings->count = 0;
}

static void cg_incr_entry_release(cg_incr_entry_t *entry) {
    if (entry == NULL) {
        return;
    }
    for (size_t idx = 0; idx < entry->include_count; idx++) {
        free(entry->include_paths[idx]);
    }
    free((void *)entry->include_paths);
    entry->include_paths = NULL;
    entry->include_count = 0;
    cg_incr_findings_clear(&entry->findings);
}

static void cg_incr_entry_destroy(cg_incr_entry_t *entry) {
    if (entry == NULL) {
        return;
    }
    free(entry->file);
    entry->file = NULL;
    cg_incr_entry_release(entry);
    free(entry);
}

void cg_incr_cache_init(cg_incr_cache_t *cache) {
    if (cache == NULL) {
        return;
    }
    cache->entries = NULL;
    cache->entry_count = 0;
    cache->entry_capacity = 0;
    cache->hit_count = 0;
    cache->miss_count = 0;
}

void cg_incr_cache_free(cg_incr_cache_t *cache) {
    if (cache == NULL) {
        return;
    }
    for (size_t idx = 0; idx < cache->entry_count; idx++) {
        cg_incr_entry_destroy(cache->entries[idx]);
    }
    free((void *)cache->entries);
    cg_incr_cache_init(cache);
}

void cg_incr_cache_invalidate_all(cg_incr_cache_t *cache) {
    if (cache == NULL) {
        return;
    }
    for (size_t idx = 0; idx < cache->entry_count; idx++) {
        cg_incr_entry_destroy(cache->entries[idx]);
        cache->entries[idx] = NULL;
    }
    cache->entry_count = 0;
}

size_t cg_incr_cache_entry_count(const cg_incr_cache_t *cache) {
    return cache != NULL ? cache->entry_count : 0;
}

size_t cg_incr_cache_hit_count(const cg_incr_cache_t *cache) {
    return cache != NULL ? cache->hit_count : 0;
}

size_t cg_incr_cache_miss_count(const cg_incr_cache_t *cache) {
    return cache != NULL ? cache->miss_count : 0;
}

/* --- Findings deep copy --- */

static bool cg_incr_copy_findings(const cg_diag_report_t *report, const cg_ir_module_t *module,
                                  cg_incr_findings_t *out) {
    out->items = NULL;
    out->count = 0;
    if (report == NULL) {
        return true;
    }
    size_t finding_count = report->finding_count;
    if (finding_count == 0) {
        return true;
    }
    out->items = (cg_incr_finding_t *)calloc(finding_count, sizeof(cg_incr_finding_t));
    if (out->items == NULL) {
        return false;
    }
    for (size_t idx = 0; idx < finding_count; idx++) {
        const cg_diag_finding_t *finding = &report->findings[idx];
        out->items[idx].kind = finding->kind;
        out->items[idx].severity = finding->severity;
        out->items[idx].confidence = finding->confidence;
        out->items[idx].category = finding->category;
        out->items[idx].line = finding->location.begin.line;
        out->count = idx + 1;
        if (finding->function < cg_ir_module_function_count(module)) {
            cg_ir_function_t *function = cg_ir_module_function_at(module, finding->function);
            if (function != NULL && function->name != NULL) {
                out->items[idx].function = cg_strdup(function->name);
                if (out->items[idx].function == NULL) {
                    return false;
                }
            }
        }
        if (finding->expression != NULL) {
            out->items[idx].expression = cg_strdup(finding->expression);
            if (out->items[idx].expression == NULL) {
                return false;
            }
        }
    }
    return true;
}

/* --- Per-unit pipeline driver (cache-miss path) --- */

/*
 * The driver body is a flat, single-exit sequence by design (the systems
 * discipline's goto-cleanup shape); the complexity it carries comes from the
 * per-stage NULL/error checks, so the check is scoped out for this function.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)
static bool cg_incr_run_pipeline(const cg_translation_unit_t *unit,
                                 const cg_contract_registry_t *contracts,
                                 cg_frontend_unit_t *unit_out, cg_incr_findings_t *findings_out,
                                 cg_incr_timing_t *timing, char *err_buf, size_t err_buf_size) {
    bool success = false;
    cg_ir_module_t *module = NULL;
    cg_cfg_t **cfgs = NULL;
    cg_pt_flow_solution_t *points_to = NULL;
    cg_resource_solution_t *resources = NULL;
    cg_own_solution_t *ownership = NULL;
    cg_sum_solution_t *summaries = NULL;
    cg_diag_report_t *report = NULL;
    size_t cfg_count = 0;

    uint64_t total_start = cg_incr_now_ns();
    uint64_t phase_start = total_start;

    if (!cg_frontend_parse_unit(unit, unit_out, err_buf, err_buf_size)) {
        goto cleanup;
    }
    timing->parse_ns = cg_incr_now_ns() - phase_start;
    phase_start = cg_incr_now_ns();

    if (unit_out->has_errors) {
        cg_set_err(err_buf, err_buf_size, "frontend errors in '%s'; unit not analyzed",
                   unit->file != NULL ? unit->file : "(null)");
        goto cleanup;
    }

    module = cg_ir_module_new();
    if (module == NULL || !cg_frontend_lower_unit(unit_out, module, err_buf, err_buf_size)) {
        if (err_buf != NULL && err_buf_size > 0 && err_buf[0] == '\0') {
            cg_set_err(err_buf, err_buf_size, "failed to lower '%s'",
                       unit->file != NULL ? unit->file : "(null)");
        }
        goto cleanup;
    }
    timing->lower_ns = cg_incr_now_ns() - phase_start;
    phase_start = cg_incr_now_ns();

    size_t function_count = cg_ir_module_function_count(module);
    cfgs = (cg_cfg_t **)calloc(function_count + 1, sizeof(cg_cfg_t *));
    if (cfgs == NULL) {
        cg_set_err(err_buf, err_buf_size, "out of memory building CFG array");
        goto cleanup;
    }
    for (size_t idx = 0; idx < function_count; idx++) {
        cg_ir_function_t *function = cg_ir_module_function_at(module, idx);
        cfgs[idx] = function != NULL ? cg_cfg_build(function) : NULL;
        if (cfgs[idx] == NULL) {
            cg_set_err(err_buf, err_buf_size, "failed to build CFG for a function of '%s'",
                       unit->file != NULL ? unit->file : "(null)");
            goto cleanup;
        }
        cfg_count++;
    }
    timing->cfg_ns = cg_incr_now_ns() - phase_start;
    phase_start = cg_incr_now_ns();

    points_to = cg_pt_solve_flow(module, (const cg_cfg_t *const *)cfgs, cfg_count, contracts);
    if (points_to == NULL) {
        cg_set_err(err_buf, err_buf_size, "points-to solve failed for '%s'",
                   unit->file != NULL ? unit->file : "(null)");
        goto cleanup;
    }
    timing->points_to_ns = cg_incr_now_ns() - phase_start;
    phase_start = cg_incr_now_ns();

    resources = cg_resource_solve(points_to, contracts);
    if (resources == NULL) {
        cg_set_err(err_buf, err_buf_size, "resource solve failed for '%s'",
                   unit->file != NULL ? unit->file : "(null)");
        goto cleanup;
    }
    timing->resources_ns = cg_incr_now_ns() - phase_start;
    phase_start = cg_incr_now_ns();

    ownership = cg_own_solve(resources);
    if (ownership == NULL) {
        cg_set_err(err_buf, err_buf_size, "ownership solve failed for '%s'",
                   unit->file != NULL ? unit->file : "(null)");
        goto cleanup;
    }
    timing->ownership_ns = cg_incr_now_ns() - phase_start;
    phase_start = cg_incr_now_ns();

    summaries =
        cg_sum_solve(module, (const cg_cfg_t *const *)cfgs, cfg_count, resources, contracts);
    if (summaries == NULL) {
        cg_set_err(err_buf, err_buf_size, "summary solve failed for '%s'",
                   unit->file != NULL ? unit->file : "(null)");
        goto cleanup;
    }
    timing->summaries_ns = cg_incr_now_ns() - phase_start;
    phase_start = cg_incr_now_ns();

    report = cg_memory_safety_scan_with_summaries(ownership, summaries);
    if (report == NULL) {
        cg_set_err(err_buf, err_buf_size, "memory-safety scan failed for '%s'",
                   unit->file != NULL ? unit->file : "(null)");
        goto cleanup;
    }
    timing->scan_ns = cg_incr_now_ns() - phase_start;

    if (!cg_incr_copy_findings(report, module, findings_out)) {
        cg_set_err(err_buf, err_buf_size, "out of memory copying findings for '%s'",
                   unit->file != NULL ? unit->file : "(null)");
        goto cleanup;
    }

    success = true;

cleanup:
    timing->total_ns = cg_incr_now_ns() - total_start;
    if (report != NULL) {
        cg_diag_report_free(report);
    }
    if (summaries != NULL) {
        cg_sum_solution_free(summaries);
    }
    if (ownership != NULL) {
        cg_own_solution_free(ownership);
    }
    if (resources != NULL) {
        cg_resource_solution_free(resources);
    }
    if (points_to != NULL) {
        cg_pt_flow_solution_free(points_to);
    }
    if (cfgs != NULL) {
        for (size_t idx = 0; idx < cfg_count; idx++) {
            if (cfgs[idx] != NULL) {
                cg_cfg_free(cfgs[idx]);
            }
        }
        free((void *)cfgs);
    }
    if (module != NULL) {
        cg_ir_module_free(module);
    }
    return success;
}
// NOLINTEND(readability-function-cognitive-complexity)

/* --- Public entry points --- */

/* The hit-check and store paths are a flat, assert-free sequence; the
 * complexity comes from the error unwind branches, so the check is scoped
 * out for this function. */
// NOLINTBEGIN(readability-function-cognitive-complexity)
bool cg_incr_analyze_unit(const cg_translation_unit_t *unit,
                          const cg_contract_registry_t *contracts,
                          const uint64_t *config_fingerprint, cg_incr_cache_t *cache,
                          cg_incr_unit_result_t *out_result, char *err_buf, size_t err_buf_size) {
    if (unit == NULL || cache == NULL || out_result == NULL || unit->file == NULL) {
        cg_set_err(err_buf, err_buf_size, "invalid incremental analysis arguments");
        return false;
    }

    uint64_t hit_start = cg_incr_now_ns();
    cg_incr_entry_t *entry = cg_incr_entry_find(cache, unit->file);
    bool config_matches =
        entry != NULL && entry->has_config == (config_fingerprint != NULL) &&
        (config_fingerprint == NULL || entry->config_fingerprint == *config_fingerprint);
    if (entry != NULL && config_matches) {
        uint64_t fingerprint = 0;
        if (cg_incr_fingerprint_unit(unit, (const char *const *)entry->include_paths,
                                     entry->include_count, &fingerprint) &&
            fingerprint == entry->fingerprint) {
            cache->hit_count++;
            out_result->findings = &entry->findings;
            out_result->cache_hit = true;
            memset(&out_result->timing, 0, sizeof(out_result->timing));
            out_result->timing.total_ns = cg_incr_now_ns() - hit_start;
            return true;
        }
    }
    cache->miss_count++;

    cg_frontend_unit_t parsed;
    cg_frontend_unit_init(&parsed);
    cg_incr_findings_t findings;
    memset(&findings, 0, sizeof(findings));
    cg_incr_timing_t timing;
    memset(&timing, 0, sizeof(timing));

    if (!cg_incr_run_pipeline(unit, contracts, &parsed, &findings, &timing, err_buf,
                              err_buf_size)) {
        cg_frontend_unit_free(&parsed);
        cg_incr_findings_clear(&findings);
        return false;
    }

    bool entry_appended = false;
    if (entry == NULL) {
        entry = cg_incr_entry_append(cache, unit->file);
        if (entry == NULL) {
            cg_frontend_unit_free(&parsed);
            cg_incr_findings_clear(&findings);
            cg_set_err(err_buf, err_buf_size, "out of memory storing cache entry");
            return false;
        }
        entry_appended = true;
    } else {
        cg_incr_entry_release(entry);
    }

    bool store_ok = true;
    entry->fingerprint = 0;
    if (!cg_incr_fingerprint_unit(unit, (const char *const *)parsed.includes, parsed.include_count,
                                  &entry->fingerprint)) {
        /* The inputs just parsed are unreadable: store the entry without a
         * fingerprint so every later check misses and re-analyzes. */
        entry->fingerprint = 0;
    }
    entry->has_config = config_fingerprint != NULL;
    entry->config_fingerprint = config_fingerprint != NULL ? *config_fingerprint : 0;
    if (parsed.include_count > 0) {
        entry->include_paths = (char **)calloc(parsed.include_count, sizeof(char *));
        if (entry->include_paths == NULL) {
            store_ok = false;
        } else {
            for (size_t idx = 0; idx < parsed.include_count && store_ok; idx++) {
                entry->include_paths[idx] = cg_strdup(parsed.includes[idx]);
                if (entry->include_paths[idx] == NULL) {
                    store_ok = false;
                }
            }
            if (store_ok) {
                entry->include_count = parsed.include_count;
            }
        }
    }
    if (!store_ok) {
        if (entry_appended) {
            cg_incr_entry_destroy(entry);
            cache->entry_count--;
            cache->entries[cache->entry_count] = NULL;
        } else {
            cg_incr_entry_release(entry);
        }
        cg_frontend_unit_free(&parsed);
        cg_incr_findings_clear(&findings);
        cg_set_err(err_buf, err_buf_size, "out of memory recording include paths");
        return false;
    }
    entry->findings = findings;
    findings.items = NULL;
    findings.count = 0;

    cg_frontend_unit_free(&parsed);

    out_result->findings = &entry->findings;
    out_result->cache_hit = false;
    out_result->timing = timing;
    return true;
}
// NOLINTEND(readability-function-cognitive-complexity)

bool cg_incr_analyze_units(const cg_translation_unit_t *units, size_t unit_count,
                           const cg_contract_registry_t *contracts,
                           const uint64_t *config_fingerprint, cg_incr_cache_t *cache,
                           cg_incr_unit_result_t *out_results, char *err_buf, size_t err_buf_size) {
    if ((units == NULL && unit_count > 0) || out_results == NULL) {
        cg_set_err(err_buf, err_buf_size, "invalid incremental analysis arguments");
        return false;
    }
    for (size_t idx = 0; idx < unit_count; idx++) {
        if (!cg_incr_analyze_unit(&units[idx], contracts, config_fingerprint, cache,
                                  &out_results[idx], err_buf, err_buf_size)) {
            return false;
        }
    }
    return true;
}
