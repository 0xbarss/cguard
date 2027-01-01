#include "../unit/test_harness.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cguard/diagnostic.h"
#include "cguard/incremental.h"
#include "cguard/project.h"

#ifndef CGUARD_TEST_FIXTURES_DIR
#define CGUARD_TEST_FIXTURES_DIR "tests/regression/fixtures"
#endif

/*
 * Incremental analysis regression suite: a small multi-TU fixture project
 * (units a and b include a shared header; unit c does not) analyzed through
 * the incremental driver over temp-dir copies, so the fixtures themselves
 * stay read-only. Pins the acceptance behavior: cold findings match the
 * expected defect set; warm re-analysis is all hits with identical findings;
 * modifying one unit's copy re-analyzes only that unit and the result is
 * identical to a fresh full analysis of the modified tree; modifying the
 * shared header invalidates exactly its includers.
 *
 * Test bodies are flat, assert-dense sequences by design; the cognitive
 * complexity they carry comes from CG_TEST_ASSERT/CG_TEST_RUN expansions,
 * so the check is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

#define INCR_UNIT_COUNT 3

typedef struct incr_project {
    char temp_dir[64];
    char file_bufs[INCR_UNIT_COUNT][128];
    char path_a[128];
    char path_b[128];
    char path_c[128];
    char path_header[128];
    cg_translation_unit_t units[INCR_UNIT_COUNT];
} incr_project_t;

static int cg_make_temp_dir(char *out, size_t out_size) {
    (void)snprintf(out, out_size, "/tmp/cguard_incr_reg_XXXXXX");
    return mkdtemp(out) != NULL ? 0 : -1;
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

static bool cg_append_text(const char *path, const char *text) {
    FILE *file = fopen(path, "ab");
    if (file == NULL) {
        return false;
    }
    bool success = fputs(text, file) != EOF && !ferror(file);
    (void)fclose(file);
    return success;
}

static bool cg_project_setup(incr_project_t *project) {
    if (cg_make_temp_dir(project->temp_dir, sizeof(project->temp_dir)) != 0) {
        return false;
    }
    (void)snprintf(project->path_header, sizeof(project->path_header), "%s/incr_shared.h",
                   project->temp_dir);
    (void)snprintf(project->path_a, sizeof(project->path_a), "%s/incr_a.c", project->temp_dir);
    (void)snprintf(project->path_b, sizeof(project->path_b), "%s/incr_b.c", project->temp_dir);
    (void)snprintf(project->path_c, sizeof(project->path_c), "%s/incr_c.c", project->temp_dir);
    if (!cg_copy_file(CGUARD_TEST_FIXTURES_DIR "/incr_shared.h", project->path_header) ||
        !cg_copy_file(CGUARD_TEST_FIXTURES_DIR "/incr_a.c", project->path_a) ||
        !cg_copy_file(CGUARD_TEST_FIXTURES_DIR "/incr_b.c", project->path_b) ||
        !cg_copy_file(CGUARD_TEST_FIXTURES_DIR "/incr_c.c", project->path_c)) {
        return false;
    }
    static const char *args[] = {"cc", "-std=c17"};
    char *targets[INCR_UNIT_COUNT];
    targets[0] = project->path_a;
    targets[1] = project->path_b;
    targets[2] = project->path_c;
    for (size_t idx = 0; idx < INCR_UNIT_COUNT; idx++) {
        (void)snprintf(project->file_bufs[idx], sizeof(project->file_bufs[idx]), "%s",
                       targets[idx]);
        project->units[idx].file = project->file_bufs[idx];
        project->units[idx].directory = NULL;
        project->units[idx].arguments = (char **)args;
        project->units[idx].argument_count = 2;
    }
    return true;
}

static void cg_project_cleanup(incr_project_t *project) {
    (void)unlink(project->path_a);
    (void)unlink(project->path_b);
    (void)unlink(project->path_c);
    (void)unlink(project->path_header);
    (void)rmdir(project->temp_dir);
}

static bool cg_has_finding(const cg_incr_findings_t *findings, cg_diag_finding_kind_t kind,
                           cg_diag_confidence_t confidence, const char *function,
                           unsigned int line) {
    if (findings == NULL) {
        return false;
    }
    for (size_t idx = 0; idx < findings->count; idx++) {
        const cg_incr_finding_t *finding = &findings->items[idx];
        if (finding->kind == kind && finding->confidence == confidence && finding->line == line &&
            finding->function != NULL && strcmp(finding->function, function) == 0) {
            return true;
        }
    }
    return false;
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

static bool cg_results_identical(const cg_incr_unit_result_t *lhs,
                                 const cg_incr_unit_result_t *rhs) {
    for (size_t idx = 0; idx < INCR_UNIT_COUNT; idx++) {
        if (!cg_findings_identical(lhs[idx].findings, rhs[idx].findings)) {
            return false;
        }
    }
    return true;
}

static int test_incr_cold_findings(cg_test_runner_t *runner) {
    incr_project_t project;
    CG_TEST_ASSERT(runner, cg_project_setup(&project));
    cg_incr_cache_t cache;
    cg_incr_cache_init(&cache);
    cg_incr_unit_result_t results[INCR_UNIT_COUNT];
    char err[256] = {0};
    CG_TEST_ASSERT(runner, cg_incr_analyze_units(project.units, INCR_UNIT_COUNT, NULL, NULL, &cache,
                                                 results, err, sizeof(err)));
    CG_TEST_ASSERT_EQ_INT(runner, 3, (int)cg_incr_cache_miss_count(&cache));
    CG_TEST_ASSERT_EQ_INT(runner, 0, (int)cg_incr_cache_hit_count(&cache));
    /* Unit a: one leak at the allocation site of incr_a_main. */
    CG_TEST_ASSERT(runner, results[0].findings != NULL && results[0].findings->count == 1);
    CG_TEST_ASSERT(runner, cg_has_finding(results[0].findings, CG_DIAG_MEMORY_LEAK,
                                          CG_DIAG_POTENTIAL, "incr_a_main", 9));
    /* Unit b: one proven use-after-free at the use site of incr_b_value. */
    CG_TEST_ASSERT(runner, results[1].findings != NULL && results[1].findings->count == 1);
    CG_TEST_ASSERT(runner, cg_has_finding(results[1].findings, CG_DIAG_USE_AFTER_FREE,
                                          CG_DIAG_PROVEN, "incr_b_value", 11));
    /* Unit c: one leak at the allocation site of incr_c_main. */
    CG_TEST_ASSERT(runner, results[2].findings != NULL && results[2].findings->count == 1);
    CG_TEST_ASSERT(runner, cg_has_finding(results[2].findings, CG_DIAG_MEMORY_LEAK,
                                          CG_DIAG_POTENTIAL, "incr_c_main", 7));
    cg_incr_cache_free(&cache);
    cg_project_cleanup(&project);
    return 0;
}

