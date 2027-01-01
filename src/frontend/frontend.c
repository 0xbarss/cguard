#include "cguard/frontend.h"
#include "cguard/project.h"

#include <clang-c/CXDiagnostic.h>
#include <clang-c/CXErrorCode.h>
#include <clang-c/CXFile.h>
#include <clang-c/CXSourceLocation.h>
#include <clang-c/CXString.h>
#include <clang-c/Index.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "frontend_internal.h"

typedef struct cg_visit_ctx {
    cg_frontend_unit_t *unit;
    CXFile main_file;
    size_t symbol_cap;
    bool oom;
} cg_visit_ctx_t;

typedef struct cg_inclusion_ctx {
    char **paths;
    size_t count;
    size_t capacity;
    bool oom;
} cg_inclusion_ctx_t;

static void cg_inclusion_visitor(CXFile file, CXSourceLocation *stack, unsigned stack_len,
                                 CXClientData data) {
    (void)stack;
    (void)stack_len;
    cg_inclusion_ctx_t *ctx = (cg_inclusion_ctx_t *)data;
    if (ctx->oom) {
        return;
    }
    CXString name = clang_getFileName(file);
    const char *name_text = clang_getCString(name);
    if (name_text == NULL) {
        ctx->oom = true;
        clang_disposeString(name);
        return;
    }
    char *copy = cg_frontend_dup_cstr(name_text);
    clang_disposeString(name);
    if (copy == NULL) {
        ctx->oom = true;
        return;
    }
    if (ctx->count == ctx->capacity) {
        size_t next_capacity = ctx->capacity == 0 ? 16U : ctx->capacity * 2U;
        char **resized = (char **)realloc((void *)ctx->paths, next_capacity * sizeof(char *));
        if (resized == NULL) {
            free(copy);
            ctx->oom = true;
            return;
        }
        ctx->paths = resized;
        ctx->capacity = next_capacity;
    }
    ctx->paths[ctx->count] = copy;
    ctx->count++;
}

static int cg_inclusion_compare(const void *lhs, const void *rhs) {
    const char *const *left = (const char *const *)lhs;
    const char *const *right = (const char *const *)rhs;
    return strcmp(*left, *right);
}

/* Records the translation unit's full inclusion closure (source file,
 * headers pulled in directly or transitively, system headers) sorted and
 * deduplicated by path, so fingerprint consumers hash a deterministic set. */
static bool cg_collect_inclusions(CXTranslationUnit cx_unit, cg_frontend_unit_t *out_unit) {
    cg_inclusion_ctx_t ctx = {NULL, 0, 0, false};
    clang_getInclusions(cx_unit, cg_inclusion_visitor, &ctx);
    if (ctx.oom) {
        for (size_t idx = 0; idx < ctx.count; ++idx) {
            free(ctx.paths[idx]);
        }
        free((void *)ctx.paths);
        return false;
    }
    if (ctx.count > 1) {
        qsort((void *)ctx.paths, ctx.count, sizeof(char *), cg_inclusion_compare);
        size_t write = 1;
        for (size_t read = 1; read < ctx.count; ++read) {
            if (strcmp(ctx.paths[read], ctx.paths[write - 1]) != 0) {
                ctx.paths[write] = ctx.paths[read];
                write++;
            } else {
                free(ctx.paths[read]);
            }
        }
        ctx.count = write;
    }
    out_unit->includes = ctx.paths;
    out_unit->include_count = ctx.count;
    return true;
}

void cg_frontend_unit_init(cg_frontend_unit_t *unit) {
    if (unit == NULL) {
        return;
    }
    unit->file = NULL;
    unit->symbols = NULL;
    unit->symbol_count = 0;
    unit->functions = NULL;
    unit->function_count = 0;
    unit->globals = NULL;
    unit->global_count = 0;
    unit->diagnostics = NULL;
    unit->diagnostic_count = 0;
    unit->has_errors = false;
    unit->includes = NULL;
    unit->include_count = 0;
}

