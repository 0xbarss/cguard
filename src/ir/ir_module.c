#include "cguard/ir.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ir_internal.h"

#define CG_IR_POOL_INITIAL_CAPACITY ((size_t)8)

bool cg_ir_pool_init(cg_ir_pool_t *pool, cg_ir_item_free_fn item_free) {
    if (pool == NULL) {
        return false;
    }
    pool->items = NULL;
    pool->count = 0;
    pool->capacity = 0;
    pool->item_free = item_free;
    return true;
}

bool cg_ir_pool_push(cg_ir_pool_t *pool, void *item) {
    if (pool == NULL || item == NULL) {
        return false;
    }
    if (pool->count == SIZE_MAX) {
        return false;
    }
    if (pool->count == pool->capacity) {
        size_t next_capacity =
            pool->capacity == 0 ? CG_IR_POOL_INITIAL_CAPACITY : pool->capacity * 2;
        if (next_capacity < pool->capacity) {
            return false;
        }
        void **resized = (void **)realloc((void *)pool->items, next_capacity * sizeof(*resized));
        if (resized == NULL) {
            return false;
        }
        pool->items = resized;
        pool->capacity = next_capacity;
    }
    pool->items[pool->count] = item;
    pool->count++;
    return true;
}

void cg_ir_pool_free(cg_ir_pool_t *pool) {
    if (pool == NULL) {
        return;
    }
    if (pool->items != NULL) {
        for (size_t idx = 0; idx < pool->count; idx++) {
            if (pool->item_free != NULL) {
                pool->item_free(pool->items[idx]);
            }
            free(pool->items[idx]);
        }
        free((void *)pool->items);
    }
    pool->items = NULL;
    pool->count = 0;
    pool->capacity = 0;
}

const char *cg_ir_module_intern_str(cg_ir_module_t *module, const char *str) {
    return cg_ir_intern(module, str);
}

const char *cg_ir_intern(cg_ir_module_t *module, const char *str) {
    if (module == NULL || str == NULL) {
        return NULL;
    }
    for (size_t idx = 0; idx < module->strings.count; idx++) {
        const char *candidate = (const char *)module->strings.items[idx];
        if (strcmp(candidate, str) == 0) {
            return candidate;
        }
    }
    size_t len = strlen(str);
    char *copy = (char *)malloc(len + 1);
    if (copy == NULL) {
        return NULL;
    }
    memcpy(copy, str, len + 1);
    if (!cg_ir_pool_push(&module->strings, copy)) {
        free(copy);
        return NULL;
    }
    return copy;
}

void cg_ir_span_init(cg_ir_span_t *span) {
    if (span == NULL) {
        return;
    }
    span->begin.file = NULL;
    span->begin.line = 0;
    span->begin.column = 0;
    span->end.file = NULL;
    span->end.line = 0;
    span->end.column = 0;
}

cg_ir_span_t cg_ir_span_copy(cg_ir_module_t *module, cg_ir_span_t span) {
    cg_ir_span_t result;
    cg_ir_span_init(&result);
    if (span.begin.file != NULL) {
        result.begin.file = cg_ir_intern(module, span.begin.file);
    }
    result.begin.line = span.begin.line;
    result.begin.column = span.begin.column;
    result.end.line = span.end.line;
    result.end.column = span.end.column;
    if (span.end.file != NULL) {
        result.end.file = cg_ir_intern(module, span.end.file);
    } else {
        result.end.file = result.begin.file;
    }
    return result;
}

void cg_ir_type_item_free(void *item) {
    cg_ir_type_t *type = (cg_ir_type_t *)item;
    free((void *)type->params);
    free(type->fields);
    type->params = NULL;
    type->fields = NULL;
}

