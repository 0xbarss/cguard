#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cguard/diagnostic.h"
#include "test_harness.h"

/*
 * Diagnostic-layer unit tests: the classification tables, the explanation
 * completion (confidence gloss and model-assumptions clause), the stable
 * JSON and text rendering schemas (including escaping and determinism),
 * and the finding-identifier knowledge base.
 */

static const cg_diag_finding_kind_t all_kinds[] = {
    CG_DIAG_USE_AFTER_FREE,
    CG_DIAG_DOUBLE_FREE,
    CG_DIAG_MEMORY_LEAK,
    CG_DIAG_INVALID_FREE,
    CG_DIAG_USE_AFTER_INVALIDATION,
    CG_DIAG_CONFLICTING_BORROW,
    CG_DIAG_DANGLING_REFERENCE,
};

#define KIND_COUNT (sizeof(all_kinds) / sizeof(all_kinds[0]))

static int test_finding_ids(cg_test_runner_t *runner) {
    for (size_t idx = 0; idx < KIND_COUNT; idx++) {
        const char *finding_id = cg_diag_id(all_kinds[idx]);
        CG_TEST_ASSERT(runner, finding_id != NULL);
        if (finding_id == NULL) {
            return 1;
        }
        CG_TEST_ASSERT(runner, strncmp(finding_id, "CGRD-", 5) == 0);
    }
    CG_TEST_ASSERT(runner, cg_diag_id((cg_diag_finding_kind_t)99) == NULL);
    return 0;
}

// NOLINTBEGIN(readability-function-cognitive-complexity)
static int test_knowledge_base(cg_test_runner_t *runner) {
    CG_TEST_ASSERT_EQ_INT(runner, KIND_COUNT, cg_diag_id_info_count());
    for (size_t idx = 0; idx < KIND_COUNT; idx++) {
        cg_diag_id_info_t entry;
        CG_TEST_ASSERT(runner, cg_diag_id_info_at(idx, &entry));
        if (!cg_diag_id_info_at(idx, &entry)) {
            return 1;
        }
        CG_TEST_ASSERT(runner,
                       entry.id != NULL && entry.description != NULL && entry.correction != NULL);
        /* The knowledge base carries the canonical identifier of the kind
         * (no drift between the id table and the knowledge base). */
        CG_TEST_ASSERT(runner, strcmp(entry.id, cg_diag_id(all_kinds[idx])) == 0);
    }
    CG_TEST_ASSERT(runner, !cg_diag_id_info_at(KIND_COUNT, NULL));

    cg_diag_id_info_t entry;
    CG_TEST_ASSERT(runner, cg_diag_id_info_lookup("CGRD-USE-AFTER-FREE", &entry));
    CG_TEST_ASSERT(runner, strcmp(entry.id, "CGRD-USE-AFTER-FREE") == 0);
    CG_TEST_ASSERT(runner, strlen(entry.description) > 0);
    CG_TEST_ASSERT(runner, strlen(entry.correction) > 0);
    CG_TEST_ASSERT(runner, !cg_diag_id_info_lookup("CGRD-NO-SUCH-FINDING", &entry));
    CG_TEST_ASSERT(runner, !cg_diag_id_info_lookup(NULL, &entry));
    CG_TEST_ASSERT(runner, !cg_diag_id_info_lookup("CGRD-USE-AFTER-FREE", NULL));
    return 0;
}
// NOLINTEND(readability-function-cognitive-complexity)

/* Builds a hand-made report with one finding carrying no resource identity
 * (the ownership solution stays NULL; explanations skip the ownership
 * clause). The caller frees it with cg_diag_report_free. */
static cg_diag_report_t *make_report(const cg_diag_finding_t *findings, size_t count) {
    cg_diag_report_t *report = (cg_diag_report_t *)malloc(sizeof(*report));
    if (report == NULL) {
        return NULL;
    }
    /* The report owns its findings array (cg_diag_report_free frees it),
     * so the caller's array is copied into heap storage. */
    report->findings = (cg_diag_finding_t *)malloc((count > 0 ? count : 1) * sizeof(*findings));
    if (report->findings == NULL) {
        free(report);
        return NULL;
    }
    memcpy(report->findings, findings, count * sizeof(*findings));
    report->ownership = NULL;
    report->finding_count = count;
    return report;
}

