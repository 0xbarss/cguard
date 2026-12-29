#ifndef CGUARD_FRONTEND_INTERNAL_H
#define CGUARD_FRONTEND_INTERNAL_H

#include "cguard/frontend.h"
#include "cguard/frontend_ast.h"

#include <clang-c/CXFile.h>
#include <clang-c/CXSourceLocation.h>
#include <clang-c/CXString.h>
#include <clang-c/Index.h>

#include <stddef.h>

/*
 * Module-internal helpers shared between the frontend adapter files.
 * This header is private to src/frontend/ and never installed.
 */

/* frontend_common.c — error reporting and libclang string/location helpers. */
void cg_frontend_set_error(char *err_buf, size_t err_buf_size, const char *msg);
char *cg_frontend_dup_cstr(const char *src);
char *cg_frontend_take_cxstring(CXString cx_str);
bool cg_frontend_extract_location(CXSourceLocation cx_loc, cg_source_loc_t *out_loc);
void cg_frontend_source_loc_free(cg_source_loc_t *loc);

/* ast.c — deep cleanup of frontend AST nodes. */
void cg_frontend_ast_type_free(cg_ast_type_t *type);
void cg_frontend_ast_expr_free(cg_ast_expr_t *expr);
void cg_frontend_ast_stmt_free(cg_ast_stmt_t *stmt);
void cg_frontend_ast_variable_free(cg_ast_variable_t *variable);
void cg_frontend_ast_function_free(cg_ast_function_t *function);
void cg_frontend_function_array_free(cg_ast_function_t **functions, size_t function_count);

/* ast_extract.c — libclang cursor tree to frontend AST. */
bool cg_frontend_extract_functions(CXTranslationUnit cx_unit, CXFile main_file,
                                   cg_frontend_unit_t *unit);

#endif /* CGUARD_FRONTEND_INTERNAL_H */
