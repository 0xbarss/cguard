#include "cguard/diagnostic.h"

#include "cguard/cguard.h"
#include "cguard/ir.h"
#include "cguard/ownership.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Diagnostic findings: the classification tables, the report lifecycle,
 * and the fact-based explanation renderer (see cguard/diagnostic.h).
 *
 * Explanations are composed from the finding record and the analysis it
 * came from: the stable finding identifier, the classification tags, the
 * resource identity with its ownership explanation at the finding's
 * program point, the related source locations, and a per-kind suggested
 * correction. No message depends on a template keyed to anything but the
 * finding's kind.
 */

/* --- Classification tables --- */

static const char *const finding_ids[] = {
    [CG_DIAG_USE_AFTER_FREE] = "CGRD-USE-AFTER-FREE",
    [CG_DIAG_DOUBLE_FREE] = "CGRD-DOUBLE-FREE",
    [CG_DIAG_MEMORY_LEAK] = "CGRD-MEMORY-LEAK",
    [CG_DIAG_INVALID_FREE] = "CGRD-INVALID-FREE",
    [CG_DIAG_USE_AFTER_INVALIDATION] = "CGRD-USE-AFTER-INVALIDATION",
    [CG_DIAG_CONFLICTING_BORROW] = "CGRD-CONFLICTING-BORROW",
    [CG_DIAG_DANGLING_REFERENCE] = "CGRD-DANGLING-REFERENCE",
};

static const char *const severity_names[] = {
    [CG_DIAG_SEVERITY_ERROR] = "Error",
    [CG_DIAG_SEVERITY_WARNING] = "Warning",
    [CG_DIAG_SEVERITY_NOTE] = "Note",
};

static const char *const confidence_names[] = {
    [CG_DIAG_PROVEN] = "Proven under model",
    [CG_DIAG_HIGH] = "High confidence",
    [CG_DIAG_POTENTIAL] = "Potential",
    [CG_DIAG_UNKNOWN] = "Unknown",
};

/* What each confidence tier means: rendered as a gloss after the tier name
 * so the output explains its own certainty level. */
static const char *const confidence_glosses[] = {
    [CG_DIAG_PROVEN] = "follows from the modeled program behavior and the stated assumptions",
    [CG_DIAG_HIGH] = "strong static evidence supports the conclusion",
    [CG_DIAG_POTENTIAL] = "a problematic execution path may exist",
    [CG_DIAG_UNKNOWN] = "insufficient information to determine the relationship",
};

static const char *const category_names[] = {
    [CG_DIAG_CATEGORY_NATIVE] = "Native memory-safety defect",
    [CG_DIAG_CATEGORY_POTENTIAL_DEFECT] = "Potential memory-safety defect",
    [CG_DIAG_CATEGORY_OWNERSHIP] = "Ownership policy violation",
    [CG_DIAG_CATEGORY_LIMITATION] = "Analysis limitation",
};

#define CG_DIAG_ARRAY_COUNT(array) (sizeof(array) / sizeof((array)[0]))

const char *cg_diag_id(cg_diag_finding_kind_t kind) {
    if ((size_t)kind >= CG_DIAG_ARRAY_COUNT(finding_ids)) {
        return NULL;
    }
    return finding_ids[kind];
}

/* --- Report lifecycle --- */

void cg_diag_report_free(cg_diag_report_t *report) {
    if (report == NULL) {
        return;
    }
    free(report->findings);
    report->findings = NULL;
    report->finding_count = 0;
    free(report);
}

/* --- Explanation rendering --- */

/* A growable text buffer for explanation building. */
typedef struct cg_diag_buffer {
    char *items;
    size_t count;
    size_t capacity;
    bool oom;
} cg_diag_buffer_t;

static bool cg_diag_buffer_reserve(cg_diag_buffer_t *buffer, size_t needed) {
    if (needed <= buffer->capacity) {
        return true;
    }
    size_t new_capacity = buffer->capacity == 0 ? 64 : buffer->capacity;
    while (new_capacity < needed) {
        if (new_capacity > SIZE_MAX / 2) {
            buffer->oom = true;
            return false;
        }
        new_capacity *= 2;
    }
    char *grown = (char *)realloc(buffer->items, new_capacity);
    if (grown == NULL) {
        buffer->oom = true;
        return false;
    }
    buffer->items = grown;
    buffer->capacity = new_capacity;
    return true;
}

