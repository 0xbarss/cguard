#ifndef CGUARD_FRONTEND_H
#define CGUARD_FRONTEND_H

#include "cguard/project.h"

#include <stdbool.h>
#include <stddef.h>

typedef struct cg_source_loc {
    char *file;
    unsigned int line;
    unsigned int column;
} cg_source_loc_t;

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
    cg_diagnostic_t *diagnostics;
    size_t diagnostic_count;
    bool has_errors;
} cg_frontend_unit_t;

void cg_frontend_unit_init(cg_frontend_unit_t *unit);
void cg_frontend_unit_free(cg_frontend_unit_t *unit);

bool cg_frontend_parse_unit(const cg_translation_unit_t *trans_unit, cg_frontend_unit_t *out_unit,
                            char *err_buf, size_t err_buf_size);

#endif
