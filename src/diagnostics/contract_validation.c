#include "cguard/contract_validation.h"

#include "cguard/contracts.h"
#include "cguard/ir.h"
#include "cguard/summaries.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Contract validation: cross-checking user-defined contracts against the
 * behavior inferred from function bodies (see cguard/contract_validation.h).
 *
 * Only positive contradictions are reported — the body affirmatively does
 * what the contract forbids — because the summaries understate consumption
 * and owned returns by design, so an absent release or owned return is not
 * evidence against a consume/owned contract. The explanations are composed
 * from the conflict record and the module it was derived from; no message
 * depends on a template keyed to anything but the conflict's kind.
 */

/* Sentinel: no module function matched the contract name. */
#define CG_CONTRACT_NO_FUNCTION ((size_t)-1)

static const char *const conflict_ids[] = {
    [CG_CONTRACT_CONFLICT_PARAM_RELEASE] = "CGRD-CONTRACT-PARAM-RELEASE",
    [CG_CONTRACT_CONFLICT_RETURN_OWNED] = "CGRD-CONTRACT-RETURN-OWNED",
    [CG_CONTRACT_CONFLICT_PARAM_INDEX] = "CGRD-CONTRACT-PARAM-INDEX",
};

#define CG_CONTRACT_ARRAY_COUNT(array) (sizeof(array) / sizeof((array)[0]))

const char *cg_contract_conflict_id(cg_contract_conflict_kind_t kind) {
    if ((size_t)kind >= CG_CONTRACT_ARRAY_COUNT(conflict_ids)) {
        return NULL;
    }
    return conflict_ids[kind];
}

/* --- Module function lookup --- */

/*
 * The module function index whose name matches `name`, preferring a function
 * with a body (the definition) over one without (a declaration), or
 * CG_CONTRACT_NO_FUNCTION when no module function carries the name.
 */
static size_t cg_contract_find_function(const cg_ir_module_t *module, const char *name) {
    if (name == NULL) {
        return CG_CONTRACT_NO_FUNCTION;
    }
    size_t first_declaration = CG_CONTRACT_NO_FUNCTION;
    size_t count = cg_ir_module_function_count(module);
    for (size_t idx = 0; idx < count; idx++) {
        const cg_ir_function_t *func = cg_ir_module_function_at(module, idx);
        if (func == NULL || func->name == NULL || strcmp(func->name, name) != 0) {
            continue;
        }
        if (func->body != NULL) {
            return idx;
        }
        if (first_declaration == CG_CONTRACT_NO_FUNCTION) {
            first_declaration = idx;
        }
    }
    return first_declaration;
}

/* --- Conflict collection --- */

/* A growable conflict list. */
typedef struct cg_contract_conflict_list {
    cg_contract_conflict_t *items;
    size_t count;
    size_t capacity;
    bool oom;
} cg_contract_conflict_list_t;

static bool cg_contract_conflict_push(cg_contract_conflict_list_t *list,
                                      const cg_contract_conflict_t *conflict) {
    if (list->count == list->capacity) {
        size_t capacity = list->capacity == 0 ? 8 : list->capacity * 2;
        cg_contract_conflict_t *grown =
            (cg_contract_conflict_t *)realloc(list->items, capacity * sizeof(*grown));
        if (grown == NULL) {
            list->oom = true;
            return false;
        }
        list->items = grown;
        list->capacity = capacity;
    }
    list->items[list->count++] = *conflict;
    return true;
}

/* True when the summary records release/forward evidence for `param`, writing
 * the first such evidence's site to *site. False when none is recorded (the
 * caller falls back to the function's span). */
static bool cg_contract_release_site(const cg_sum_solution_t *summaries, size_t function,
                                     size_t param, cg_ir_span_t *site) {
    size_t evidence_count = cg_sum_param_evidence_count(summaries, function, param);
    for (size_t idx = 0; idx < evidence_count; idx++) {
        const cg_sum_evidence_t *evidence =
            cg_sum_param_evidence_at(summaries, function, param, idx);
        if (evidence == NULL) {
            continue;
        }
        if (evidence->kind == CG_SUM_EVIDENCE_RELEASED ||
            evidence->kind == CG_SUM_EVIDENCE_FORWARDED) {
            *site = evidence->site;
            return true;
        }
    }
    return false;
}

/* Checks one user contract against the function it names; `list` collects
 * the conflicts. Returns false on allocation failure. */