static bool cg_diag_buffer_append(cg_diag_buffer_t *buffer, const char *text) {
    size_t length = strlen(text);
    if (!cg_diag_buffer_reserve(buffer, buffer->count + length + 1)) {
        return false;
    }
    memcpy(buffer->items + buffer->count, text, length + 1);
    buffer->count += length;
    return true;
}

/* Appends `length` bytes of `text` (not required to be NUL-terminated). */
static bool cg_diag_buffer_appendn(cg_diag_buffer_t *buffer, const char *text, size_t length) {
    if (!cg_diag_buffer_reserve(buffer, buffer->count + length + 1)) {
        return false;
    }
    memcpy(buffer->items + buffer->count, text, length);
    buffer->items[buffer->count + length] = '\0';
    buffer->count += length;
    return true;
}

static bool cg_diag_buffer_appendf(cg_diag_buffer_t *buffer, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int needed = vsnprintf(NULL, 0, format, args);
    va_end(args);
    if (needed < 0 || !cg_diag_buffer_reserve(buffer, buffer->count + (size_t)needed + 1)) {
        buffer->oom = true;
        return false;
    }
    va_start(args, format);
    (void)vsnprintf(buffer->items + buffer->count, (size_t)needed + 1, format, args);
    va_end(args);
    buffer->count += (size_t)needed;
    return true;
}

/* Appends a span's source location: "file:line:column" when the span
 * carries a file, else "line N". */
static void cg_diag_append_location(cg_diag_buffer_t *buffer, cg_ir_span_t span) {
    if (span.begin.file != NULL) {
        (void)cg_diag_buffer_appendf(buffer, "%s:%u:%u", span.begin.file, span.begin.line,
                                     span.begin.column);
    } else {
        (void)cg_diag_buffer_appendf(buffer, "line %u", span.begin.line);
    }
}

/* Appends an indented "Label:\n    location" clause. */
static void cg_diag_append_labeled_location(cg_diag_buffer_t *buffer, const char *label,
                                            cg_ir_span_t span) {
    (void)cg_diag_buffer_appendf(buffer, "%s:\n    ", label);
    cg_diag_append_location(buffer, span);
    (void)cg_diag_buffer_append(buffer, "\n");
}

static const char *cg_diag_alloc_kind_name(cg_resource_alloc_kind_t kind) {
    switch (kind) {
    case CG_RESOURCE_ALLOC_MALLOC:
        return "malloc";
    case CG_RESOURCE_ALLOC_CALLOC:
        return "calloc";
    case CG_RESOURCE_ALLOC_REALLOC:
        return "realloc";
    case CG_RESOURCE_ALLOC_OTHER:
        return "custom allocation";
    }
    return "allocation";
}

/* The name of a classification tag, or "?" for an out-of-range value
 * (defensive: findings carry valid tags; a corrupted record must not
 * crash the renderer). */
static const char *cg_diag_tag_name(const char *const *names, size_t count, size_t value) {
    return value < count ? names[value] : "?";
}

/* The per-kind suggested correction (shared with the identifier knowledge
 * base). */
static const char *const correction_texts[] = {
    [CG_DIAG_USE_AFTER_FREE] = "Avoid accessing the resource after release.",
    [CG_DIAG_DOUBLE_FREE] = "Release the resource at most once on every path.",
    [CG_DIAG_MEMORY_LEAK] = "Release the resource on every path that can reach the end of the "
                            "function.",
    [CG_DIAG_INVALID_FREE] = "Release only pointers that identify a live allocation; do not free "
                             "storage that was never allocated, and do not release an allocation "
                             "whose lifetime moved.",
    [CG_DIAG_USE_AFTER_INVALIDATION] =
        "Use the pointer returned by the replacement; drop aliases to the old allocation.",
    [CG_DIAG_CONFLICTING_BORROW] =
        "Scope the accesses so a mutable borrow does not overlap with other borrows of the "
        "resource; end the earlier borrow (or drop the alias) before the later access.",
    [CG_DIAG_DANGLING_REFERENCE] =
        "Return storage that outlives the function (a heap allocation with its lifetime "
        "transferred to the caller, or global storage); do not return the address of a local "
        "variable or parameter.",
};