cg_ir_type_t *cg_ir_type_new(cg_ir_module_t *module, cg_ir_type_kind_t kind) {
    if (module == NULL) {
        return NULL;
    }
    cg_ir_type_t *type = (cg_ir_type_t *)calloc(1, sizeof(*type));
    if (type == NULL) {
        return NULL;
    }
    type->kind = kind;
    type->array_length = CG_IR_ARRAY_LEN_UNKNOWN;
    if (!cg_ir_pool_push(&module->types, type)) {
        free(type);
        return NULL;
    }
    return type;
}

const cg_ir_type_t *cg_ir_type_unknown(cg_ir_module_t *module) {
    if (module == NULL) {
        return NULL;
    }
    if (module->cached_unknown != NULL) {
        return module->cached_unknown;
    }
    const cg_ir_type_t *type = cg_ir_type_new(module, CG_IR_TYPE_UNKNOWN);
    module->cached_unknown = type;
    return type;
}

const cg_ir_type_t *cg_ir_type_void(cg_ir_module_t *module) {
    if (module == NULL) {
        return NULL;
    }
    if (module->cached_void != NULL) {
        return module->cached_void;
    }
    const cg_ir_type_t *type = cg_ir_type_new(module, CG_IR_TYPE_VOID);
    module->cached_void = type;
    return type;
}

const cg_ir_type_t *cg_ir_type_bool(cg_ir_module_t *module) {
    if (module == NULL) {
        return NULL;
    }
    if (module->cached_bool != NULL) {
        return module->cached_bool;
    }
    const cg_ir_type_t *type = cg_ir_type_new(module, CG_IR_TYPE_BOOL);
    module->cached_bool = type;
    return type;
}

const cg_ir_type_t *cg_ir_type_integer(cg_ir_module_t *module, unsigned int width_bits,
                                       bool is_signed) {
    if (width_bits != 8 && width_bits != 16 && width_bits != 32 && width_bits != 64 &&
        width_bits != 128) {
        return NULL;
    }
    cg_ir_type_t *type = cg_ir_type_new(module, CG_IR_TYPE_INTEGER);
    if (type == NULL) {
        return NULL;
    }
    type->width_bits = width_bits;
    type->is_signed = is_signed;
    return type;
}

const cg_ir_type_t *cg_ir_type_float(cg_ir_module_t *module, unsigned int width_bits) {
    if (width_bits != 32 && width_bits != 64 && width_bits != 128) {
        return NULL;
    }
    cg_ir_type_t *type = cg_ir_type_new(module, CG_IR_TYPE_FLOAT);
    if (type == NULL) {
        return NULL;
    }
    type->width_bits = width_bits;
    return type;
}

const cg_ir_type_t *cg_ir_type_pointer(cg_ir_module_t *module, const cg_ir_type_t *pointee) {
    if (pointee == NULL) {
        return NULL;
    }
    cg_ir_type_t *type = cg_ir_type_new(module, CG_IR_TYPE_POINTER);
    if (type == NULL) {
        return NULL;
    }
    type->child = pointee;
    return type;
}

const cg_ir_type_t *cg_ir_type_array(cg_ir_module_t *module, const cg_ir_type_t *element,
                                     size_t length) {
    if (element == NULL) {
        return NULL;
    }
    cg_ir_type_t *type = cg_ir_type_new(module, CG_IR_TYPE_ARRAY);
    if (type == NULL) {
        return NULL;
    }
    type->child = element;
    type->array_length = length;
    return type;
}

