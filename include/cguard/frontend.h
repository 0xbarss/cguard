#ifndef CGUARD_FRONTEND_H
#define CGUARD_FRONTEND_H

#include "cguard/frontend_ast.h"
#include "cguard/ir.h"
#include "cguard/project.h"

#include <stdbool.h>
#include <stddef.h>

typedef enum cg_symbol_kind {
    CG_SYMBOL_FUNCTION = 0,
    CG_SYMBOL_PARAMETER = 1,
    CG_SYMBOL_VARIABLE = 2,
} cg_symbol_kind_t;

typedef struct cg_ast_symbol {
    cg_symbol_kind_t kind;
    char *name;
    char *type_name;
    bool is_pointer;
    cg_source_loc_t location;
} cg_ast_symbol_t;

typedef enum cg_diag_severity {
    CG_DIAG_NOTE = 0,
    CG_DIAG_WARNING = 1,
    CG_DIAG_ERROR = 2,
    CG_DIAG_FATAL = 3,
} cg_diag_severity_t;

typedef struct cg_diagnostic {
    cg_diag_severity_t severity;
    char *message;
    cg_source_loc_t location;
} cg_diagnostic_t;

typedef struct cg_frontend_unit {
    char *file;
    cg_ast_symbol_t *symbols;
    size_t symbol_count;
    cg_ast_function_t **functions;
    size_t function_count;
    /* File-scope (global) variables, in source order. */
    cg_ast_variable_t **globals;
    size_t global_count;
    cg_diagnostic_t *diagnostics;
    size_t diagnostic_count;
    bool has_errors;
    /*
     * Every file in the translation unit's inclusion closure (the source
     * file itself, headers pulled in directly or transitively, and system
     * headers), as reported by libclang. Sorted by path, deduplicated,
     * owned by the unit. Consumers that fingerprint the unit's parse
     * inputs (incremental re-analysis) hash these files' contents: a
     * changed header must invalidate the translation units that include
     * it even when the source file itself is untouched.
     */
    char **includes;
    size_t include_count;
} cg_frontend_unit_t;

void cg_frontend_unit_init(cg_frontend_unit_t *unit);
void cg_frontend_unit_free(cg_frontend_unit_t *unit);

bool cg_frontend_parse_unit(const cg_translation_unit_t *trans_unit, cg_frontend_unit_t *out_unit,
                            char *err_buf, size_t err_buf_size);

/*
 * Lowers the functions captured in `unit` into `module`. The module takes
 * ownership of every IR node it receives; the frontend unit remains valid
 * independently. Returns false on invalid arguments or allocation failure.
 * On failure the module may hold partially lowered IR and must still be
 * released with cg_ir_module_free(). Unsupported constructs are never fatal:
 * they are represented as explicit unknown IR nodes.
 */
bool cg_frontend_lower_unit(const cg_frontend_unit_t *unit, cg_ir_module_t *module, char *err_buf,
                            size_t err_buf_size);

#endif