/* The model assumptions each kind rests on: the stated conditions the
 * finding's conclusion depends on. */
static const char *const assumption_texts[] = {
    [CG_DIAG_USE_AFTER_FREE] =
        "The modeled release invalidates the resource along the analyzed path, and no "
        "reallocation revives the storage.",
    [CG_DIAG_DOUBLE_FREE] = "Both releases act on the same resource identity.",
    [CG_DIAG_MEMORY_LEAK] =
        "The analyzed paths are the function's exits, and no modeled release or replacement "
        "occurs beyond them.",
    [CG_DIAG_INVALID_FREE] = "The resource table resolves the released pointer to its allocation "
                             "site.",
    [CG_DIAG_USE_AFTER_INVALIDATION] =
        "The replacement moved the allocation's lifetime, and the stale pointer was not updated.",
    [CG_DIAG_CONFLICTING_BORROW] =
        "The modeled accesses follow the exclusive-borrow policy for this resource.",
    [CG_DIAG_DANGLING_REFERENCE] =
        "The returned storage's lifetime ends with the returned-from function.",
};

/* The table entry for `kind`, or NULL for an out-of-range value (defensive:
 * a corrupted record skips the clause instead of crashing the renderer). */
static const char *cg_diag_table_at(const char *const *table, size_t count, size_t kind) {
    return kind < count ? table[kind] : NULL;
}

/* Appends the suggested-correction clause for `kind`. */
static void cg_diag_append_correction(cg_diag_buffer_t *buffer, cg_diag_finding_kind_t kind) {
    const char *correction =
        cg_diag_table_at(correction_texts, CG_DIAG_ARRAY_COUNT(correction_texts), kind);
    (void)cg_diag_buffer_append(buffer, "Suggested correction:\n    ");
    (void)cg_diag_buffer_append(buffer, correction != NULL ? correction : "Review the finding.");
    (void)cg_diag_buffer_append(buffer, "\n");
}

/* Appends the finding-specific analysis sentence (the one-sentence intro
 * keyed by the finding's kind, naming the involved pointer when the record
 * carries one). */
static void cg_diag_append_intro(cg_diag_buffer_t *buffer, const cg_diag_finding_t *finding) {
    const char *pointer = finding->expression != NULL ? finding->expression : NULL;
    switch (finding->kind) {
    case CG_DIAG_USE_AFTER_FREE:
        (void)cg_diag_buffer_appendf(
            buffer,
            pointer != NULL ? "The pointer `%s` may reference the resource after its "
                              "release.\n\n"
                            : "A pointer may reference the resource after its release.\n\n",
            pointer != NULL ? pointer : "");
        break;
    case CG_DIAG_DOUBLE_FREE:
        (void)cg_diag_buffer_append(buffer, "The resource is released more than once; only the "
                                            "first release acts on a live allocation.\n\n");
        break;
    case CG_DIAG_MEMORY_LEAK:
        (void)cg_diag_buffer_append(
            buffer, "The resource may still be allocated when the function ends without a "
                    "release or a replacement.\n\n");
        break;
    case CG_DIAG_INVALID_FREE:
        if (finding->resource != CG_DIAG_NO_RESOURCE) {
            (void)cg_diag_buffer_append(
                buffer, "The release acts on an allocation a replacement already moved; the "
                        "allocation's lifetime transferred to its successor.\n\n");
        } else {
            (void)cg_diag_buffer_append(
                buffer, "The release resolved against storage that is not a heap allocation.\n\n");
        }
        break;
    case CG_DIAG_USE_AFTER_INVALIDATION:
        (void)cg_diag_buffer_appendf(
            buffer,
            pointer != NULL ? "The pointer `%s` still references the old allocation after the "
                              "replacement moved the allocation's lifetime.\n\n"
                            : "A pointer still references the old allocation after the replacement "
                              "moved the allocation's lifetime.\n\n",
            pointer != NULL ? pointer : "");
        break;
    case CG_DIAG_CONFLICTING_BORROW:
        (void)cg_diag_buffer_appendf(
            buffer,
            pointer != NULL ? "The access through `%s` overlaps another borrow of the resource: "
                              "the exclusive-borrow policy requires a mutable borrow not to "
                              "overlap with other accesses to the same resource. This is a CGuard "
                              "policy violation, not necessarily a C memory-safety defect.\n\n"
                            : "An access overlaps another borrow of the resource: the "
                              "exclusive-borrow policy requires a mutable borrow not to overlap "
                              "with other accesses to the same resource. This is a CGuard policy "
                              "violation, not necessarily a C memory-safety defect.\n\n",
            pointer != NULL ? pointer : "");
        break;
    case CG_DIAG_DANGLING_REFERENCE:
        (void)cg_diag_buffer_appendf(
            buffer,
            pointer != NULL
                ? "The returned pointer references the storage of `%s`, whose lifetime ends when "
                  "the function returns; using the pointer afterwards accesses storage that is no "
                  "longer alive.\n\n"
                : "The returned pointer references storage whose lifetime ends when the function "
                  "returns; using the pointer afterwards accesses storage that is no longer "
                  "alive.\n\n",
            pointer != NULL ? pointer : "");
        break;
    }
}