void cg_frontend_unit_free(cg_frontend_unit_t *unit) {
    if (unit == NULL) {
        return;
    }
    free(unit->file);
    for (size_t idx = 0; idx < unit->symbol_count; ++idx) {
        free(unit->symbols[idx].name);
        free(unit->symbols[idx].type_name);
        cg_frontend_source_loc_free(&unit->symbols[idx].location);
    }
    free(unit->symbols);
    cg_frontend_function_array_free(unit->functions, unit->function_count);
    unit->functions = NULL;
    unit->function_count = 0;
    for (size_t idx = 0; idx < unit->global_count; ++idx) {
        cg_frontend_ast_variable_free(unit->globals[idx]);
    }
    free((void *)unit->globals);
    unit->globals = NULL;
    unit->global_count = 0;
    for (size_t idx = 0; idx < unit->diagnostic_count; ++idx) {
        free(unit->diagnostics[idx].message);
        cg_frontend_source_loc_free(&unit->diagnostics[idx].location);
    }
    free(unit->diagnostics);
    for (size_t idx = 0; idx < unit->include_count; ++idx) {
        free(unit->includes[idx]);
    }
    free((void *)unit->includes);
    cg_frontend_unit_init(unit);
}

static bool cg_is_source_arg(const cg_translation_unit_t *trans_unit, const char *arg) {
    if (trans_unit->file == NULL || arg == NULL || arg[0] == '-') {
        return false;
    }
    if (strcmp(arg, trans_unit->file) == 0) {
        return true;
    }
    const char *base = strrchr(trans_unit->file, '/');
    if (base != NULL && strcmp(arg, base + 1) == 0) {
        return true;
    }
    if (trans_unit->directory != NULL) {
        size_t dir_len = strlen(trans_unit->directory);
        size_t arg_len = strlen(arg);
        size_t file_len = strlen(trans_unit->file);
        if (dir_len + 1U + arg_len == file_len &&
            strncmp(trans_unit->file, trans_unit->directory, dir_len) == 0 &&
            trans_unit->file[dir_len] == '/' && strcmp(trans_unit->file + dir_len + 1U, arg) == 0) {
            return true;
        }
    }
    return false;
}

static bool cg_has_resource_dir_arg(const cg_translation_unit_t *trans_unit) {
    if (trans_unit->arguments == NULL) {
        return false;
    }
    for (size_t idx = 0; idx < trans_unit->argument_count; ++idx) {
        const char *arg = trans_unit->arguments[idx];
        if (arg != NULL &&
            (strcmp(arg, "-resource-dir") == 0 || strncmp(arg, "-resource-dir=", 14) == 0)) {
            return true;
        }
    }
    return false;
}

static bool cg_build_clang_args(const cg_translation_unit_t *trans_unit, const char ***out_args,
                                int *out_count) {
    *out_args = NULL;
    *out_count = 0;

    bool has_dir = (trans_unit->directory != NULL && trans_unit->directory[0] != '\0');
    bool add_resource_dir =
        (CGUARD_CLANG_RESOURCE_DIR[0] != '\0' && !cg_has_resource_dir_arg(trans_unit));
    size_t extra = (has_dir ? 2U : 0U) + (add_resource_dir ? 2U : 0U);
    if ((trans_unit->arguments == NULL || trans_unit->argument_count == 0) && extra == 0U) {
        return true;
    }

    size_t capacity = trans_unit->argument_count + extra;
    const char **filtered = (const char **)calloc(capacity, sizeof(const char *));
    if (filtered == NULL) {
        return false;
    }

    int count = 0;
    if (has_dir) {
        filtered[count++] = "-working-directory";
        filtered[count++] = trans_unit->directory;
    }
    if (add_resource_dir) {
        filtered[count++] = "-resource-dir";
        filtered[count++] = CGUARD_CLANG_RESOURCE_DIR;
    }

    size_t start_idx = 0;
    if (trans_unit->argument_count > 0 && trans_unit->arguments != NULL &&
        trans_unit->arguments[0] != NULL && trans_unit->arguments[0][0] != '-') {
        start_idx = 1;
    }

    for (size_t idx = start_idx; idx < trans_unit->argument_count; ++idx) {
        const char *arg = trans_unit->arguments[idx];
        if (arg == NULL || strcmp(arg, "-c") == 0 || cg_is_source_arg(trans_unit, arg)) {
            continue;
        }
        if (strcmp(arg, "-o") == 0) {
            ++idx;
            continue;
        }
        filtered[count++] = arg;
    }

    *out_args = filtered;
    *out_count = count;
    return true;
}

