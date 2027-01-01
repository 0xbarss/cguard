#include "../unit/test_harness.h"

#include <dirent.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cguard/incremental.h"
#include "cguard/project.h"

/*
 * Real-project benchmark: the incremental analysis driver over a real-world
 * C corpus.
 *
 * The corpus is provided by the CGUARD_REAL_PROJECT_DIR environment
 * variable and must contain a src/ directory (the benchmark copies src/ and
 * include/ into a temp dir so the original corpus is never modified; all
 * scenarios run on the copy). When the corpus is not configured, the test
 * prints a skip note and passes, keeping the suite green on machines
 * without the corpus.
 *
 * Scenarios (timings measured, not gated — the established bench doctrine):
 *  - cold: fresh cache over the corpus, with the per-phase timing breakdown
 *    aggregated across units (the profiling view);
 *  - determinism: a second fresh-cache run produces identical findings;
 *  - warm: the same cache re-analyzes everything from cache hits, with
 *    identical findings;
 *  - modified: appending a semantically inert comment to one corpus source
 *    invalidates exactly that unit (one miss, the rest hits), and the
 *    result is identical to a fresh full analysis of the modified tree.
 *
 * The benchmark body is a flat, assert-dense sequence by design; the
 * cognitive complexity it carries comes from CG_TEST_ASSERT expansions, so
 * the check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

#define BENCH_REAL_MAX_UNITS 256

typedef struct bench_corpus {
    char temp_dir[64];
    cg_project_t project;
    cg_translation_unit_t units[BENCH_REAL_MAX_UNITS];
    size_t unit_count;
    char include_flag[192];
    char source_flag[192];
    const char *default_args[4];
} bench_corpus_t;

typedef struct bench_phase_totals {
    uint64_t parse_ns;
    uint64_t lower_ns;
    uint64_t cfg_ns;
    uint64_t points_to_ns;
    uint64_t resources_ns;
    uint64_t ownership_ns;
    uint64_t summaries_ns;
    uint64_t scan_ns;
    uint64_t total_ns;
} bench_phase_totals_t;

static void cg_bench_set_err(char *err_buf, size_t err_buf_size, const char *fmt, ...) {
    if (err_buf == NULL || err_buf_size == 0) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    (void)vsnprintf(err_buf, err_buf_size, fmt, args);
    va_end(args);
}

static int cg_make_temp_dir(char *out, size_t out_size) {
    (void)snprintf(out, out_size, "/tmp/cguard_bench_real_XXXXXX");
    return mkdtemp(out) != NULL ? 0 : -1;
}

/* Bounded path join: truncation is detected and reported, never silent. */
static bool cg_join_path(char *out, size_t out_size, const char *dir, const char *name) {
    if (out == NULL || dir == NULL || name == NULL || out_size == 0) {
        return false;
    }
    int written = snprintf(out, out_size, "%s/%s", dir, name);
    return written > 0 && (size_t)written < out_size;
}

static bool cg_copy_file(const char *src, const char *dst) {
    struct stat source_stat;
    if (stat(src, &source_stat) != 0 || !S_ISREG(source_stat.st_mode) || source_stat.st_size < 0) {
        return false;
    }
    size_t source_size = (size_t)source_stat.st_size;
    if (source_size == SIZE_MAX) {
        return false;
    }
    unsigned char *buffer = (unsigned char *)malloc(source_size + 1);
    if (buffer == NULL) {
        return false;
    }
    FILE *source_file = fopen(src, "rb");
    if (source_file == NULL) {
        free(buffer);
        return false;
    }
    size_t read_len = fread(buffer, 1, source_size, source_file);
    bool readable = read_len == source_size && !ferror(source_file);
    (void)fclose(source_file);
    bool copy_ok = false;
    if (readable) {
        FILE *dest_file = fopen(dst, "wb");
        if (dest_file != NULL) {
            copy_ok = source_size == 0 || fwrite(buffer, 1, source_size, dest_file) == source_size;
            (void)fclose(dest_file);
        }
    }
    free(buffer);
    return copy_ok;
}

static bool cg_is_directory(const char *path) {
    struct stat path_stat;
    if (stat(path, &path_stat) != 0) {
        return false;
    }
    return S_ISDIR(path_stat.st_mode);
}