/* Appends the finding-specific body: the one-sentence analysis, the
 * labeled source locations, and the ownership explanation of the finding's
 * resource at the finding's program point. Returns false on allocation
 * failure. */
static bool cg_diag_append_body(cg_diag_buffer_t *buffer, const cg_diag_report_t *report,
                                const cg_diag_finding_t *finding) {
    cg_diag_append_intro(buffer, finding);
    if (finding->kind == CG_DIAG_MEMORY_LEAK) {
        cg_diag_append_labeled_location(buffer, "Allocation", finding->location);
    } else if (finding->has_related) {
        const char *related_label = "Release";
        const char *location_label = "Use";
        switch (finding->kind) {
        case CG_DIAG_DOUBLE_FREE:
            related_label = "First release";
            location_label = "Second release";
            break;
        case CG_DIAG_INVALID_FREE:
        case CG_DIAG_USE_AFTER_INVALIDATION:
            related_label = "Replacement";
            location_label = finding->kind == CG_DIAG_INVALID_FREE ? "Release" : "Stale use";
            break;
        case CG_DIAG_CONFLICTING_BORROW:
            related_label = "First borrow";
            location_label = "Overlapping access";
            break;
        case CG_DIAG_DANGLING_REFERENCE:
            related_label = "Storage";
            location_label = "Return";
            break;
        case CG_DIAG_USE_AFTER_FREE:
        case CG_DIAG_MEMORY_LEAK:
            break;
        }
        cg_diag_append_labeled_location(buffer, related_label, finding->related);
        cg_diag_append_labeled_location(buffer, location_label, finding->location);
    } else {
        cg_diag_append_labeled_location(buffer, "Release", finding->location);
    }
    if (finding->resource != CG_DIAG_NO_RESOURCE) {
        char *owned =
            cg_own_explain(report->ownership, finding->resource, finding->function, finding->block);
        if (owned == NULL) {
            buffer->oom = true;
            return false;
        }
        (void)cg_diag_buffer_append(buffer, "\nOwnership at the finding:\n    ");
        (void)cg_diag_buffer_append(buffer, owned);
        (void)cg_diag_buffer_append(buffer, "\n");
        free(owned);
    }
    const char *assumption =
        cg_diag_table_at(assumption_texts, CG_DIAG_ARRAY_COUNT(assumption_texts), finding->kind);
    if (assumption != NULL) {
        (void)cg_diag_buffer_append(buffer, "\nAssumptions:\n    ");
        (void)cg_diag_buffer_append(buffer, assumption);
        (void)cg_diag_buffer_append(buffer, "\n");
    }
    (void)cg_diag_buffer_append(buffer, "\n");
    cg_diag_append_correction(buffer, finding->kind);
    return true;
}