static cg_diag_severity_t cg_map_severity(enum CXDiagnosticSeverity severity) {
    switch (severity) {
    case CXDiagnostic_Warning:
        return CG_DIAG_WARNING;
    case CXDiagnostic_Error:
        return CG_DIAG_ERROR;
    case CXDiagnostic_Fatal:
        return CG_DIAG_FATAL;
    case CXDiagnostic_Ignored:
    case CXDiagnostic_Note:
    default:
        return CG_DIAG_NOTE;
    }
}

static bool cg_collect_diagnostics(CXTranslationUnit cx_unit, cg_frontend_unit_t *out_unit) {
    unsigned int num_diags = clang_getNumDiagnostics(cx_unit);
    if (num_diags == 0) {
        return true;
    }

    cg_diagnostic_t *items = calloc(num_diags, sizeof(cg_diagnostic_t));
    if (items == NULL) {
        return false;
    }

    for (unsigned int idx = 0; idx < num_diags; ++idx) {
        CXDiagnostic diag = clang_getDiagnostic(cx_unit, idx);
        enum CXDiagnosticSeverity raw_sev = clang_getDiagnosticSeverity(diag);
        cg_diag_severity_t sev = cg_map_severity(raw_sev);
        if (sev == CG_DIAG_ERROR || sev == CG_DIAG_FATAL) {
            out_unit->has_errors = true;
        }

        items[idx].severity = sev;
        items[idx].message = cg_frontend_take_cxstring(clang_getDiagnosticSpelling(diag));
        bool loc_ok =
            cg_frontend_extract_location(clang_getDiagnosticLocation(diag), &items[idx].location);
        clang_disposeDiagnostic(diag);

        if (items[idx].message == NULL || !loc_ok) {
            out_unit->diagnostics = items;
            out_unit->diagnostic_count = (size_t)idx + 1U;
            return false;
        }
    }

    out_unit->diagnostics = items;
    out_unit->diagnostic_count = num_diags;
    return true;
}

static bool cg_map_cursor_kind(enum CXCursorKind cursor_kind, cg_symbol_kind_t *out_kind) {
    switch (cursor_kind) {
    case CXCursor_FunctionDecl:
        *out_kind = CG_SYMBOL_FUNCTION;
        return true;
    case CXCursor_ParmDecl:
        *out_kind = CG_SYMBOL_PARAMETER;
        return true;
    case CXCursor_VarDecl:
        *out_kind = CG_SYMBOL_VARIABLE;
        return true;
    default:
        return false;
    }
}

static bool cg_append_symbol(cg_visit_ctx_t *ctx, CXCursor cursor, cg_symbol_kind_t sym_kind) {
    if (ctx->unit->symbol_count == ctx->symbol_cap) {
        size_t new_cap = ctx->symbol_cap == 0 ? 16U : ctx->symbol_cap * 2U;
        cg_ast_symbol_t *grown = realloc(ctx->unit->symbols, new_cap * sizeof(cg_ast_symbol_t));
        if (grown == NULL) {
            return false;
        }
        ctx->unit->symbols = grown;
        ctx->symbol_cap = new_cap;
    }

    cg_ast_symbol_t sym;
    memset(&sym, 0, sizeof(sym));
    sym.kind = sym_kind;
    sym.name = cg_frontend_take_cxstring(clang_getCursorSpelling(cursor));
    CXType cx_type = clang_getCursorType(cursor);
    sym.is_pointer = (cx_type.kind == CXType_Pointer);
    sym.type_name = cg_frontend_take_cxstring(clang_getTypeSpelling(cx_type));
    bool loc_ok = cg_frontend_extract_location(clang_getCursorLocation(cursor), &sym.location);

    if (sym.name == NULL || sym.type_name == NULL || !loc_ok) {
        free(sym.name);
        free(sym.type_name);
        cg_frontend_source_loc_free(&sym.location);
        return false;
    }

    ctx->unit->symbols[ctx->unit->symbol_count++] = sym;
    return true;
}