static bool cg_contract_check_one(cg_contract_validation_t *validation,
                                  const cg_sum_solution_t *summaries, const cg_contract_t *contract,
                                  cg_contract_conflict_list_t *list) {
    size_t function = cg_contract_find_function(validation->module, contract->name);
    if (function == CG_CONTRACT_NO_FUNCTION) {
        /* An external model: no body in the module to validate against. */
        return true;
    }
    const cg_ir_function_t *target = cg_ir_module_function_at(validation->module, function);
    if (target == NULL) {
        return true;
    }
    bool has_body = target->body != NULL;
    for (size_t idx = 0; idx < contract->parameter_count; idx++) {
        const cg_contract_parameter_t *parameter = &contract->parameters[idx];
        cg_contract_conflict_t conflict;
        memset(&conflict, 0, sizeof(conflict));
        conflict.function = function;
        conflict.param = parameter->index;
        if (parameter->index >= target->param_count) {
            conflict.kind = CG_CONTRACT_CONFLICT_PARAM_INDEX;
            conflict.site = target->span;
            if (!cg_contract_conflict_push(list, &conflict)) {
                return false;
            }
            continue;
        }
        if (has_body && parameter->behavior == CG_CONTRACT_PARAM_BORROW &&
            cg_sum_param_releases(summaries, function, parameter->index)) {
            conflict.kind = CG_CONTRACT_CONFLICT_PARAM_RELEASE;
            conflict.site = target->span;
            (void)cg_contract_release_site(summaries, function, parameter->index, &conflict.site);
            if (!cg_contract_conflict_push(list, &conflict)) {
                return false;
            }
        }
    }
    if (has_body && contract->has_return &&
        contract->return_behavior == CG_CONTRACT_RETURN_BORROWED &&
        cg_sum_returns_owned(summaries, function)) {
        cg_contract_conflict_t conflict;
        memset(&conflict, 0, sizeof(conflict));
        conflict.kind = CG_CONTRACT_CONFLICT_RETURN_OWNED;
        conflict.function = function;
        conflict.param = CG_CONTRACT_NO_PARAM;
        conflict.site = target->span;
        size_t return_count = cg_sum_return_count(summaries, function);
        if (return_count > 0) {
            const cg_sum_return_t *ret = cg_sum_return_at(summaries, function, 0);
            if (ret != NULL) {
                conflict.site = ret->site;
            }
        }
        return cg_contract_conflict_push(list, &conflict);
    }
    return true;
}

cg_contract_validation_t *cg_contract_validate(const cg_ir_module_t *module,
                                               const cg_sum_solution_t *summaries,
                                               const cg_contract_registry_t *registry) {
    if (module == NULL || summaries == NULL) {
        return NULL;
    }
    cg_contract_validation_t *validation =
        (cg_contract_validation_t *)calloc(1, sizeof(*validation));
    if (validation == NULL) {
        return NULL;
    }
    validation->module = module;
    if (registry == NULL || registry->count == 0) {
        return validation;
    }
    cg_contract_conflict_list_t list;
    memset(&list, 0, sizeof(list));
    bool succeeded = true;
    for (size_t idx = 0; succeeded && idx < registry->count; idx++) {
        succeeded = cg_contract_check_one(validation, summaries, &registry->contracts[idx], &list);
    }
    if (!succeeded) {
        free(list.items);
        cg_contract_validation_free(validation);
        return NULL;
    }
    validation->conflicts = list.items;
    validation->conflict_count = list.count;
    return validation;
}

void cg_contract_validation_free(cg_contract_validation_t *validation) {
    if (validation == NULL) {
        return;
    }
    free(validation->conflicts);
    validation->conflicts = NULL;
    validation->conflict_count = 0;
    free(validation);
}

/* --- Explanation rendering --- */

/* A growable text buffer for explanation building. */
typedef struct cg_contract_buffer {
    char *items;
    size_t count;
    size_t capacity;
    bool oom;
} cg_contract_buffer_t;