char *cg_diag_explain(const cg_diag_report_t *report, size_t index) {
    if (report == NULL || report->findings == NULL || index >= report->finding_count) {
        return NULL;
    }
    const cg_diag_finding_t *finding = &report->findings[index];
    cg_diag_buffer_t buffer;
    memset(&buffer, 0, sizeof(buffer));
    const char *finding_id = cg_diag_id(finding->kind);
    (void)cg_diag_buffer_appendf(&buffer, "%s\n\n",
                                 finding_id != NULL ? finding_id : "CGRD-UNKNOWN");
    (void)cg_diag_buffer_appendf(
        &buffer, "Severity: %s\n",
        cg_diag_tag_name(severity_names, CG_DIAG_ARRAY_COUNT(severity_names), finding->severity));
    (void)cg_diag_buffer_appendf(&buffer, "Confidence: %s",
                                 cg_diag_tag_name(confidence_names,
                                                  CG_DIAG_ARRAY_COUNT(confidence_names),
                                                  finding->confidence));
    const char *gloss = cg_diag_table_at(
        confidence_glosses, CG_DIAG_ARRAY_COUNT(confidence_glosses), (size_t)finding->confidence);
    if (gloss != NULL) {
        (void)cg_diag_buffer_appendf(&buffer, " (%s)", gloss);
    }
    (void)cg_diag_buffer_append(&buffer, "\n");
    (void)cg_diag_buffer_appendf(
        &buffer, "Category: %s\n\n",
        cg_diag_tag_name(category_names, CG_DIAG_ARRAY_COUNT(category_names), finding->category));
    if (finding->resource != CG_DIAG_NO_RESOURCE && report->ownership != NULL) {
        const cg_resource_t *resource =
            report->ownership->resources != NULL
                ? cg_resource_at(report->ownership->resources, finding->resource)
                : NULL;
        if (resource != NULL) {
            (void)cg_diag_buffer_appendf(&buffer, "Resource: R%zu (%s at ", resource->index,
                                         cg_diag_alloc_kind_name(resource->alloc_kind));
            cg_diag_append_location(&buffer, resource->site);
            (void)cg_diag_buffer_append(&buffer, ")\n\n");
        }
    }
    if (!cg_diag_append_body(&buffer, report, finding)) {
        free(buffer.items);
        return NULL;
    }
    if (buffer.oom) {
        free(buffer.items);
        return NULL;
    }
    return buffer.items;
}
/* --- Machine-readable rendering (stable schemas) --- */

/* Machine tokens for the classification tags: the stable JSON vocabulary
 * (distinct from the human-readable names the explanations use). */
static const char *const severity_tokens[] = {
    [CG_DIAG_SEVERITY_ERROR] = "error",
    [CG_DIAG_SEVERITY_WARNING] = "warning",
    [CG_DIAG_SEVERITY_NOTE] = "note",
};

static const char *const confidence_tokens[] = {
    [CG_DIAG_PROVEN] = "proven",
    [CG_DIAG_HIGH] = "high",
    [CG_DIAG_POTENTIAL] = "potential",
    [CG_DIAG_UNKNOWN] = "unknown",
};

static const char *const category_tokens[] = {
    [CG_DIAG_CATEGORY_NATIVE] = "native-memory-safety",
    [CG_DIAG_CATEGORY_POTENTIAL_DEFECT] = "potential-memory-safety",
    [CG_DIAG_CATEGORY_OWNERSHIP] = "ownership-policy",
    [CG_DIAG_CATEGORY_LIMITATION] = "analysis-limitation",
};

/* Writes `message` into the caller's error buffer (truncating as needed). */
static void cg_diag_set_error(char *err_buf, size_t err_buf_size, const char *message) {
    if (err_buf != NULL && err_buf_size > 0) {
        (void)snprintf(err_buf, err_buf_size, "%s", message);
    }
}

/* Counts the per-severity totals of `records`. An out-of-range severity
 * counts as a note: a finding of unknown severity is informational at most
 * (defensive: a corrupted record must not break the totals). */
static void cg_diag_count_severities(const cg_diag_record_t *records, size_t count, size_t *errors,
                                     size_t *warnings, size_t *notes) {
    *errors = 0;
    *warnings = 0;
    *notes = 0;
    for (size_t idx = 0; idx < count; idx++) {
        switch (records[idx].severity) {
        case CG_DIAG_SEVERITY_ERROR:
            (*errors)++;
            break;
        case CG_DIAG_SEVERITY_WARNING:
            (*warnings)++;
            break;
        default:
            (*notes)++;
            break;
        }
    }
}