static int test_incr_warm_identical(cg_test_runner_t *runner) {
    incr_project_t project;
    CG_TEST_ASSERT(runner, cg_project_setup(&project));
    cg_incr_cache_t cache;
    cg_incr_cache_init(&cache);
    cg_incr_unit_result_t cold[INCR_UNIT_COUNT];
    char err[256] = {0};
    CG_TEST_ASSERT(runner, cg_incr_analyze_units(project.units, INCR_UNIT_COUNT, NULL, NULL, &cache,
                                                 cold, err, sizeof(err)));
    cg_incr_unit_result_t warm[INCR_UNIT_COUNT];
    CG_TEST_ASSERT(runner, cg_incr_analyze_units(project.units, INCR_UNIT_COUNT, NULL, NULL, &cache,
                                                 warm, err, sizeof(err)));
    for (size_t idx = 0; idx < INCR_UNIT_COUNT; idx++) {
        CG_TEST_ASSERT(runner, warm[idx].cache_hit);
    }
    CG_TEST_ASSERT_EQ_INT(runner, 3, (int)cg_incr_cache_hit_count(&cache));
    CG_TEST_ASSERT(runner, cg_results_identical(cold, warm));
    cg_incr_cache_free(&cache);
    cg_project_cleanup(&project);
    return 0;
}