static int test_explain_gloss_and_assumptions(cg_test_runner_t *runner) {
    cg_diag_finding_t findings[2];
    memset(findings, 0, sizeof(findings));
    findings[0].kind = CG_DIAG_USE_AFTER_FREE;
    findings[0].severity = CG_DIAG_SEVERITY_ERROR;
    findings[0].confidence = CG_DIAG_PROVEN;
    findings[0].category = CG_DIAG_CATEGORY_NATIVE;
    findings[0].resource = CG_DIAG_NO_RESOURCE;
    findings[1].kind = CG_DIAG_CONFLICTING_BORROW;
    findings[1].severity = CG_DIAG_SEVERITY_WARNING;
    findings[1].confidence = CG_DIAG_POTENTIAL;
    findings[1].category = CG_DIAG_CATEGORY_OWNERSHIP;
    findings[1].resource = CG_DIAG_NO_RESOURCE;
    cg_diag_report_t *report = make_report(findings, 2);
    if (report == NULL) {
        CG_TEST_ASSERT(runner, 0);
        return 1;
    }

    bool status = true;
    char *explain = cg_diag_explain(report, 0);
    status = status && explain != NULL && strstr(explain, "CGRD-USE-AFTER-FREE") != NULL &&
             strstr(explain, "Confidence: Proven under model (follows from the modeled program "
                             "behavior and the stated assumptions)") != NULL &&
             strstr(explain, "Assumptions:") != NULL &&
             strstr(explain, "Suggested correction:") != NULL;
    free(explain);

    explain = cg_diag_explain(report, 1);
    status =
        status && explain != NULL &&
        strstr(explain, "Confidence: Potential (a problematic execution path may exist)") != NULL &&
        strstr(explain, "Assumptions:") != NULL;
    free(explain);

    cg_diag_report_free(report);
    CG_TEST_ASSERT_EQ_INT(runner, 1, status ? 1 : 0);
    return 0;
}

static int test_explain_invalid_inputs(cg_test_runner_t *runner) {
    CG_TEST_ASSERT(runner, cg_diag_explain(NULL, 0) == NULL);
    cg_diag_report_t empty;
    memset(&empty, 0, sizeof(empty));
    CG_TEST_ASSERT(runner, cg_diag_explain(&empty, 0) == NULL);
    CG_TEST_ASSERT(runner, cg_diag_explain(&empty, 5) == NULL);
    return 0;
}

static cg_diag_record_t sample_record(const char *file, const char *function,
                                      const char *expression) {
    cg_diag_record_t record;
    record.file = file;
    record.kind = CG_DIAG_USE_AFTER_FREE;
    record.severity = CG_DIAG_SEVERITY_ERROR;
    record.confidence = CG_DIAG_POTENTIAL;
    record.category = CG_DIAG_CATEGORY_NATIVE;
    record.function = function;
    record.line = 42;
    record.expression = expression;
    return record;
}

// NOLINTBEGIN(readability-function-cognitive-complexity)
static int test_json_render(cg_test_runner_t *runner) {
    cg_diag_record_t records[2];
    records[0] = sample_record("src/foo.c", "func", "p");
    records[1] = sample_record("src/bar.c", NULL, NULL);
    records[1].kind = CG_DIAG_MEMORY_LEAK;
    records[1].severity = CG_DIAG_SEVERITY_WARNING;

    char err_buf[256];
    char *json = cg_diag_render_json(records, 2, err_buf, sizeof(err_buf));
    CG_TEST_ASSERT(runner, json != NULL);
    if (json == NULL) {
        return 1;
    }
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"schema\": \"cguard.diagnostics\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"version\": 1");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"tool\": \"cguard\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"tool_version\": \"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json,
                                "\"totals\": {\"findings\": 2, \"errors\": 1, \"warnings\": 1, "
                                "\"notes\": 0}");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"id\": \"CGRD-USE-AFTER-FREE\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"severity\": \"error\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"confidence\": \"potential\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"category\": \"native-memory-safety\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"file\": \"src/foo.c\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"line\": 42");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"function\": \"func\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"expression\": \"p\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"function\": null");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"expression\": null");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"id\": \"CGRD-MEMORY-LEAK\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"severity\": \"warning\"");

    /* Determinism: an identical re-render. */
    char *again = cg_diag_render_json(records, 2, err_buf, sizeof(err_buf));
    CG_TEST_ASSERT(runner, again != NULL);
    if (again != NULL) {
        CG_TEST_ASSERT(runner, strcmp(json, again) == 0);
        free(again);
    }
    free(json);
    return 0;
}
// NOLINTEND(readability-function-cognitive-complexity)

static int test_json_escaping(cg_test_runner_t *runner) {
    /* The octal escape keeps the hex escape from swallowing the 'b'. */
    cg_diag_record_t record = sample_record("src/we\"ird\\path.c", "fn\n\t\"x\"", "a\001b");
    char err_buf[256];
    char *json = cg_diag_render_json(&record, 1, err_buf, sizeof(err_buf));
    CG_TEST_ASSERT(runner, json != NULL);
    if (json == NULL) {
        return 1;
    }
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "we\\\"ird\\\\path.c");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "fn\\n\\t\\\"x\\\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "a\\u0001b");
    free(json);
    return 0;
}