/* Appends `text` as a JSON string body between quotes: quotes and backslashes
 * are escaped, the common control characters use short escapes, and other
 * control characters use \u00XX (bytes of valid UTF-8 pass through). */
// NOLINTBEGIN(readability-function-cognitive-complexity)
static bool cg_diag_json_append_string(cg_diag_buffer_t *buffer, const char *text) {
    if (!cg_diag_buffer_append(buffer, "\"")) {
        return false;
    }
    for (size_t idx = 0; text[idx] != '\0'; idx++) {
        unsigned char current = (unsigned char)text[idx];
        switch (current) {
        case '"':
            if (!cg_diag_buffer_append(buffer, "\\\"")) {
                return false;
            }
            break;
        case '\\':
            if (!cg_diag_buffer_append(buffer, "\\\\")) {
                return false;
            }
            break;
        case '\n':
            if (!cg_diag_buffer_append(buffer, "\\n")) {
                return false;
            }
            break;
        case '\r':
            if (!cg_diag_buffer_append(buffer, "\\r")) {
                return false;
            }
            break;
        case '\t':
            if (!cg_diag_buffer_append(buffer, "\\t")) {
                return false;
            }
            break;
        default:
            if (current < 0x20) {
                char escape[7];
                (void)snprintf(escape, sizeof(escape), "\\u%04x", current);
                if (!cg_diag_buffer_append(buffer, escape)) {
                    return false;
                }
            } else if (!cg_diag_buffer_appendn(buffer, (const char *)&current, 1)) {
                return false;
            }
            break;
        }
    }
    return cg_diag_buffer_append(buffer, "\"");
}
// NOLINTEND(readability-function-cognitive-complexity)

/* Appends a nullable string field as a JSON string or the null literal. */
static bool cg_diag_json_append_nullable(cg_diag_buffer_t *buffer, const char *text) {
    if (text == NULL) {
        return cg_diag_buffer_append(buffer, "null");
    }
    return cg_diag_json_append_string(buffer, text);
}

/* Appends one finding object to the JSON findings array. */
static bool cg_diag_json_append_finding(cg_diag_buffer_t *buffer, const cg_diag_record_t *record) {
    const char *finding_id = cg_diag_id(record->kind);
    const char *severity =
        cg_diag_table_at(severity_tokens, CG_DIAG_ARRAY_COUNT(severity_tokens), record->severity);
    const char *confidence = cg_diag_table_at(
        confidence_tokens, CG_DIAG_ARRAY_COUNT(confidence_tokens), record->confidence);
    const char *category =
        cg_diag_table_at(category_tokens, CG_DIAG_ARRAY_COUNT(category_tokens), record->category);
    if (!cg_diag_buffer_appendf(buffer,
                                "    {\n      \"id\": \"%s\",\n      \"severity\": \"%s\",\n"
                                "      \"confidence\": \"%s\",\n      \"category\": \"%s\",\n",
                                finding_id != NULL ? finding_id : "CGRD-UNKNOWN",
                                severity != NULL ? severity : "unknown",
                                confidence != NULL ? confidence : "unknown",
                                category != NULL ? category : "unknown")) {
        return false;
    }
    if (!cg_diag_buffer_appendf(buffer, "      \"file\": ")) {
        return false;
    }
    if (!cg_diag_json_append_nullable(buffer, record->file) ||
        !cg_diag_buffer_appendf(buffer, ",\n      \"line\": %u,\n", record->line) ||
        !cg_diag_buffer_append(buffer, "      \"function\": ")) {
        return false;
    }
    if (!cg_diag_json_append_nullable(buffer, record->function) ||
        !cg_diag_buffer_append(buffer, ",\n      \"expression\": ")) {
        return false;
    }
    if (!cg_diag_json_append_nullable(buffer, record->expression)) {
        return false;
    }
    return cg_diag_buffer_append(buffer, "\n    }");
}