static bool cg_copy_tree(const char *src_dir, const char *dst_dir) {
    if (!cg_is_directory(src_dir)) {
        return false;
    }
    if (mkdir(dst_dir, 0755) != 0) {
        return false;
    }
    DIR *dir = opendir(src_dir);
    if (dir == NULL) {
        return false;
    }
    bool tree_ok = true;
    const struct dirent *entry = NULL;
    while (tree_ok && (entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        char src_child[512];
        char dst_child[512];
        if (!cg_join_path(src_child, sizeof(src_child), src_dir, entry->d_name) ||
            !cg_join_path(dst_child, sizeof(dst_child), dst_dir, entry->d_name)) {
            tree_ok = false;
            break;
        }
        struct stat child_stat;
        if (stat(src_child, &child_stat) != 0) {
            tree_ok = false;
            break;
        }
        if (S_ISDIR(child_stat.st_mode)) {
            tree_ok = cg_copy_tree(src_child, dst_child);
        } else if (S_ISREG(child_stat.st_mode)) {
            tree_ok = cg_copy_file(src_child, dst_child);
        }
    }
    (void)closedir(dir);
    return tree_ok;
}

static void cg_remove_tree(const char *dir) {
    DIR *handle = opendir(dir);
    if (handle == NULL) {
        return;
    }
    const struct dirent *entry = NULL;
    while ((entry = readdir(handle)) != NULL) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        char child[512];
        if (!cg_join_path(child, sizeof(child), dir, entry->d_name)) {
            continue;
        }
        struct stat child_stat;
        if (stat(child, &child_stat) == 0 && S_ISDIR(child_stat.st_mode)) {
            cg_remove_tree(child);
        } else {
            (void)unlink(child);
        }
    }
    (void)closedir(handle);
    (void)rmdir(dir);
}

static bool cg_append_comment(const char *path) {
    FILE *file = fopen(path, "ab");
    if (file == NULL) {
        return false;
    }
    bool success = fputs("\n/* touched */\n", file) != EOF && !ferror(file);
    (void)fclose(file);
    return success;
}

static bool cg_corpus_setup(bench_corpus_t *corpus, const char *project_root, char *err_buf,
                            size_t err_buf_size) {
    char src_root[128];
    (void)snprintf(src_root, sizeof(src_root), "%s/src", project_root);
    if (!cg_is_directory(src_root)) {
        cg_bench_set_err(err_buf, err_buf_size, "corpus root has no src/ directory");
        return false;
    }
    if (cg_make_temp_dir(corpus->temp_dir, sizeof(corpus->temp_dir)) != 0) {
        cg_bench_set_err(err_buf, err_buf_size, "failed to create the temp dir");
        return false;
    }
    char temp_src[128];
    char temp_include[128];
    char include_root[128];
    (void)snprintf(temp_src, sizeof(temp_src), "%s/src", corpus->temp_dir);
    (void)snprintf(temp_include, sizeof(temp_include), "%s/include", corpus->temp_dir);
    (void)snprintf(include_root, sizeof(include_root), "%s/include", project_root);
    if (!cg_copy_tree(src_root, temp_src) ||
        (cg_is_directory(include_root) && !cg_copy_tree(include_root, temp_include))) {
        cg_bench_set_err(err_buf, err_buf_size, "failed to copy the corpus");
        return false;
    }
    (void)snprintf(corpus->include_flag, sizeof(corpus->include_flag), "-I%s", temp_include);
    (void)snprintf(corpus->source_flag, sizeof(corpus->source_flag), "-I%s", temp_src);
    corpus->default_args[0] = "cc";
    corpus->default_args[1] = "-std=c17";
    corpus->default_args[2] = corpus->include_flag;
    corpus->default_args[3] = corpus->source_flag;

    if (!cg_project_discover(temp_src, NULL, &corpus->project, err_buf, err_buf_size)) {
        return false;
    }
    if (corpus->project.unit_count == 0 || corpus->project.unit_count > BENCH_REAL_MAX_UNITS) {
        cg_bench_set_err(err_buf, err_buf_size, "corpus unit count out of range");
        return false;
    }
    corpus->unit_count = corpus->project.unit_count;
    for (size_t idx = 0; idx < corpus->unit_count; idx++) {
        corpus->units[idx].file = corpus->project.units[idx].file;
        corpus->units[idx].directory = corpus->project.units[idx].directory;
        if (corpus->project.units[idx].arguments != NULL) {
            corpus->units[idx].arguments = corpus->project.units[idx].arguments;
            corpus->units[idx].argument_count = corpus->project.units[idx].argument_count;
        } else {
            corpus->units[idx].arguments = (char **)corpus->default_args;
            corpus->units[idx].argument_count = 4;
        }
    }
    return true;
}

static void cg_corpus_cleanup(bench_corpus_t *corpus) {
    cg_project_free(&corpus->project);
    cg_remove_tree(corpus->temp_dir);
}

