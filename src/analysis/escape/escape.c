#include "cguard/escape.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * The escape vocabulary implementation (see cguard/escape.h): record
 * comparison for deduplication, the growable list, and mechanism naming.
 * Storage is owned by the list; names and anchor expressions are borrowed.
 */

static bool cg_escape_record_equal(const cg_escape_record_t *left,
                                   const cg_escape_record_t *right) {
    if (left->mechanism != right->mechanism || left->resource != right->resource ||
        left->target != right->target || left->anchor != right->anchor) {
        return false;
    }
    if (left->callee_name == right->callee_name) {
        return true;
    }
    if (left->callee_name == NULL || right->callee_name == NULL) {
        return false;
    }
    return strcmp(left->callee_name, right->callee_name) == 0;
}

bool cg_escape_list_add(cg_escape_list_t *list, const cg_escape_record_t *record) {
    if (list == NULL || record == NULL) {
        return false;
    }
    for (size_t idx = 0; idx < list->count; idx++) {
        if (cg_escape_record_equal(&list->records[idx], record)) {
            return true;
        }
    }
    if (list->count == list->capacity) {
        size_t capacity = list->capacity == 0 ? 8 : list->capacity * 2;
        if (capacity > SIZE_MAX / sizeof(cg_escape_record_t)) {
            return false;
        }
        cg_escape_record_t *grown =
            (cg_escape_record_t *)realloc(list->records, capacity * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        list->records = grown;
        list->capacity = capacity;
    }
    list->records[list->count++] = *record;
    return true;
}

bool cg_escape_list_contains(const cg_escape_list_t *list, size_t resource) {
    if (list == NULL) {
        return false;
    }
    for (size_t idx = 0; idx < list->count; idx++) {
        if (list->records[idx].resource == resource) {
            return true;
        }
    }
    return false;
}

const char *cg_escape_mechanism_name(cg_escape_mechanism_t mechanism) {
    switch (mechanism) {
    case CG_ESCAPE_MECHANISM_RETURN:
        return "return";
    case CG_ESCAPE_MECHANISM_OUT_PARAM:
        return "out-parameter";
    case CG_ESCAPE_MECHANISM_EXTERNAL_CALL:
        return "external call";
    case CG_ESCAPE_MECHANISM_GLOBAL:
        return "global";
    case CG_ESCAPE_MECHANISM_FIELD:
        return "struct field";
    case CG_ESCAPE_MECHANISM_CALLBACK:
        return "callback";
    case CG_ESCAPE_MECHANISM_THREAD:
        return "thread";
    }
    return "unknown";
}