char *cg_diag_render_json(const cg_diag_record_t *records, size_t count, char *err_buf,
                          size_t err_buf_size) {
    if (records == NULL && count > 0) {
        cg_diag_set_error(err_buf, err_buf_size, "null records");
        return NULL;
    }
    /* count > 0 with NULL records was rejected above; the counting loop
     * never dereferences a NULL records pointer at count 0. */
    size_t errors = 0;
    size_t warnings = 0;
    size_t notes = 0;
    cg_diag_count_severities(records, count, &errors, &warnings, &notes);
    cg_diag_buffer_t buffer;
    memset(&buffer, 0, sizeof(buffer));
    bool render_ok = cg_diag_buffer_appendf(
        &buffer,
        "{\n  \"schema\": \"cguard.diagnostics\",\n  \"version\": %d,\n  \"tool\": \"cguard\",\n",
        CG_DIAG_JSON_SCHEMA_VERSION);
    render_ok = render_ok && cg_diag_buffer_append(&buffer, "  \"tool_version\": ");
    render_ok = render_ok && cg_diag_json_append_string(&buffer, cguard_version());
    render_ok = render_ok &&
                cg_diag_buffer_appendf(&buffer,
                                       ",\n  \"totals\": {\"findings\": %zu, \"errors\": %zu, "
                                       "\"warnings\": %zu, \"notes\": %zu},\n  \"findings\": [",
                                       count, errors, warnings, notes);
    for (size_t idx = 0; render_ok && idx < count; idx++) {
        render_ok = cg_diag_buffer_append(&buffer, idx == 0 ? "\n" : ",\n") &&
                    cg_diag_json_append_finding(&buffer, &records[idx]);
    }
    render_ok = render_ok && cg_diag_buffer_append(&buffer, count == 0 ? "]\n}\n" : "\n  ]\n}\n");
    if (!render_ok || buffer.oom) {
        free(buffer.items);
        cg_diag_set_error(err_buf, err_buf_size, "allocation failed");
        return NULL;
    }
    return buffer.items;
}

/* --- Text summary rendering --- */

/* The per-kind one-line message of the text summary: the kind's concise
 * characterization (the pointer and function identities ride in the line's
 * qualifiers). */
static const char *const summary_messages[] = {
    [CG_DIAG_USE_AFTER_FREE] = "a pointer may reference the resource after its release",
    [CG_DIAG_DOUBLE_FREE] = "the resource is released more than once",
    [CG_DIAG_MEMORY_LEAK] = "the resource may still be allocated when the function ends",
    [CG_DIAG_INVALID_FREE] = "the release does not act on a live allocation",
    [CG_DIAG_USE_AFTER_INVALIDATION] =
        "a pointer still references the old allocation after its replacement",
    [CG_DIAG_CONFLICTING_BORROW] =
        "an access overlaps another borrow of the resource (policy violation)",
    [CG_DIAG_DANGLING_REFERENCE] =
        "the returned pointer references storage whose lifetime ends with the function",
};

/* Appends "N word" with the plural "words" for every count but exactly 1
 * (the totals line's stable shape). */
static void cg_diag_append_counted(cg_diag_buffer_t *buffer, size_t count, const char *word) {
    (void)cg_diag_buffer_appendf(buffer, "%zu %s%s", count, word, count == 1 ? "" : "s");
}