// NOLINTBEGIN(readability-function-cognitive-complexity)
static int test_json_edge_cases(cg_test_runner_t *runner) {
    char err_buf[256];

    /* Empty corpus: a valid document with zero totals. */
    char *json = cg_diag_render_json(NULL, 0, err_buf, sizeof(err_buf));
    CG_TEST_ASSERT(runner, json != NULL);
    if (json == NULL) {
        return 1;
    }
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"findings\": []");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json,
                                "\"totals\": {\"findings\": 0, \"errors\": 0, \"warnings\": 0, "
                                "\"notes\": 0}");
    free(json);

    /* Invalid input: NULL records with a non-zero count. */
    CG_TEST_ASSERT(runner, cg_diag_render_json(NULL, 3, err_buf, sizeof(err_buf)) == NULL);
    CG_TEST_ASSERT_STR_CONTAINS(runner, err_buf, "null records");

    /* Defensive rendering: out-of-range classification tags. */
    cg_diag_record_t record = sample_record(NULL, NULL, NULL);
    record.kind =
        (cg_diag_finding_kind_t)99; // NOLINT(clang-analyzer-optin.core.EnumCastOutOfRange)
    record.severity =
        (cg_diag_finding_severity_t)99; // NOLINT(clang-analyzer-optin.core.EnumCastOutOfRange)
    record.confidence =
        (cg_diag_confidence_t)99; // NOLINT(clang-analyzer-optin.core.EnumCastOutOfRange)
    record.category =
        (cg_diag_category_t)99; // NOLINT(clang-analyzer-optin.core.EnumCastOutOfRange)
    json = cg_diag_render_json(&record, 1, err_buf, sizeof(err_buf));
    CG_TEST_ASSERT(runner, json != NULL);
    if (json == NULL) {
        return 1;
    }
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"id\": \"CGRD-UNKNOWN\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"severity\": \"unknown\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"confidence\": \"unknown\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"category\": \"unknown\"");
    CG_TEST_ASSERT_STR_CONTAINS(runner, json, "\"file\": null");
    free(json);
    return 0;
}
// NOLINTEND(readability-function-cognitive-complexity)

// NOLINTBEGIN(readability-function-cognitive-complexity)
static int test_text_render(cg_test_runner_t *runner) {
    cg_diag_record_t records[2];
    records[0] = sample_record("src/foo.c", "func", "p");
    records[1] = sample_record("src/foo.c", "other", NULL);
    records[1].kind = CG_DIAG_CONFLICTING_BORROW;
    records[1].severity = CG_DIAG_SEVERITY_NOTE;
    records[1].confidence = CG_DIAG_UNKNOWN;
    records[1].category = CG_DIAG_CATEGORY_OWNERSHIP;

    char err_buf[256];
    char *text = cg_diag_render_text(records, 2, err_buf, sizeof(err_buf));
    CG_TEST_ASSERT(runner, text != NULL);
    if (text == NULL) {
        return 1;
    }
    CG_TEST_ASSERT_STR_CONTAINS(
        runner, text,
        "src/foo.c:42: Error: CGRD-USE-AFTER-FREE: a pointer may reference the resource after "
        "its release (expression 'p') (in 'func')");
    CG_TEST_ASSERT_STR_CONTAINS(
        runner, text,
        "src/foo.c:42: Note: CGRD-CONFLICTING-BORROW: an access overlaps another borrow of the "
        "resource (policy violation) (in 'other')");
    CG_TEST_ASSERT_STR_CONTAINS(runner, text, "cguard: 2 findings (1 error, 0 warnings, 1 note)");

    /* Singular counts. */
    char *single = cg_diag_render_text(&records[0], 1, err_buf, sizeof(err_buf));
    CG_TEST_ASSERT(runner, single != NULL);
    if (single != NULL) {
        CG_TEST_ASSERT_STR_CONTAINS(runner, single,
                                    "cguard: 1 finding (1 error, 0 warnings, "
                                    "0 notes)");
        free(single);
    }

    /* Empty corpus: the totals line alone. */
    char *empty = cg_diag_render_text(NULL, 0, err_buf, sizeof(err_buf));
    CG_TEST_ASSERT(runner, empty != NULL);
    if (empty != NULL) {
        CG_TEST_ASSERT_STR_CONTAINS(runner, empty,
                                    "cguard: 0 findings (0 errors, 0 warnings, 0 notes)");
        free(empty);
    }

    /* Invalid input. */
    CG_TEST_ASSERT(runner, cg_diag_render_text(NULL, 3, err_buf, sizeof(err_buf)) == NULL);
    CG_TEST_ASSERT_STR_CONTAINS(runner, err_buf, "null records");

    free(text);
    return 0;
}
// NOLINTEND(readability-function-cognitive-complexity)

int main(void) {
    cg_test_runner_t runner = {0, 0, 0};
    CG_TEST_RUN(&runner, test_finding_ids);
    CG_TEST_RUN(&runner, test_knowledge_base);
    CG_TEST_RUN(&runner, test_explain_gloss_and_assumptions);
    CG_TEST_RUN(&runner, test_explain_invalid_inputs);
    CG_TEST_RUN(&runner, test_json_render);
    CG_TEST_RUN(&runner, test_json_escaping);
    CG_TEST_RUN(&runner, test_json_edge_cases);
    CG_TEST_RUN(&runner, test_text_render);

    (void)fprintf(stdout, "unit_diagnostic: %d/%d passed\n", runner.passed, runner.total);
    return runner.failed == 0 ? 0 : 1;
}