static enum CXChildVisitResult cg_ast_visitor(CXCursor cursor, CXCursor parent,
                                              CXClientData client_data) {
    (void)parent;
    cg_visit_ctx_t *ctx = (cg_visit_ctx_t *)client_data;
    if (ctx->oom) {
        return CXChildVisit_Break;
    }

    CXSourceLocation cx_loc = clang_getCursorLocation(cursor);
    bool in_main = false;
    if (ctx->main_file != NULL) {
        CXFile exp_file = NULL;
        clang_getExpansionLocation(cx_loc, &exp_file, NULL, NULL, NULL);
        in_main = (exp_file != NULL && clang_File_isEqual(exp_file, ctx->main_file));
    } else {
        in_main = clang_Location_isFromMainFile(cx_loc);
    }
    if (!in_main) {
        return CXChildVisit_Continue;
    }

    cg_symbol_kind_t sym_kind = CG_SYMBOL_VARIABLE;
    if (cg_map_cursor_kind(clang_getCursorKind(cursor), &sym_kind) &&
        !cg_append_symbol(ctx, cursor, sym_kind)) {
        ctx->oom = true;
        return CXChildVisit_Break;
    }

    return CXChildVisit_Recurse;
}

bool cg_frontend_parse_unit(const cg_translation_unit_t *trans_unit, cg_frontend_unit_t *out_unit,
                            char *err_buf, size_t err_buf_size) {
    if (trans_unit == NULL || trans_unit->file == NULL || out_unit == NULL) {
        cg_frontend_set_error(err_buf, err_buf_size, "invalid frontend parse arguments");
        return false;
    }

    cg_frontend_unit_init(out_unit);
    out_unit->file = cg_frontend_dup_cstr(trans_unit->file);
    if (out_unit->file == NULL) {
        cg_frontend_set_error(err_buf, err_buf_size, "out of memory");
        return false;
    }

    const char **clang_args = NULL;
    int clang_arg_count = 0;
    if (!cg_build_clang_args(trans_unit, &clang_args, &clang_arg_count)) {
        cg_frontend_unit_free(out_unit);
        cg_frontend_set_error(err_buf, err_buf_size, "out of memory");
        return false;
    }

    CXIndex index = clang_createIndex(0, 0);
    if (index == NULL) {
        free((void *)clang_args);
        cg_frontend_unit_free(out_unit);
        cg_frontend_set_error(err_buf, err_buf_size, "failed to create libclang index");
        return false;
    }

    CXTranslationUnit cx_unit = NULL;
    enum CXErrorCode parse_res =
        clang_parseTranslationUnit2(index, trans_unit->file, clang_args, clang_arg_count, NULL, 0,
                                    CXTranslationUnit_None, &cx_unit);
    free((void *)clang_args);

    if (parse_res != CXError_Success || cx_unit == NULL) {
        if (cx_unit != NULL) {
            clang_disposeTranslationUnit(cx_unit);
        }
        clang_disposeIndex(index);
        cg_frontend_unit_free(out_unit);
        cg_frontend_set_error(err_buf, err_buf_size, "libclang failed to parse translation unit");
        return false;
    }

    if (!cg_collect_diagnostics(cx_unit, out_unit)) {
        clang_disposeTranslationUnit(cx_unit);
        clang_disposeIndex(index);
        cg_frontend_unit_free(out_unit);
        cg_frontend_set_error(err_buf, err_buf_size, "out of memory collecting diagnostics");
        return false;
    }

    if (!cg_collect_inclusions(cx_unit, out_unit)) {
        clang_disposeTranslationUnit(cx_unit);
        clang_disposeIndex(index);
        cg_frontend_unit_free(out_unit);
        cg_frontend_set_error(err_buf, err_buf_size, "out of memory collecting includes");
        return false;
    }

    cg_visit_ctx_t visit_ctx = {
        .unit = out_unit,
        .main_file = clang_getFile(cx_unit, trans_unit->file),
        .symbol_cap = 0,
        .oom = false,
    };
    CXCursor root_cursor = clang_getTranslationUnitCursor(cx_unit);
    (void)clang_visitChildren(root_cursor, cg_ast_visitor, &visit_ctx);

    bool extract_ok =
        !visit_ctx.oom && cg_frontend_extract_functions(cx_unit, visit_ctx.main_file, out_unit);

    clang_disposeTranslationUnit(cx_unit);
    clang_disposeIndex(index);

    if (!extract_ok) {
        cg_frontend_unit_free(out_unit);
        cg_frontend_set_error(err_buf, err_buf_size, "out of memory traversing AST");
        return false;
    }

    return true;
}