char *cg_diag_render_text(const cg_diag_record_t *records, size_t count, char *err_buf,
                          size_t err_buf_size) {
    if (records == NULL && count > 0) {
        cg_diag_set_error(err_buf, err_buf_size, "null records");
        return NULL;
    }
    size_t errors = 0;
    size_t warnings = 0;
    size_t notes = 0;
    cg_diag_count_severities(records, count, &errors, &warnings, &notes);
    cg_diag_buffer_t buffer;
    memset(&buffer, 0, sizeof(buffer));
    for (size_t idx = 0; idx < count; idx++) {
        const cg_diag_record_t *record = &records[idx];
        const char *finding_id = cg_diag_id(record->kind);
        const char *severity =
            cg_diag_tag_name(severity_names, CG_DIAG_ARRAY_COUNT(severity_names), record->severity);
        const char *message =
            cg_diag_table_at(summary_messages, CG_DIAG_ARRAY_COUNT(summary_messages), record->kind);
        (void)cg_diag_buffer_appendf(&buffer, "%s:%u: %s: %s: %s",
                                     record->file != NULL ? record->file : "?", record->line,
                                     severity, finding_id != NULL ? finding_id : "CGRD-UNKNOWN",
                                     message != NULL ? message : "unclassified finding");
        if (record->expression != NULL) {
            (void)cg_diag_buffer_appendf(&buffer, " (expression '%s')", record->expression);
        }
        if (record->function != NULL) {
            (void)cg_diag_buffer_appendf(&buffer, " (in '%s')", record->function);
        }
        (void)cg_diag_buffer_append(&buffer, "\n");
    }
    (void)cg_diag_buffer_append(&buffer, "cguard: ");
    cg_diag_append_counted(&buffer, count, "finding");
    (void)cg_diag_buffer_append(&buffer, " (");
    cg_diag_append_counted(&buffer, errors, "error");
    (void)cg_diag_buffer_append(&buffer, ", ");
    cg_diag_append_counted(&buffer, warnings, "warning");
    (void)cg_diag_buffer_append(&buffer, ", ");
    cg_diag_append_counted(&buffer, notes, "note");
    (void)cg_diag_buffer_append(&buffer, ")\n");
    if (buffer.oom) {
        free(buffer.items);
        cg_diag_set_error(err_buf, err_buf_size, "allocation failed");
        return NULL;
    }
    return buffer.items;
}

/* --- Finding-identifier knowledge base --- */

/* The per-kind knowledge-base description: what the finding means. */
static const char *const knowledge_descriptions[] = {
    [CG_DIAG_USE_AFTER_FREE] =
        "A pointer may reference a resource after its release. The release invalidates the "
        "allocation; a later access through the pointer reads or writes storage that is no "
        "longer alive.",
    [CG_DIAG_DOUBLE_FREE] =
        "The same resource is released more than once. Only the first release acts on a live "
        "allocation; later releases act on storage the allocator may already have reused.",
    [CG_DIAG_MEMORY_LEAK] =
        "A resource may still be allocated when the function ends without a release or a "
        "replacement: the allocation becomes unreachable and can no longer be freed.",
    [CG_DIAG_INVALID_FREE] =
        "A release acts on storage that is not a live allocation: storage that was never "
        "allocated, or an allocation whose lifetime a replacement already moved.",
    [CG_DIAG_USE_AFTER_INVALIDATION] =
        "A pointer still references the old allocation after a replacement moved the "
        "allocation's lifetime. The pointer is stale; accessing it acts on moved storage.",
    [CG_DIAG_CONFLICTING_BORROW] =
        "An access overlaps another borrow of the resource: the exclusive-borrow policy "
        "requires a mutable borrow not to overlap with other accesses to the same resource. "
        "This is a CGuard policy violation, not necessarily a C memory-safety defect.",
    [CG_DIAG_DANGLING_REFERENCE] =
        "A returned pointer references storage whose lifetime ends with the function (a local "
        "variable or parameter). Using the pointer afterwards accesses storage that is no "
        "longer alive.",
};

/* Fills `out` from the knowledge tables at `kind`. */
static void cg_diag_knowledge_fill(cg_diag_id_info_t *out, size_t kind) {
    out->id = finding_ids[kind];
    out->description = knowledge_descriptions[kind];
    out->correction = correction_texts[kind];
}

size_t cg_diag_id_info_count(void) {
    return CG_DIAG_ARRAY_COUNT(finding_ids);
}

bool cg_diag_id_info_lookup(const char *identifier, cg_diag_id_info_t *out) {
    if (identifier == NULL || out == NULL) {
        return false;
    }
    for (size_t kind = 0; kind < CG_DIAG_ARRAY_COUNT(finding_ids); kind++) {
        if (finding_ids[kind] != NULL && strcmp(finding_ids[kind], identifier) == 0) {
            cg_diag_knowledge_fill(out, kind);
            return true;
        }
    }
    return false;
}

bool cg_diag_id_info_at(size_t index, cg_diag_id_info_t *out) {
    if (out == NULL || index >= CG_DIAG_ARRAY_COUNT(finding_ids)) {
        return false;
    }
    cg_diag_knowledge_fill(out, index);
    return true;
}
