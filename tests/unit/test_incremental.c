#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cguard/diagnostic.h"
#include "cguard/frontend.h"
#include "cguard/incremental.h"
#include "cguard/project.h"
#include "test_harness.h"

#ifndef CGUARD_TEST_FIXTURES_DIR
#define CGUARD_TEST_FIXTURES_DIR "tests/fixtures"
#endif

/*
 * Incremental-layer unit tests: include-closure collection, the fingerprint
 * cache hit/miss cycle (source change, header change, argument change), the
 * config-fingerprint gate, and the never-cache-error-units rule with its
 * recovery when a missing include file appears.
 *
 * Test bodies are flat, assert-dense sequences by design; the cognitive
 * complexity they carry comes from CG_TEST_ASSERT expansions, so the check
 * is scoped out for this file only.
 */
// NOLINTBEGIN(readability-function-cognitive-complexity)

static int cg_make_temp_dir(char *out, size_t out_size) {
    (void)snprintf(out, out_size, "/tmp/cguard_incr_unit_XXXXXX");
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

static bool cg_write_text(const char *path, const char *text) {
    FILE *file = fopen(path, "wb");
    if (file == NULL) {
        return false;
    }
    bool success = fputs(text, file) != EOF && !ferror(file);
    (void)fclose(file);
    return success;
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

static cg_translation_unit_t cg_unit_in(char *file_buf, size_t file_buf_size, const char *temp_dir,
                                        const char *name) {
    (void)snprintf(file_buf, file_buf_size, "%s/%s", temp_dir, name);
    /* Static storage: the returned unit outlives this function's frame. */
    static const char *args[] = {"cc", "-std=c17"};
    cg_translation_unit_t unit = {
        .file = file_buf,
        .directory = NULL,
        .arguments = (char **)args,
        .argument_count = 2,
    };
    return unit;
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

static int test_incr_includes_collected(cg_test_runner_t *runner) {
    char fixture[512];
    (void)snprintf(fixture, sizeof(fixture), "%s/incremental_dep.c", CGUARD_TEST_FIXTURES_DIR);
    const char *args[] = {"cc", "-std=c17"};
    cg_translation_unit_t unit = {
        .file = fixture,
        .directory = NULL,
        .arguments = (char **)args,
        .argument_count = 2,
    };
    cg_frontend_unit_t parsed;
    cg_frontend_unit_init(&parsed);
    char err[256] = {0};
    CG_TEST_ASSERT(runner, cg_frontend_parse_unit(&unit, &parsed, err, sizeof(err)));
    CG_TEST_ASSERT(runner, !parsed.has_errors);
    /* The closure is exactly the source file and the local header: sorted,
     * deduplicated, and owned by the unit. */
    CG_TEST_ASSERT_EQ_INT(runner, 2, (int)parsed.include_count);
    CG_TEST_ASSERT(runner, parsed.include_count == 2 &&
                               strstr(parsed.includes[0], "incremental_dep.c") != NULL &&
                               strstr(parsed.includes[1], "incremental_dep.h") != NULL);
    CG_TEST_ASSERT(runner, strcmp(parsed.includes[0], parsed.includes[1]) < 0);
    cg_frontend_unit_free(&parsed);
    return 0;
}

static int test_incr_hit_miss_cycle(cg_test_runner_t *runner) {
    char temp_dir[64];
    CG_TEST_ASSERT(runner, cg_make_temp_dir(temp_dir, sizeof(temp_dir)) == 0);
    char header_path[128];
    char source_path[128];
    (void)snprintf(header_path, sizeof(header_path), "%s/incremental_dep.h", temp_dir);
    (void)snprintf(source_path, sizeof(source_path), "%s/incremental_dep.c", temp_dir);
    CG_TEST_ASSERT(runner,
                   cg_copy_file(CGUARD_TEST_FIXTURES_DIR "/incremental_dep.h", header_path));
    CG_TEST_ASSERT(runner,
                   cg_copy_file(CGUARD_TEST_FIXTURES_DIR "/incremental_dep.c", source_path));

    cg_incr_cache_t cache;
    cg_incr_cache_init(&cache);
    char file_buf[128];
    cg_translation_unit_t unit =
        cg_unit_in(file_buf, sizeof(file_buf), temp_dir, "incremental_dep.c");
    char err[256] = {0};

    /* Cold: miss, full analysis, the fixture's single leak pinned. */
    cg_incr_unit_result_t cold;
    CG_TEST_ASSERT(runner,
                   cg_incr_analyze_unit(&unit, NULL, NULL, &cache, &cold, err, sizeof(err)));
    CG_TEST_ASSERT(runner, !cold.cache_hit);
    CG_TEST_ASSERT_EQ_INT(runner, 1, (int)cg_incr_cache_entry_count(&cache));
    CG_TEST_ASSERT_EQ_INT(runner, 1, (int)cg_incr_cache_miss_count(&cache));
    CG_TEST_ASSERT_EQ_INT(runner, 0, (int)cg_incr_cache_hit_count(&cache));
    CG_TEST_ASSERT(runner, cold.findings != NULL && cold.findings->count == 1);
    CG_TEST_ASSERT(
        runner, cold.findings != NULL && cold.findings->count == 1 &&
                    cold.findings->items[0].kind == CG_DIAG_MEMORY_LEAK &&
                    cold.findings->items[0].confidence == CG_DIAG_POTENTIAL &&
                    cold.findings->items[0].line == 8 && cold.findings->items[0].function != NULL &&
                    strcmp(cold.findings->items[0].function, "incremental_dep_main") == 0);

    /* Warm: hit, identical findings, no re-analysis. */
    cg_incr_unit_result_t warm;
    CG_TEST_ASSERT(runner,
                   cg_incr_analyze_unit(&unit, NULL, NULL, &cache, &warm, err, sizeof(err)));
    CG_TEST_ASSERT(runner, warm.cache_hit);
    CG_TEST_ASSERT_EQ_INT(runner, 1, (int)cg_incr_cache_hit_count(&cache));
    CG_TEST_ASSERT_EQ_INT(runner, 1, (int)cg_incr_cache_miss_count(&cache));
    CG_TEST_ASSERT(runner, cg_findings_identical(warm.findings, cold.findings));

    /* Source change: miss, the entry is replaced, the new leak shows up. */
    CG_TEST_ASSERT(runner,
                   cg_append_text(source_path,
                                  "\nint incremental_dep_extra(void) {\n"
                                  "    char *buffer = (char *)malloc(INCREMENTAL_DEP_SIZE);\n"
                                  "    buffer[0] = 2;\n"
                                  "    return 0;\n}\n"));
    cg_incr_unit_result_t changed;
    CG_TEST_ASSERT(runner,
                   cg_incr_analyze_unit(&unit, NULL, NULL, &cache, &changed, err, sizeof(err)));
    CG_TEST_ASSERT(runner, !changed.cache_hit);
    CG_TEST_ASSERT_EQ_INT(runner, 2, (int)cg_incr_cache_miss_count(&cache));
    CG_TEST_ASSERT_EQ_INT(runner, 1, (int)cg_incr_cache_entry_count(&cache));
    CG_TEST_ASSERT(runner, changed.findings != NULL && changed.findings->count == 2);

    /* Header change: dependency-driven invalidation of the includer. */
    CG_TEST_ASSERT(runner, cg_append_text(header_path, "\n#define INCREMENTAL_DEP_EXTRA 1\n"));
    cg_incr_unit_result_t header_changed;
    CG_TEST_ASSERT(
        runner, cg_incr_analyze_unit(&unit, NULL, NULL, &cache, &header_changed, err, sizeof(err)));
    CG_TEST_ASSERT(runner, !header_changed.cache_hit);
    CG_TEST_ASSERT_EQ_INT(runner, 3, (int)cg_incr_cache_miss_count(&cache));

    cg_incr_cache_free(&cache);
    (void)unlink(source_path);
    (void)unlink(header_path);
    (void)rmdir(temp_dir);
    return 0;
}

static int test_incr_arg_change_invalidates(cg_test_runner_t *runner) {
    char temp_dir[64];
    CG_TEST_ASSERT(runner, cg_make_temp_dir(temp_dir, sizeof(temp_dir)) == 0);
    char source_path[128];
    (void)snprintf(source_path, sizeof(source_path), "%s/incremental_dep.c", temp_dir);
    /* The header must sit next to the copied source for the include. */
    char header_copy[128];
    (void)snprintf(header_copy, sizeof(header_copy), "%s/incremental_dep.h", temp_dir);
    CG_TEST_ASSERT(runner,
                   cg_copy_file(CGUARD_TEST_FIXTURES_DIR "/incremental_dep.h", header_copy));
    CG_TEST_ASSERT(runner,
                   cg_copy_file(CGUARD_TEST_FIXTURES_DIR "/incremental_dep.c", source_path));

    cg_incr_cache_t cache;
    cg_incr_cache_init(&cache);
    char file_buf[128];
    cg_translation_unit_t unit =
        cg_unit_in(file_buf, sizeof(file_buf), temp_dir, "incremental_dep.c");
    char err[256] = {0};

    cg_incr_unit_result_t first;
    CG_TEST_ASSERT(runner,
                   cg_incr_analyze_unit(&unit, NULL, NULL, &cache, &first, err, sizeof(err)));
    CG_TEST_ASSERT(runner, !first.cache_hit);

    /* Same file, different compile arguments: the fingerprint covers the
     * arguments, so the entry must miss. */
    static const char *other_args[] = {"cc", "-std=c17", "-DINCREMENTAL_DEP_SIZE=32"};
    cg_translation_unit_t other_unit = {
        .file = file_buf,
        .directory = NULL,
        .arguments = (char **)other_args,
        .argument_count = 3,
    };
    cg_incr_unit_result_t second;
    CG_TEST_ASSERT(
        runner, cg_incr_analyze_unit(&other_unit, NULL, NULL, &cache, &second, err, sizeof(err)));
    CG_TEST_ASSERT(runner, !second.cache_hit);
    CG_TEST_ASSERT_EQ_INT(runner, 2, (int)cg_incr_cache_miss_count(&cache));
    /* The original argument set now misses as well (the entry records the
     * latest arguments). */
    cg_incr_unit_result_t third;
    CG_TEST_ASSERT(runner,
                   cg_incr_analyze_unit(&unit, NULL, NULL, &cache, &third, err, sizeof(err)));
    CG_TEST_ASSERT(runner, !third.cache_hit);
    CG_TEST_ASSERT_EQ_INT(runner, 3, (int)cg_incr_cache_miss_count(&cache));

    cg_incr_cache_free(&cache);
    (void)unlink(source_path);
    (void)unlink(header_copy);
    (void)rmdir(temp_dir);
    return 0;
}

static int test_incr_config_gate(cg_test_runner_t *runner) {
    char temp_dir[64];
    CG_TEST_ASSERT(runner, cg_make_temp_dir(temp_dir, sizeof(temp_dir)) == 0);
    char source_path[128];
    char header_path[128];
    (void)snprintf(source_path, sizeof(source_path), "%s/incremental_dep.c", temp_dir);
    (void)snprintf(header_path, sizeof(header_path), "%s/incremental_dep.h", temp_dir);
    CG_TEST_ASSERT(runner,
                   cg_copy_file(CGUARD_TEST_FIXTURES_DIR "/incremental_dep.h", header_path));
    CG_TEST_ASSERT(runner,
                   cg_copy_file(CGUARD_TEST_FIXTURES_DIR "/incremental_dep.c", source_path));

    cg_incr_cache_t cache;
    cg_incr_cache_init(&cache);
    char file_buf[128];
    cg_translation_unit_t unit =
        cg_unit_in(file_buf, sizeof(file_buf), temp_dir, "incremental_dep.c");
    char err[256] = {0};
    uint64_t config_a = 42;
    uint64_t config_b = 43;

    cg_incr_unit_result_t first;
    CG_TEST_ASSERT(runner,
                   cg_incr_analyze_unit(&unit, NULL, &config_a, &cache, &first, err, sizeof(err)));
    CG_TEST_ASSERT(runner, !first.cache_hit);

    /* A different config fingerprint never hits, even with unchanged files. */
    cg_incr_unit_result_t other_config;
    CG_TEST_ASSERT(runner, cg_incr_analyze_unit(&unit, NULL, &config_b, &cache, &other_config, err,
                                                sizeof(err)));
    CG_TEST_ASSERT(runner, !other_config.cache_hit);

    /* The recorded config is now b: b hits, a misses again. */
    cg_incr_unit_result_t hit_b;
    CG_TEST_ASSERT(runner,
                   cg_incr_analyze_unit(&unit, NULL, &config_b, &cache, &hit_b, err, sizeof(err)));
    CG_TEST_ASSERT(runner, hit_b.cache_hit);
    cg_incr_unit_result_t miss_a;
    CG_TEST_ASSERT(runner,
                   cg_incr_analyze_unit(&unit, NULL, &config_a, &cache, &miss_a, err, sizeof(err)));
    CG_TEST_ASSERT(runner, !miss_a.cache_hit);
    /* NULL config versus a recorded config: no hit. */
    cg_incr_unit_result_t miss_null;
    CG_TEST_ASSERT(runner,
                   cg_incr_analyze_unit(&unit, NULL, NULL, &cache, &miss_null, err, sizeof(err)));
    CG_TEST_ASSERT(runner, !miss_null.cache_hit);

    cg_incr_cache_free(&cache);
    (void)unlink(source_path);
    (void)unlink(header_path);
    (void)rmdir(temp_dir);
    return 0;
}

static int test_incr_error_unit_not_cached(cg_test_runner_t *runner) {
    char temp_dir[64];
    CG_TEST_ASSERT(runner, cg_make_temp_dir(temp_dir, sizeof(temp_dir)) == 0);
    char source_path[128];
    char header_path[128];
    (void)snprintf(source_path, sizeof(source_path), "%s/incr_error_unit.c", temp_dir);
    (void)snprintf(header_path, sizeof(header_path), "%s/incr_missing_header.h", temp_dir);
    CG_TEST_ASSERT(runner, cg_write_text(source_path, "#include \"incr_missing_header.h\"\n"
                                                      "int incr_error_main(void) {\n"
                                                      "    return 0;\n"
                                                      "}\n"));

    cg_incr_cache_t cache;
    cg_incr_cache_init(&cache);
    char file_buf[128];
    cg_translation_unit_t unit =
        cg_unit_in(file_buf, sizeof(file_buf), temp_dir, "incr_error_unit.c");
    char err[256] = {0};

    /* The unresolvable include is a frontend error: the unit fails and is
     * never cached. */
    cg_incr_unit_result_t failed;
    CG_TEST_ASSERT(runner,
                   !cg_incr_analyze_unit(&unit, NULL, NULL, &cache, &failed, err, sizeof(err)));
    CG_TEST_ASSERT_EQ_INT(runner, 0, (int)cg_incr_cache_entry_count(&cache));

    /* When the missing file appears, the unit analyzes and caches. */
    CG_TEST_ASSERT(runner, cg_write_text(header_path, "#define INCR_MISSING_HEADER 1\n"));
    cg_incr_unit_result_t recovered;
    CG_TEST_ASSERT(runner,
                   cg_incr_analyze_unit(&unit, NULL, NULL, &cache, &recovered, err, sizeof(err)));
    CG_TEST_ASSERT(runner, !recovered.cache_hit);
    CG_TEST_ASSERT_EQ_INT(runner, 1, (int)cg_incr_cache_entry_count(&cache));
    cg_incr_unit_result_t warm;
    CG_TEST_ASSERT(runner,
                   cg_incr_analyze_unit(&unit, NULL, NULL, &cache, &warm, err, sizeof(err)));
    CG_TEST_ASSERT(runner, warm.cache_hit);

    cg_incr_cache_free(&cache);
    (void)unlink(source_path);
    (void)unlink(header_path);
    (void)rmdir(temp_dir);
    return 0;
}

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};

    CG_TEST_RUN(&runner, test_incr_includes_collected);
    CG_TEST_RUN(&runner, test_incr_hit_miss_cycle);
    CG_TEST_RUN(&runner, test_incr_arg_change_invalidates);
    CG_TEST_RUN(&runner, test_incr_config_gate);
    CG_TEST_RUN(&runner, test_incr_error_unit_not_cached);

    (void)printf("test_incremental: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}
// NOLINTEND(readability-function-cognitive-complexity)
