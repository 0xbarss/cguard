#include "cguard/diagnostic.h"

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

/* Appends the suggested-correction clause for `kind`. */
static void cg_diag_append_correction(cg_diag_buffer_t *buffer, cg_diag_finding_kind_t kind) {
    const char *correction = NULL;
    switch (kind) {
    case CG_DIAG_USE_AFTER_FREE:
        correction = "Avoid accessing the resource after release.";
        break;
    case CG_DIAG_DOUBLE_FREE:
        correction = "Release the resource at most once on every path.";
        break;
    case CG_DIAG_MEMORY_LEAK:
        correction = "Release the resource on every path that can reach the end of the "
                     "function.";
        break;
    case CG_DIAG_INVALID_FREE:
        correction = "Release only pointers that identify a live allocation; do not free "
                     "storage that was never allocated, and do not release an allocation "
                     "whose lifetime moved.";
        break;
    case CG_DIAG_USE_AFTER_INVALIDATION:
        correction = "Use the pointer returned by the replacement; drop aliases to the old "
                     "allocation.";
        break;
    case CG_DIAG_CONFLICTING_BORROW:
        correction = "Scope the accesses so a mutable borrow does not overlap with other borrows "
                     "of the resource; end the earlier borrow (or drop the alias) before the "
                     "later access.";
        break;
    case CG_DIAG_DANGLING_REFERENCE:
        correction = "Return storage that outlives the function (a heap allocation with its "
                     "lifetime transferred to the caller, or global storage); do not return the "
                     "address of a local variable or parameter.";
        break;
    }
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
    (void)cg_diag_buffer_appendf(&buffer, "Confidence: %s\n",
                                 cg_diag_tag_name(confidence_names,
                                                  CG_DIAG_ARRAY_COUNT(confidence_names),
                                                  finding->confidence));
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