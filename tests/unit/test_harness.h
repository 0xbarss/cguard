#ifndef CGUARD_TEST_HARNESS_H
#define CGUARD_TEST_HARNESS_H

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

typedef struct cg_test_runner {
    int total;
    int passed;
    int failed;
} cg_test_runner_t;

static inline int cg_test_check_true(cg_test_runner_t *runner, bool cond, const char *expr,
                                     const char *file, int line) {
    if (!cond) {
        (void)fprintf(stderr, "FAIL: %s:%d: assertion failed: %s\n", file, line, expr);
        runner->failed++;
        return 1;
    }
    return 0;
}

static inline int cg_test_check_eq_int(cg_test_runner_t *runner, int expected, int actual,
                                       const char *file, int line) {
    if (expected != actual) {
        (void)fprintf(stderr, "FAIL: %s:%d: expected %d, got %d\n", file, line, expected, actual);
        runner->failed++;
        return 1;
    }
    return 0;
}

static inline int cg_test_check_str_contains(cg_test_runner_t *runner, const char *haystack,
                                             const char *needle, const char *file, int line) {
    if (haystack == NULL || needle == NULL || strstr(haystack, needle) == NULL) {
        (void)fprintf(stderr, "FAIL: %s:%d: expected '%s' to contain '%s'\n", file, line,
                      haystack != NULL ? haystack : "(null)", needle != NULL ? needle : "(null)");
        runner->failed++;
        return 1;
    }
    return 0;
}

#define CG_TEST_ASSERT(runner, cond)                                                               \
    do {                                                                                           \
        if (cg_test_check_true((runner), (cond), #cond, __FILE__, __LINE__) != 0) {                \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

#define CG_TEST_ASSERT_EQ_INT(runner, expected, actual)                                            \
    do {                                                                                           \
        if (cg_test_check_eq_int((runner), (int)(expected), (int)(actual), __FILE__, __LINE__) !=  \
            0) {                                                                                   \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

#define CG_TEST_ASSERT_STR_CONTAINS(runner, haystack, needle)                                      \
    do {                                                                                           \
        if (cg_test_check_str_contains((runner), (haystack), (needle), __FILE__, __LINE__) != 0) { \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

#define CG_TEST_RUN(runner, test_fn)                                                               \
    do {                                                                                           \
        (runner)->total++;                                                                         \
        if ((test_fn)(runner) == 0) {                                                              \
            (runner)->passed++;                                                                    \
        }                                                                                          \
    } while (0)

#endif
