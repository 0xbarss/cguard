#ifndef CGUARD_IR_INTERNAL_H
#define CGUARD_IR_INTERNAL_H

#include <stddef.h>

#include "cguard/ir.h"

/*
 * Module-internal helpers for the IR data model.
 *
 * Every IR node lives in one of the module's typed pools. Pools own their
 * item structs; optional item destructors release sub-resources (arrays)
 * that are not part of the item struct itself. Interned strings are owned
 * by the strings pool and never freed by node destructors.
 */

typedef void (*cg_ir_item_free_fn)(void *item);

typedef struct cg_ir_pool {
    void **items;
    size_t count;
    size_t capacity;
    cg_ir_item_free_fn item_free;
} cg_ir_pool_t;

struct cg_ir_module {
    cg_ir_pool_t types;
    cg_ir_pool_t exprs;
    cg_ir_pool_t stmts;
    cg_ir_pool_t variables;
    /* Borrowed pointers to the global variables (owned by the `variables`
     * pool), in insertion order. A plain array, not a pool: the pools free
     * their items' memory, and these items are owned elsewhere. */
    cg_ir_variable_t **globals;
    size_t global_count;
    size_t global_capacity;
    cg_ir_pool_t functions;
    cg_ir_pool_t strings;
    const cg_ir_type_t *cached_void;
    const cg_ir_type_t *cached_bool;
    const cg_ir_type_t *cached_unknown;
};

bool cg_ir_pool_init(cg_ir_pool_t *pool, cg_ir_item_free_fn item_free);
bool cg_ir_pool_push(cg_ir_pool_t *pool, void *item);
void cg_ir_pool_free(cg_ir_pool_t *pool);

const char *cg_ir_intern(cg_ir_module_t *module, const char *str);
cg_ir_span_t cg_ir_span_copy(cg_ir_module_t *module, cg_ir_span_t span);
void cg_ir_span_init(cg_ir_span_t *span);

void cg_ir_type_item_free(void *item);
void cg_ir_expr_item_free(void *item);
void cg_ir_stmt_item_free(void *item);
void cg_ir_function_item_free(void *item);

cg_ir_type_t *cg_ir_type_new(cg_ir_module_t *module, cg_ir_type_kind_t kind);

#endif /* CGUARD_IR_INTERNAL_H */