static void cg_aggregate_timings(const cg_incr_unit_result_t *results, size_t count,
                                 bench_phase_totals_t *totals) {
    memset(totals, 0, sizeof(*totals));
    for (size_t idx = 0; idx < count; idx++) {
        totals->parse_ns += results[idx].timing.parse_ns;
        totals->lower_ns += results[idx].timing.lower_ns;
        totals->cfg_ns += results[idx].timing.cfg_ns;
        totals->points_to_ns += results[idx].timing.points_to_ns;
        totals->resources_ns += results[idx].timing.resources_ns;
        totals->ownership_ns += results[idx].timing.ownership_ns;
        totals->summaries_ns += results[idx].timing.summaries_ns;
        totals->scan_ns += results[idx].timing.scan_ns;
        totals->total_ns += results[idx].timing.total_ns;
    }
}

static bool cg_findings_identical(const cg_incr_findings_t *lhs, const cg_incr_findings_t *rhs) {
    if (lhs == NULL || rhs == NULL || lhs->count != rhs->count) {
        return false;
    }
    for (size_t idx = 0; idx < lhs->count; idx++) {
        if (lhs->items[idx].kind != rhs->items[idx].kind ||
            lhs->items[idx].severity != rhs->items[idx].severity ||
            lhs->items[idx].confidence != rhs->items[idx].confidence ||
            lhs->items[idx].category != rhs->items[idx].category ||
            lhs->items[idx].line != rhs->items[idx].line) {
            return false;
        }
        const char *lhs_fn = lhs->items[idx].function;
        const char *rhs_fn = rhs->items[idx].function;
        if ((lhs_fn == NULL) != (rhs_fn == NULL) ||
            (lhs_fn != NULL && strcmp(lhs_fn, rhs_fn) != 0)) {
            return false;
        }
        const char *lhs_expr = lhs->items[idx].expression;
        const char *rhs_expr = rhs->items[idx].expression;
        if ((lhs_expr == NULL) != (rhs_expr == NULL) ||
            (lhs_expr != NULL && strcmp(lhs_expr, rhs_expr) != 0)) {
            return false;
        }
    }
    return true;
}

static bool cg_results_identical(const cg_incr_unit_result_t *lhs, const cg_incr_unit_result_t *rhs,
                                 size_t count) {
    for (size_t idx = 0; idx < count; idx++) {
        if (!cg_findings_identical(lhs[idx].findings, rhs[idx].findings)) {
            return false;
        }
    }
    return true;
}

static size_t cg_total_findings(const cg_incr_unit_result_t *results, size_t count) {
    size_t total = 0;
    for (size_t idx = 0; idx < count; idx++) {
        if (results[idx].findings != NULL) {
            total += results[idx].findings->count;
        }
    }
    return total;
}

static void cg_print_phase_line(const char *label, const bench_phase_totals_t *totals) {
    (void)fprintf(stdout,
                  "bench_real_project: %s total_us=%.0f parse_us=%.0f lower_us=%.0f cfg_us=%.0f "
                  "points_to_us=%.0f resources_us=%.0f ownership_us=%.0f summaries_us=%.0f "
                  "scan_us=%.0f\n",
                  label, (double)totals->total_ns / 1000.0, (double)totals->parse_ns / 1000.0,
                  (double)totals->lower_ns / 1000.0, (double)totals->cfg_ns / 1000.0,
                  (double)totals->points_to_ns / 1000.0, (double)totals->resources_ns / 1000.0,
                  (double)totals->ownership_ns / 1000.0, (double)totals->summaries_ns / 1000.0,
                  (double)totals->scan_ns / 1000.0);
}