static int test_incr_source_modify_identical(cg_test_runner_t *runner) {
    incr_project_t project;
    CG_TEST_ASSERT(runner, cg_project_setup(&project));
    cg_incr_cache_t cache;
    cg_incr_cache_init(&cache);
    cg_incr_unit_result_t cold[INCR_UNIT_COUNT];
    char err[256] = {0};
    CG_TEST_ASSERT(runner, cg_incr_analyze_units(project.units, INCR_UNIT_COUNT, NULL, NULL, &cache,
                                                 cold, err, sizeof(err)));

    /* Modify unit a's copy: one more leaking function. */
    CG_TEST_ASSERT(runner, cg_append_text(project.path_a,
                                          "\nint incr_a_extra(void) {\n"
                                          "    char *buffer = (char *)malloc(INCR_SHARED_SIZE);\n"
                                          "    buffer[0] = 4;\n"
                                          "    return 0;\n"
                                          "}\n"));
    cg_incr_unit_result_t modified[INCR_UNIT_COUNT];
    CG_TEST_ASSERT(runner, cg_incr_analyze_units(project.units, INCR_UNIT_COUNT, NULL, NULL, &cache,
                                                 modified, err, sizeof(err)));
    CG_TEST_ASSERT(runner, !modified[0].cache_hit);
    CG_TEST_ASSERT(runner, modified[1].cache_hit);
    CG_TEST_ASSERT(runner, modified[2].cache_hit);
    CG_TEST_ASSERT(runner, modified[0].findings != NULL && modified[0].findings->count == 2);
    CG_TEST_ASSERT(runner, cg_has_finding(modified[0].findings, CG_DIAG_MEMORY_LEAK,
                                          CG_DIAG_POTENTIAL, "incr_a_extra", 15));

    /* Fresh full analysis of the same modified tree: identical results. */
    cg_incr_cache_t fresh;
    cg_incr_cache_init(&fresh);
    cg_incr_unit_result_t full[INCR_UNIT_COUNT];
    CG_TEST_ASSERT(runner, cg_incr_analyze_units(project.units, INCR_UNIT_COUNT, NULL, NULL, &fresh,
                                                 full, err, sizeof(err)));
    CG_TEST_ASSERT(runner, cg_results_identical(modified, full));

    cg_incr_cache_free(&cache);
    cg_incr_cache_free(&fresh);
    cg_project_cleanup(&project);
    return 0;
}

static int test_incr_header_modify_invalidates_includers(cg_test_runner_t *runner) {
    incr_project_t project;
    CG_TEST_ASSERT(runner, cg_project_setup(&project));
    cg_incr_cache_t cache;
    cg_incr_cache_init(&cache);
    cg_incr_unit_result_t cold[INCR_UNIT_COUNT];
    char err[256] = {0};
    CG_TEST_ASSERT(runner, cg_incr_analyze_units(project.units, INCR_UNIT_COUNT, NULL, NULL, &cache,
                                                 cold, err, sizeof(err)));

    /* Touch the shared header: a semantically inert content change must
     * still invalidate exactly the units that include it. */
    CG_TEST_ASSERT(runner, cg_append_text(project.path_header, "\n/* touched */\n"));
    cg_incr_unit_result_t modified[INCR_UNIT_COUNT];
    CG_TEST_ASSERT(runner, cg_incr_analyze_units(project.units, INCR_UNIT_COUNT, NULL, NULL, &cache,
                                                 modified, err, sizeof(err)));
    CG_TEST_ASSERT(runner, !modified[0].cache_hit);
    CG_TEST_ASSERT(runner, !modified[1].cache_hit);
    CG_TEST_ASSERT(runner, modified[2].cache_hit);
    CG_TEST_ASSERT_EQ_INT(runner, 5, (int)cg_incr_cache_miss_count(&cache));
    CG_TEST_ASSERT_EQ_INT(runner, 1, (int)cg_incr_cache_hit_count(&cache));

    /* The comment changes no analysis result: identical to a fresh run. */
    cg_incr_cache_t fresh;
    cg_incr_cache_init(&fresh);
    cg_incr_unit_result_t full[INCR_UNIT_COUNT];
    CG_TEST_ASSERT(runner, cg_incr_analyze_units(project.units, INCR_UNIT_COUNT, NULL, NULL, &fresh,
                                                 full, err, sizeof(err)));
    CG_TEST_ASSERT(runner, cg_results_identical(modified, full));

    cg_incr_cache_free(&cache);
    cg_incr_cache_free(&fresh);
    cg_project_cleanup(&project);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};

    CG_TEST_RUN(&runner, test_incr_cold_findings);
    CG_TEST_RUN(&runner, test_incr_warm_identical);
    CG_TEST_RUN(&runner, test_incr_source_modify_identical);
    CG_TEST_RUN(&runner, test_incr_header_modify_invalidates_includers);

    (void)printf("test_incremental_regression: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}
// NOLINTEND(readability-function-cognitive-complexity)