const cg_ir_type_t *cg_ir_type_composite(cg_ir_module_t *module, cg_ir_type_kind_t kind,
                                         const cg_ir_field_t *fields, size_t field_count) {
    if (kind != CG_IR_TYPE_STRUCT && kind != CG_IR_TYPE_UNION) {
        return NULL;
    }
    if (field_count > 0 && fields == NULL) {
        return NULL;
    }

    cg_ir_field_t *fields_copy = NULL;
    if (field_count > 0) {
        fields_copy = (cg_ir_field_t *)malloc(field_count * sizeof(*fields_copy));
        if (fields_copy == NULL) {
            return NULL;
        }
        memcpy(fields_copy, fields, field_count * sizeof(*fields_copy));
        for (size_t idx = 0; idx < field_count; idx++) {
            if (fields_copy[idx].name == NULL) {
                continue;
            }
            fields_copy[idx].name = cg_ir_intern(module, fields_copy[idx].name);
            if (fields_copy[idx].name == NULL) {
                free(fields_copy);
                return NULL;
            }
        }
    }

    cg_ir_type_t *type = cg_ir_type_new(module, kind);
    if (type == NULL) {
        free(fields_copy);
        return NULL;
    }
    type->fields = fields_copy;
    type->field_count = field_count;
    return type;
}

const cg_ir_type_t *cg_ir_type_function(cg_ir_module_t *module, const cg_ir_type_t *return_type,
                                        const cg_ir_type_t *const *param_types,
                                        size_t param_count) {
    if (return_type == NULL) {
        return NULL;
    }
    if (param_count > 0 && param_types == NULL) {
        return NULL;
    }

    const cg_ir_type_t *const *params_copy = NULL;
    if (param_count > 0) {
        params_copy = (const cg_ir_type_t *const *)malloc(param_count * sizeof(*params_copy));
        if (params_copy == NULL) {
            return NULL;
        }
        memcpy((void *)params_copy, (const void *)param_types, param_count * sizeof(*params_copy));
    }

    cg_ir_type_t *type = cg_ir_type_new(module, CG_IR_TYPE_FUNCTION);
    if (type == NULL) {
        free((void *)params_copy);
        return NULL;
    }
    type->child = return_type;
    type->params = params_copy;
    type->param_count = param_count;
    return type;
}

cg_ir_variable_t *cg_ir_variable_new(cg_ir_module_t *module, const char *name,
                                     const cg_ir_type_t *type, cg_ir_span_t span) {
    if (module == NULL || name == NULL || type == NULL) {
        return NULL;
    }
    const char *interned_name = cg_ir_intern(module, name);
    if (interned_name == NULL) {
        return NULL;
    }
    cg_ir_variable_t *var = (cg_ir_variable_t *)calloc(1, sizeof(*var));
    if (var == NULL) {
        return NULL;
    }
    var->name = interned_name;
    var->type = type;
    var->span = cg_ir_span_copy(module, span);
    if (!cg_ir_pool_push(&module->variables, var)) {
        free(var);
        return NULL;
    }
    return var;
}

bool cg_ir_variable_set_initializer(cg_ir_variable_t *var, cg_ir_expr_t *initializer) {
    if (var == NULL) {
        return false;
    }
    var->initializer = initializer;
    return true;
}

void cg_ir_function_item_free(void *item) {
    cg_ir_function_t *function = (cg_ir_function_t *)item;
    free((void *)function->params);
    free((void *)function->locals);
    function->params = NULL;
    function->locals = NULL;
}

cg_ir_function_t *cg_ir_function_new(cg_ir_module_t *module, const char *name,
                                     const cg_ir_type_t *type, cg_ir_span_t span) {
    if (module == NULL || name == NULL || type == NULL) {
        return NULL;
    }
    if (type->kind != CG_IR_TYPE_FUNCTION) {
        return NULL;
    }
    const char *interned_name = cg_ir_intern(module, name);
    if (interned_name == NULL) {
        return NULL;
    }
    cg_ir_function_t *function = (cg_ir_function_t *)calloc(1, sizeof(*function));
    if (function == NULL) {
        return NULL;
    }
    function->name = interned_name;
    function->type = type;
    function->span = cg_ir_span_copy(module, span);
    if (!cg_ir_pool_push(&module->functions, function)) {
        free(function);
        return NULL;
    }
    return function;
}