static int bench_real_project(cg_test_runner_t *runner) {
    const char *project_root = getenv("CGUARD_REAL_PROJECT_DIR");
    if (project_root == NULL || project_root[0] == '\0') {
        (void)fprintf(stdout,
                      "bench_real_project: SKIPPED (set CGUARD_REAL_PROJECT_DIR to a C project "
                      "root containing src/)\n");
        return 0;
    }
    bench_corpus_t corpus;
    memset(&corpus, 0, sizeof(corpus));
    char err[256] = {0};
    CG_TEST_ASSERT(runner, cg_corpus_setup(&corpus, project_root, err, sizeof(err)));
    (void)fprintf(stdout, "bench_real_project: corpus=%s units=%zu\n", project_root,
                  corpus.unit_count);

    /* --- Cold run with the phase breakdown, plus the determinism check. --- */
    cg_incr_cache_t cold_cache;
    cg_incr_cache_init(&cold_cache);
    cg_incr_unit_result_t cold[BENCH_REAL_MAX_UNITS];
    CG_TEST_ASSERT(runner, cg_incr_analyze_units(corpus.units, corpus.unit_count, NULL, NULL,
                                                 &cold_cache, cold, err, sizeof(err)));
    bench_phase_totals_t cold_totals;
    cg_aggregate_timings(cold, corpus.unit_count, &cold_totals);
    cg_print_phase_line("cold", &cold_totals);

    cg_incr_cache_t fresh_cache;
    cg_incr_cache_init(&fresh_cache);
    cg_incr_unit_result_t fresh[BENCH_REAL_MAX_UNITS];
    CG_TEST_ASSERT(runner, cg_incr_analyze_units(corpus.units, corpus.unit_count, NULL, NULL,
                                                 &fresh_cache, fresh, err, sizeof(err)));
    CG_TEST_ASSERT(runner, cg_results_identical(cold, fresh, corpus.unit_count));
    cg_incr_cache_free(&fresh_cache);

    /* --- Warm run: everything from cache, identical findings. --- */
    cg_incr_unit_result_t warm[BENCH_REAL_MAX_UNITS];
    CG_TEST_ASSERT(runner, cg_incr_analyze_units(corpus.units, corpus.unit_count, NULL, NULL,
                                                 &cold_cache, warm, err, sizeof(err)));
    bool all_hits = true;
    for (size_t idx = 0; idx < corpus.unit_count; idx++) {
        all_hits = all_hits && warm[idx].cache_hit;
    }
    CG_TEST_ASSERT(runner, all_hits);
    CG_TEST_ASSERT(runner, cg_results_identical(cold, warm, corpus.unit_count));
    bench_phase_totals_t warm_totals;
    cg_aggregate_timings(warm, corpus.unit_count, &warm_totals);
    double speedup = cold_totals.total_ns > 0
                         ? (double)cold_totals.total_ns / (double)warm_totals.total_ns
                         : 0.0;
    (void)fprintf(stdout, "bench_real_project: warm total_us=%.0f speedup=%.1fx hits=%zu\n",
                  (double)warm_totals.total_ns / 1000.0, speedup,
                  cg_incr_cache_hit_count(&cold_cache));

    /* --- Modified run: one inert comment, exactly one miss. --- */
    CG_TEST_ASSERT(runner, cg_append_comment(corpus.units[0].file));
    size_t misses_before = cg_incr_cache_miss_count(&cold_cache);
    size_t hits_before = cg_incr_cache_hit_count(&cold_cache);
    cg_incr_unit_result_t modified[BENCH_REAL_MAX_UNITS];
    CG_TEST_ASSERT(runner, cg_incr_analyze_units(corpus.units, corpus.unit_count, NULL, NULL,
                                                 &cold_cache, modified, err, sizeof(err)));
    CG_TEST_ASSERT(runner, !modified[0].cache_hit);
    for (size_t idx = 1; idx < corpus.unit_count; idx++) {
        CG_TEST_ASSERT(runner, modified[idx].cache_hit);
    }
    CG_TEST_ASSERT_EQ_INT(runner, 1, (int)(cg_incr_cache_miss_count(&cold_cache) - misses_before));
    CG_TEST_ASSERT_EQ_INT(runner, (int)(corpus.unit_count - 1),
                          (int)(cg_incr_cache_hit_count(&cold_cache) - hits_before));

    /* The modified tree's fresh full analysis: identical results. */
    cg_incr_cache_t modified_fresh;
    cg_incr_cache_init(&modified_fresh);
    cg_incr_unit_result_t modified_full[BENCH_REAL_MAX_UNITS];
    CG_TEST_ASSERT(runner, cg_incr_analyze_units(corpus.units, corpus.unit_count, NULL, NULL,
                                                 &modified_fresh, modified_full, err, sizeof(err)));
    CG_TEST_ASSERT(runner, cg_results_identical(modified, modified_full, corpus.unit_count));
    cg_incr_cache_free(&modified_fresh);
    bench_phase_totals_t modified_totals;
    cg_aggregate_timings(modified, corpus.unit_count, &modified_totals);
    cg_print_phase_line("modified", &modified_totals);

    (void)fprintf(stdout, "bench_real_project: findings=%zu\n",
                  cg_total_findings(cold, corpus.unit_count));

    cg_incr_cache_free(&cold_cache);
    cg_corpus_cleanup(&corpus);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};

    CG_TEST_RUN(&runner, bench_real_project);

    (void)printf("bench_real_project: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}
// NOLINTEND(readability-function-cognitive-complexity)
