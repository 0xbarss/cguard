#include "cguard/frontend_ast.h"

#include <clang-c/CXFile.h>
#include <clang-c/CXSourceLocation.h>
#include <clang-c/CXString.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "frontend_internal.h"

void cg_frontend_set_error(char *err_buf, size_t err_buf_size, const char *msg) {
    if (err_buf == NULL || err_buf_size == 0) {
        return;
    }
    (void)snprintf(err_buf, err_buf_size, "%s", msg != NULL ? msg : "unknown error");
}

char *cg_frontend_dup_cstr(const char *src) {
    if (src == NULL) {
        return NULL;
    }
    size_t len = strlen(src);
    char *copy = malloc(len + 1);
    if (copy == NULL) {
        return NULL;
    }
    memcpy(copy, src, len + 1);
    return copy;
}

char *cg_frontend_take_cxstring(CXString cx_str) {
    const char *raw = clang_getCString(cx_str);
    char *copy = cg_frontend_dup_cstr(raw != NULL ? raw : "");
    clang_disposeString(cx_str);
    return copy;
}

bool cg_frontend_extract_location(CXSourceLocation cx_loc, cg_source_loc_t *out_loc) {
    CXFile cx_file = NULL;
    unsigned int line = 0;
    unsigned int column = 0;
    unsigned int offset = 0;
    clang_getExpansionLocation(cx_loc, &cx_file, &line, &column, &offset);

    out_loc->line = line;
    out_loc->column = column;
    if (cx_file != NULL) {
        out_loc->file = cg_frontend_take_cxstring(clang_getFileName(cx_file));
        if (out_loc->file == NULL) {
            return false;
        }
    } else {
        out_loc->file = NULL;
    }
    return true;
}

void cg_frontend_source_loc_free(cg_source_loc_t *loc) {
    free(loc->file);
    loc->file = NULL;
    loc->line = 0;
    loc->column = 0;
}