static bool cg_contract_buffer_reserve(cg_contract_buffer_t *buffer, size_t needed) {
    if (needed <= buffer->capacity) {
        return true;
    }
    size_t new_capacity = buffer->capacity == 0 ? 64 : buffer->capacity;
    while (new_capacity < needed) {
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

static bool cg_contract_buffer_append(cg_contract_buffer_t *buffer, const char *text) {
    size_t length = strlen(text);
    if (!cg_contract_buffer_reserve(buffer, buffer->count + length + 1)) {
        return false;
    }
    memcpy(buffer->items + buffer->count, text, length + 1);
    buffer->count += length;
    return true;
}

static bool cg_contract_buffer_appendf(cg_contract_buffer_t *buffer, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int needed = vsnprintf(NULL, 0, format, args);
    va_end(args);
    if (needed < 0 || !cg_contract_buffer_reserve(buffer, buffer->count + (size_t)needed + 1)) {
        buffer->oom = true;
        return false;
    }
    va_start(args, format);
    (void)vsnprintf(buffer->items + buffer->count, (size_t)needed + 1, format, args);
    va_end(args);
    buffer->count += (size_t)needed;
    return true;
}

/* Appends a span's source location: "file:line:column" when the span carries
 * a file, else "line N". */
static void cg_contract_append_location(cg_contract_buffer_t *buffer, cg_ir_span_t span) {
    if (span.begin.file != NULL) {
        (void)cg_contract_buffer_appendf(buffer, "%s:%u:%u", span.begin.file, span.begin.line,
                                         span.begin.column);
    } else {
        (void)cg_contract_buffer_appendf(buffer, "line %u", span.begin.line);
    }
}

/* Appends the suggested-correction clause for `kind`. */
static void cg_contract_append_correction(cg_contract_buffer_t *buffer,
                                          cg_contract_conflict_kind_t kind) {
    const char *correction = NULL;
    switch (kind) {
    case CG_CONTRACT_CONFLICT_PARAM_RELEASE:
        correction = "Declare the parameter as consumed, or keep the body from releasing the "
                     "incoming value.";
        break;
    case CG_CONTRACT_CONFLICT_RETURN_OWNED:
        correction = "Declare the return as owned, or keep the body from returning a newly "
                     "allocated resource.";
        break;
    case CG_CONTRACT_CONFLICT_PARAM_INDEX:
        correction = "Remove the parameter declaration or correct its index to match the "
                     "function's parameter list.";
        break;
    }
    (void)cg_contract_buffer_append(buffer, "Suggested correction:\n    ");
    (void)cg_contract_buffer_append(buffer,
                                    correction != NULL ? correction : "Review the conflict.");
    (void)cg_contract_buffer_append(buffer, "\n");
}

char *cg_contract_conflict_explain(const cg_contract_validation_t *validation, size_t index) {
    if (validation == NULL || validation->conflicts == NULL ||
        index >= validation->conflict_count) {
        return NULL;
    }
    const cg_contract_conflict_t *conflict = &validation->conflicts[index];
    const cg_ir_function_t *target =
        cg_ir_module_function_at(validation->module, conflict->function);
    const char *function_name = (target != NULL && target->name != NULL) ? target->name : "?";
    cg_contract_buffer_t buffer;
    memset(&buffer, 0, sizeof(buffer));
    const char *conflict_id = cg_contract_conflict_id(conflict->kind);
    (void)cg_contract_buffer_appendf(&buffer, "%s\n\n",
                                     conflict_id != NULL ? conflict_id : "CGRD-UNKNOWN");
    (void)cg_contract_buffer_appendf(&buffer, "Contract: %s\n", function_name);
    switch (conflict->kind) {
    case CG_CONTRACT_CONFLICT_PARAM_RELEASE: {
        const char *param_name = NULL;
        if (target != NULL && conflict->param < target->param_count &&
            target->params[conflict->param] != NULL) {
            param_name = target->params[conflict->param]->name;
        }
        (void)cg_contract_buffer_appendf(&buffer, "Parameter: %zu", conflict->param);
        if (param_name != NULL) {
            (void)cg_contract_buffer_appendf(&buffer, " (%s)", param_name);
        }
        (void)cg_contract_buffer_append(
            &buffer, "\nConflict: the contract declares this parameter as borrowed, but the "
                     "analyzed body may release the incoming value.\n\n");
        break;
    }
    case CG_CONTRACT_CONFLICT_RETURN_OWNED:
        (void)cg_contract_buffer_append(
            &buffer, "Return: borrowed\nConflict: the contract declares a borrowed return, but the "
                     "analyzed body may return an owned resource.\n\n");
        break;
    case CG_CONTRACT_CONFLICT_PARAM_INDEX: {
        size_t param_count = (target != NULL) ? target->param_count : 0;
        (void)cg_contract_buffer_appendf(&buffer,
                                         "Parameter: %zu\nConflict: the contract "
                                         "declares this parameter, but the function "
                                         "has %zu parameter(s).\n\n",
                                         conflict->param, param_count);
        break;
    }
    }
    (void)cg_contract_buffer_appendf(&buffer, "Evidence:\n    ");
    cg_contract_append_location(&buffer, conflict->site);
    (void)cg_contract_buffer_append(&buffer, "\n\n");
    cg_contract_append_correction(&buffer, conflict->kind);
    if (buffer.oom) {
        free(buffer.items);
        return NULL;
    }
    return buffer.items;
}