bool cg_ir_function_add_param(cg_ir_function_t *function, cg_ir_variable_t *param) {
    if (function == NULL || param == NULL) {
        return false;
    }
    if (function->param_count == SIZE_MAX) {
        return false;
    }
    cg_ir_variable_t **resized = (cg_ir_variable_t **)realloc(
        (void *)function->params, (function->param_count + 1) * sizeof(*resized));
    if (resized == NULL) {
        return false;
    }
    function->params = resized;
    function->params[function->param_count] = param;
    function->param_count++;
    return true;
}

bool cg_ir_function_add_local(cg_ir_function_t *function, cg_ir_variable_t *local) {
    if (function == NULL || local == NULL) {
        return false;
    }
    if (function->local_count == SIZE_MAX) {
        return false;
    }
    cg_ir_variable_t **resized = (cg_ir_variable_t **)realloc(
        (void *)function->locals, (function->local_count + 1) * sizeof(*resized));
    if (resized == NULL) {
        return false;
    }
    function->locals = resized;
    function->locals[function->local_count] = local;
    function->local_count++;
    return true;
}

bool cg_ir_function_set_body(cg_ir_function_t *function, cg_ir_stmt_t *body) {
    if (function == NULL) {
        return false;
    }
    function->body = body;
    function->is_definition = body != NULL;
    return true;
}

cg_ir_module_t *cg_ir_module_new(void) {
    cg_ir_module_t *module = (cg_ir_module_t *)calloc(1, sizeof(*module));
    if (module == NULL) {
        return NULL;
    }
    if (!cg_ir_pool_init(&module->types, cg_ir_type_item_free) ||
        !cg_ir_pool_init(&module->exprs, cg_ir_expr_item_free) ||
        !cg_ir_pool_init(&module->stmts, cg_ir_stmt_item_free) ||
        !cg_ir_pool_init(&module->variables, NULL) ||
        !cg_ir_pool_init(&module->functions, cg_ir_function_item_free) ||
        !cg_ir_pool_init(&module->strings, NULL)) {
        free(module);
        return NULL;
    }
    return module;
}

void cg_ir_module_free(cg_ir_module_t *module) {
    if (module == NULL) {
        return;
    }
    cg_ir_pool_free(&module->types);
    cg_ir_pool_free(&module->exprs);
    cg_ir_pool_free(&module->stmts);
    cg_ir_pool_free(&module->variables);
    free((void *)module->globals);
    cg_ir_pool_free(&module->functions);
    cg_ir_pool_free(&module->strings);
    free(module);
}

size_t cg_ir_module_function_count(const cg_ir_module_t *module) {
    if (module == NULL) {
        return 0;
    }
    return module->functions.count;
}

cg_ir_function_t *cg_ir_module_function_at(const cg_ir_module_t *module, size_t index) {
    if (module == NULL || index >= module->functions.count) {
        return NULL;
    }
    return (cg_ir_function_t *)module->functions.items[index];
}

bool cg_ir_module_add_global(cg_ir_module_t *module, cg_ir_variable_t *variable) {
    if (module == NULL || variable == NULL) {
        return false;
    }
    if (module->global_count == module->global_capacity) {
        size_t new_capacity = module->global_capacity == 0 ? 8 : module->global_capacity * 2;
        if (new_capacity < module->global_capacity ||
            new_capacity > SIZE_MAX / sizeof(*module->globals)) {
            return false;
        }
        cg_ir_variable_t **grown =
            (cg_ir_variable_t **)realloc((void *)module->globals, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        module->globals = grown;
        module->global_capacity = new_capacity;
    }
    module->globals[module->global_count++] = variable;
    return true;
}

size_t cg_ir_module_global_count(const cg_ir_module_t *module) {
    if (module == NULL) {
        return 0;
    }
    return module->global_count;
}

const cg_ir_variable_t *cg_ir_module_global_at(const cg_ir_module_t *module, size_t index) {
    if (module == NULL || index >= module->global_count) {
        return NULL;
    }
    return module->globals[index];
}