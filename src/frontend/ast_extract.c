#include "cguard/frontend.h"
#include "cguard/frontend_ast.h"

#include <clang-c/CXFile.h>
#include <clang-c/CXSourceLocation.h>
#include <clang-c/CXString.h>
#include <clang-c/Index.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "frontend_internal.h"

/*
 * Extraction of a frontend-owned AST from the libclang cursor tree.
 *
 * Conventions used throughout this file:
 * - Every builder returns NULL only on allocation failure (ctx->oom is set).
 *   Unsupported or unrepresentable constructs never fail; they produce
 *   explicit UNKNOWN AST nodes that carry the original source span.
 * - Spans use expansion locations so macro-expanded nodes map back to the
 *   file where the macro was invoked.
 * - Implicit casts (libclang reports them as CXCursor_UnexposedExpr) are
 *   transparent when they preserve the value (identity, array/function
 *   pointer decay) and become explicit CAST nodes otherwise.
 */

#define CG_EXTRACT_CHILD_INITIAL_CAPACITY ((size_t)8)
#define CG_EXTRACT_MAX_ACTIVE_RECORDS ((size_t)32)

typedef struct cg_extract_ctx {
    cg_frontend_unit_t *unit;
    CXTranslationUnit cx_unit;
    CXFile main_file;
    size_t function_cap;
    size_t global_cap;
    bool oom;
    /*
     * Guard against cyclic record types (e.g. `struct node { struct node *next; }`):
     * the AST is a tree, so a record already being extracted resolves to unknown.
     */
    CXFile active_record_files[CG_EXTRACT_MAX_ACTIVE_RECORDS];
    unsigned int active_record_lines[CG_EXTRACT_MAX_ACTIVE_RECORDS];
    unsigned int active_record_columns[CG_EXTRACT_MAX_ACTIVE_RECORDS];
    size_t active_record_count;
} cg_extract_ctx_t;

typedef struct cg_child_list {
    CXCursor *items;
    size_t count;
    size_t capacity;
} cg_child_list_t;

static void cg_child_list_free(cg_child_list_t *list) {
    free((void *)list->items);
    list->items = NULL;
    list->count = 0;
    list->capacity = 0;
}

static enum CXChildVisitResult cg_collect_child(CXCursor cursor, CXCursor parent,
                                                CXClientData client_data) {
    (void)parent;
    cg_child_list_t *list = (cg_child_list_t *)client_data;
    if (list->count == list->capacity) {
        size_t new_capacity =
            list->capacity == 0 ? CG_EXTRACT_CHILD_INITIAL_CAPACITY : list->capacity * 2;
        CXCursor *grown = (CXCursor *)realloc((void *)list->items, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            list->count = SIZE_MAX;
            return CXChildVisit_Break;
        }
        list->items = grown;
        list->capacity = new_capacity;
    }
    list->items[list->count] = cursor;
    list->count++;
    return CXChildVisit_Continue;
}

static bool cg_collect_children(CXCursor parent, cg_child_list_t *out_list) {
    out_list->items = NULL;
    out_list->count = 0;
    out_list->capacity = 0;
    (void)clang_visitChildren(parent, cg_collect_child, out_list);
    if (out_list->count == SIZE_MAX) {
        cg_child_list_free(out_list);
        return false;
    }
    return true;
}

static bool cg_extract_span(CXCursor cursor, cg_ast_span_t *out_span) {
    cg_source_loc_t empty_loc = {NULL, 0, 0};
    out_span->begin = empty_loc;
    out_span->end = empty_loc;
    CXSourceRange range = clang_getCursorExtent(cursor);
    if (!cg_frontend_extract_location(clang_getRangeStart(range), &out_span->begin)) {
        cg_frontend_source_loc_free(&out_span->begin);
        return false;
    }
    if (!cg_frontend_extract_location(clang_getRangeEnd(range), &out_span->end)) {
        cg_frontend_source_loc_free(&out_span->end);
        return false;
    }
    return true;
}

static bool cg_extract_bool_span(CXCursor cursor, cg_extract_ctx_t *ctx, cg_ast_span_t *out_span) {
    if (!cg_extract_span(cursor, out_span)) {
        ctx->oom = true;
        return false;
    }
    return true;
}

static bool cg_eval_int(CXCursor cursor, int64_t *out_value) {
    CXEvalResult eval = clang_Cursor_Evaluate(cursor);
    bool eval_ok = (clang_EvalResult_getKind(eval) == CXEval_Int);
    if (eval_ok) {
        *out_value = (int64_t)clang_EvalResult_getAsLongLong(eval);
    }
    clang_EvalResult_dispose(eval);
    return eval_ok;
}

static bool cg_eval_double(CXCursor cursor, double *out_value) {
    CXEvalResult eval = clang_Cursor_Evaluate(cursor);
    bool eval_ok = (clang_EvalResult_getKind(eval) == CXEval_Float);
    if (eval_ok) {
        *out_value = clang_EvalResult_getAsDouble(eval);
    }
    clang_EvalResult_dispose(eval);
    return eval_ok;
}

static bool cg_cursor_in_main_file(CXCursor cursor, CXFile main_file) {
    CXSourceLocation loc = clang_getCursorLocation(cursor);
    if (main_file != NULL) {
        CXFile exp_file = NULL;
        clang_getExpansionLocation(loc, &exp_file, NULL, NULL, NULL);
        return exp_file != NULL && clang_File_isEqual(exp_file, main_file);
    }
    return clang_Location_isFromMainFile(loc) != 0;
}

/* --- Type extraction --- */

static cg_ast_type_t *cg_ast_type_new(cg_ast_type_kind_t kind) {
    cg_ast_type_t *type = (cg_ast_type_t *)calloc(1, sizeof(*type));
    if (type == NULL) {
        return NULL;
    }
    type->kind = kind;
    type->array_length = CG_AST_ARRAY_LEN_UNKNOWN;
    return type;
}

static cg_ast_type_t *cg_ast_type_unknown(void) {
    return cg_ast_type_new(CG_AST_TYPE_UNKNOWN);
}

static bool cg_type_width_supported(unsigned int width_bits) {
    return width_bits == 8 || width_bits == 16 || width_bits == 32 || width_bits == 64 ||
           width_bits == 128;
}

static cg_ast_type_t *cg_extract_integer_type(long long size_bytes, bool is_signed) {
    if (size_bytes <= 0) {
        return cg_ast_type_unknown();
    }
    unsigned int width_bits = (unsigned int)(size_bytes * 8);
    if (!cg_type_width_supported(width_bits)) {
        return cg_ast_type_unknown();
    }
    cg_ast_type_t *type = cg_ast_type_new(CG_AST_TYPE_INTEGER);
    if (type == NULL) {
        return NULL;
    }
    type->width_bits = width_bits;
    type->is_signed = is_signed;
    return type;
}

static cg_ast_type_t *cg_extract_float_type(long long size_bytes) {
    if (size_bytes <= 0) {
        return cg_ast_type_unknown();
    }
    unsigned int width_bits = (unsigned int)(size_bytes * 8);
    if (!cg_type_width_supported(width_bits)) {
        return cg_ast_type_unknown();
    }
    cg_ast_type_t *type = cg_ast_type_new(CG_AST_TYPE_FLOAT);
    if (type == NULL) {
        return NULL;
    }
    type->width_bits = width_bits;
    return type;
}

static cg_ast_type_t *cg_extract_type(CXType cx_type, cg_extract_ctx_t *ctx);

static bool cg_record_is_active(cg_extract_ctx_t *ctx, CXFile file, unsigned int line,
                                unsigned int column) {
    for (size_t idx = 0; idx < ctx->active_record_count; idx++) {
        if (ctx->active_record_files[idx] == file && ctx->active_record_lines[idx] == line &&
            ctx->active_record_columns[idx] == column) {
            return true;
        }
    }
    return false;
}

static void cg_record_push(cg_extract_ctx_t *ctx, CXFile file, unsigned int line,
                           unsigned int column) {
    if (ctx->active_record_count >= CG_EXTRACT_MAX_ACTIVE_RECORDS) {
        return;
    }
    ctx->active_record_files[ctx->active_record_count] = file;
    ctx->active_record_lines[ctx->active_record_count] = line;
    ctx->active_record_columns[ctx->active_record_count] = column;
    ctx->active_record_count++;
}

static void cg_record_pop(cg_extract_ctx_t *ctx) {
    if (ctx->active_record_count > 0) {
        ctx->active_record_count--;
    }
}

typedef struct cg_field_list {
    cg_ast_field_t *items;
    size_t count;
    size_t capacity;
    bool oom;
} cg_field_list_t;

static bool cg_field_list_push(cg_field_list_t *list, cg_ast_field_t field) {
    if (list->count == list->capacity) {
        size_t new_capacity = list->capacity == 0 ? 4 : list->capacity * 2;
        cg_ast_field_t *grown =
            (cg_ast_field_t *)realloc((void *)list->items, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            list->oom = true;
            return false;
        }
        list->items = grown;
        list->capacity = new_capacity;
    }
    list->items[list->count] = field;
    list->count++;
    return true;
}

static cg_ast_type_t *cg_extract_record_type(CXType cx_type, cg_extract_ctx_t *ctx) {
    CXCursor decl = clang_getTypeDeclaration(cx_type);
    if (decl.kind != CXCursor_StructDecl && decl.kind != CXCursor_UnionDecl) {
        return cg_ast_type_unknown();
    }

    CXSourceLocation loc = clang_getCursorLocation(decl);
    CXFile file = NULL;
    unsigned int line = 0;
    unsigned int column = 0;
    clang_getSpellingLocation(loc, &file, &line, &column, NULL);
    if (cg_record_is_active(ctx, file, line, column)) {
        return cg_ast_type_unknown();
    }
    cg_record_push(ctx, file, line, column);

    cg_ast_type_t *type =
        cg_ast_type_new(decl.kind == CXCursor_StructDecl ? CG_AST_TYPE_STRUCT : CG_AST_TYPE_UNION);
    if (type == NULL) {
        cg_record_pop(ctx);
        return NULL;
    }

    cg_child_list_t children = {0};
    if (!cg_collect_children(decl, &children)) {
        cg_frontend_ast_type_free(type);
        cg_record_pop(ctx);
        return NULL;
    }

    cg_field_list_t fields = {0};
    for (size_t idx = 0; idx < children.count; idx++) {
        if (children.items[idx].kind != CXCursor_FieldDecl) {
            continue;
        }
        cg_ast_field_t field;
        memset(&field, 0, sizeof(field));
        CXString field_name = clang_getCursorSpelling(children.items[idx]);
        const char *raw_name = clang_getCString(field_name);
        bool has_name = (raw_name != NULL && raw_name[0] != '\0');
        field.name = has_name ? cg_frontend_dup_cstr(raw_name) : NULL;
        clang_disposeString(field_name);
        field.type = cg_extract_type(clang_getCursorType(children.items[idx]), ctx);
        long long offset_bits = clang_Cursor_getOffsetOfField(children.items[idx]);
        field.offset_bytes = offset_bits > 0 ? (size_t)(offset_bits / 8) : 0;
        if (field.type == NULL || (has_name && field.name == NULL)) {
            ctx->oom = true;
            free(field.name);
            break;
        }
        if (!cg_field_list_push(&fields, field)) {
            cg_frontend_ast_type_free(field.type);
            free(field.name);
            break;
        }
    }
    cg_child_list_free(&children);
    cg_record_pop(ctx);

    if (ctx->oom) {
        for (size_t idx = 0; idx < fields.count; idx++) {
            free(fields.items[idx].name);
            cg_frontend_ast_type_free(fields.items[idx].type);
        }
        free((void *)fields.items);
        cg_frontend_ast_type_free(type);
        return NULL;
    }

    type->fields = fields.items;
    type->field_count = fields.count;
    return type;
}

static cg_ast_type_t *cg_extract_function_type(CXType cx_type, cg_extract_ctx_t *ctx) {
    cg_ast_type_t *return_type = cg_extract_type(clang_getResultType(cx_type), ctx);
    if (return_type == NULL) {
        return NULL;
    }
    int arg_count = clang_getNumArgTypes(cx_type);
    cg_ast_type_t **params = NULL;
    if (arg_count > 0) {
        params = (cg_ast_type_t **)calloc((size_t)arg_count, sizeof(*params));
        if (params == NULL) {
            cg_frontend_ast_type_free(return_type);
            return NULL;
        }
        for (int idx = 0; idx < arg_count; idx++) {
            params[idx] = cg_extract_type(clang_getArgType(cx_type, (unsigned int)idx), ctx);
            if (params[idx] == NULL) {
                ctx->oom = true;
                break;
            }
        }
    }
    if (ctx->oom) {
        for (int idx = 0; idx < arg_count; idx++) {
            cg_frontend_ast_type_free(params[idx]);
        }
        free((void *)params);
        cg_frontend_ast_type_free(return_type);
        return NULL;
    }

    cg_ast_type_t *type = cg_ast_type_new(CG_AST_TYPE_FUNCTION);
    if (type == NULL) {
        for (int idx = 0; idx < arg_count; idx++) {
            cg_frontend_ast_type_free(params[idx]);
        }
        free((void *)params);
        return NULL;
    }
    type->child = return_type;
    type->params = params;
    type->param_count = arg_count > 0 ? (size_t)arg_count : 0;
    return type;
}

static cg_ast_type_t *cg_extract_type(CXType cx_type, cg_extract_ctx_t *ctx) {
    switch (cx_type.kind) {
    case CXType_Void:
        return cg_ast_type_new(CG_AST_TYPE_VOID);
    case CXType_Bool:
        return cg_ast_type_new(CG_AST_TYPE_BOOL);
    case CXType_Char_S:
    case CXType_SChar:
    case CXType_Short:
    case CXType_Int:
    case CXType_Long:
    case CXType_LongLong:
    case CXType_Int128:
        return cg_extract_integer_type(clang_Type_getSizeOf(cx_type), true);
    case CXType_Char_U:
    case CXType_UChar:
    case CXType_UShort:
    case CXType_UInt:
    case CXType_ULong:
    case CXType_ULongLong:
    case CXType_UInt128:
        return cg_extract_integer_type(clang_Type_getSizeOf(cx_type), false);
    case CXType_Float:
    case CXType_Double:
    case CXType_LongDouble:
        return cg_extract_float_type(clang_Type_getSizeOf(cx_type));
    case CXType_Pointer:
    case CXType_BlockPointer: {
        cg_ast_type_t *pointee = cg_extract_type(clang_getPointeeType(cx_type), ctx);
        if (pointee == NULL) {
            return NULL;
        }
        cg_ast_type_t *type = cg_ast_type_new(CG_AST_TYPE_POINTER);
        if (type == NULL) {
            cg_frontend_ast_type_free(pointee);
            return NULL;
        }
        type->child = pointee;
        return type;
    }
    case CXType_ConstantArray:
    case CXType_IncompleteArray:
    case CXType_DependentSizedArray: {
        cg_ast_type_t *element = cg_extract_type(clang_getElementType(cx_type), ctx);
        if (element == NULL) {
            return NULL;
        }
        cg_ast_type_t *type = cg_ast_type_new(CG_AST_TYPE_ARRAY);
        if (type == NULL) {
            cg_frontend_ast_type_free(element);
            return NULL;
        }
        long long num_elements = clang_getNumElements(cx_type);
        type->child = element;
        type->array_length = num_elements >= 0 ? (size_t)num_elements : CG_AST_ARRAY_LEN_UNKNOWN;
        return type;
    }
    case CXType_Record:
        return cg_extract_record_type(cx_type, ctx);
    case CXType_Enum: {
        CXCursor decl = clang_getTypeDeclaration(cx_type);
        if (decl.kind != CXCursor_EnumDecl) {
            return cg_ast_type_unknown();
        }
        return cg_extract_type(clang_getEnumDeclIntegerType(decl), ctx);
    }
    case CXType_Typedef: {
        CXCursor decl = clang_getTypeDeclaration(cx_type);
        if (decl.kind != CXCursor_TypedefDecl) {
            return cg_ast_type_unknown();
        }
        return cg_extract_type(clang_getTypedefDeclUnderlyingType(decl), ctx);
    }
    case CXType_Elaborated: {
        CXType named = clang_Type_getNamedType(cx_type);
        if (named.kind == CXType_Invalid) {
            return cg_ast_type_unknown();
        }
        return cg_extract_type(named, ctx);
    }
    case CXType_FunctionProto:
    case CXType_FunctionNoProto:
        return cg_extract_function_type(cx_type, ctx);
    case CXType_Invalid:
    case CXType_Unexposed:
    case CXType_Dependent:
    default:
        return cg_ast_type_unknown();
    }
}

/* --- Expression extraction --- */

static cg_ast_expr_t *cg_extract_expr(CXCursor cursor, cg_extract_ctx_t *ctx);

static cg_ast_expr_t *cg_ast_expr_new(cg_ast_expr_kind_t kind, CXCursor cursor,
                                      cg_extract_ctx_t *ctx) {
    cg_ast_expr_t *expr = (cg_ast_expr_t *)calloc(1, sizeof(*expr));
    if (expr == NULL) {
        ctx->oom = true;
        return NULL;
    }
    expr->kind = kind;
    if (!cg_extract_bool_span(cursor, ctx, &expr->span)) {
        free(expr);
        return NULL;
    }
    return expr;
}

static cg_ast_expr_t *cg_expr_unknown(CXCursor cursor, cg_extract_ctx_t *ctx) {
    return cg_ast_expr_new(CG_AST_EXPR_UNKNOWN, cursor, ctx);
}

static bool cg_map_binop(enum CXBinaryOperatorKind clang_op, cg_ast_binop_t *out_op) {
    switch (clang_op) {
    case CXBinaryOperator_Mul:
        *out_op = CG_AST_BINOP_MUL;
        return true;
    case CXBinaryOperator_Div:
        *out_op = CG_AST_BINOP_DIV;
        return true;
    case CXBinaryOperator_Rem:
        *out_op = CG_AST_BINOP_MOD;
        return true;
    case CXBinaryOperator_Add:
        *out_op = CG_AST_BINOP_ADD;
        return true;
    case CXBinaryOperator_Sub:
        *out_op = CG_AST_BINOP_SUB;
        return true;
    case CXBinaryOperator_Shl:
        *out_op = CG_AST_BINOP_SHL;
        return true;
    case CXBinaryOperator_Shr:
        *out_op = CG_AST_BINOP_SHR;
        return true;
    case CXBinaryOperator_And:
        *out_op = CG_AST_BINOP_BIT_AND;
        return true;
    case CXBinaryOperator_Or:
        *out_op = CG_AST_BINOP_BIT_OR;
        return true;
    case CXBinaryOperator_Xor:
        *out_op = CG_AST_BINOP_BIT_XOR;
        return true;
    case CXBinaryOperator_LAnd:
        *out_op = CG_AST_BINOP_LOGICAL_AND;
        return true;
    case CXBinaryOperator_LOr:
        *out_op = CG_AST_BINOP_LOGICAL_OR;
        return true;
    case CXBinaryOperator_LT:
        *out_op = CG_AST_BINOP_LT;
        return true;
    case CXBinaryOperator_GT:
        *out_op = CG_AST_BINOP_GT;
        return true;
    case CXBinaryOperator_LE:
        *out_op = CG_AST_BINOP_LE;
        return true;
    case CXBinaryOperator_GE:
        *out_op = CG_AST_BINOP_GE;
        return true;
    case CXBinaryOperator_EQ:
        *out_op = CG_AST_BINOP_EQ;
        return true;
    case CXBinaryOperator_NE:
        *out_op = CG_AST_BINOP_NE;
        return true;
    default:
        return false;
    }
}

static bool cg_map_unop(enum CXUnaryOperatorKind clang_op, cg_ast_unop_t *out_op) {
    switch (clang_op) {
    case CXUnaryOperator_Plus:
        *out_op = CG_AST_UNOP_PLUS;
        return true;
    case CXUnaryOperator_Minus:
        *out_op = CG_AST_UNOP_MINUS;
        return true;
    case CXUnaryOperator_Not:
        *out_op = CG_AST_UNOP_BIT_NOT;
        return true;
    case CXUnaryOperator_LNot:
        *out_op = CG_AST_UNOP_LOGICAL_NOT;
        return true;
    default:
        return false;
    }
}

/*
 * Implicit casts (CXCursor_UnexposedExpr with one subexpression) preserve the
 * value when they are identity/qualification-only conversions or pointer
 * decays; those are transparent. Anything else becomes an explicit CAST node.
 * Qualification differences may sit on the pointee (char* -> const char*), so
 * pointer pairs are also compared after unqualifying their pointees.
 */
static bool cg_is_transparent_implicit_cast(CXType target_type, CXCursor child_cursor) {
    CXType source_type = clang_getCursorType(child_cursor);
    CXType canon_target = clang_getCanonicalType(target_type);
    CXType canon_source = clang_getCanonicalType(source_type);
    if (clang_equalTypes(clang_getUnqualifiedType(canon_target),
                         clang_getUnqualifiedType(canon_source))) {
        return true;
    }
    if (canon_target.kind == CXType_Pointer && canon_source.kind == CXType_Pointer) {
        CXType pointee_target = clang_getCanonicalType(clang_getPointeeType(canon_target));
        CXType pointee_source = clang_getCanonicalType(clang_getPointeeType(canon_source));
        if (clang_equalTypes(clang_getUnqualifiedType(pointee_target),
                             clang_getUnqualifiedType(pointee_source))) {
            return true;
        }
    }
    if (canon_target.kind != CXType_Pointer) {
        return false;
    }
    bool source_is_array = canon_source.kind == CXType_ConstantArray ||
                           canon_source.kind == CXType_IncompleteArray ||
                           canon_source.kind == CXType_DependentSizedArray;
    bool source_is_function =
        canon_source.kind == CXType_FunctionProto || canon_source.kind == CXType_FunctionNoProto;
    return source_is_array || source_is_function;
}

/* String literal spellings include the surrounding quotes; escape sequences
 * are preserved exactly as written in the source. */
static char *cg_string_literal_value(const char *spelling) {
    size_t len = strlen(spelling);
    if (len >= 2 && spelling[0] == '"' && spelling[len - 1] == '"') {
        char *copy = (char *)malloc(len - 1);
        if (copy == NULL) {
            return NULL;
        }
        memcpy(copy, spelling + 1, len - 2);
        copy[len - 2] = '\0';
        return copy;
    }
    return cg_frontend_dup_cstr(spelling);
}

static cg_ast_expr_t *cg_extract_decl_ref(CXCursor cursor, cg_extract_ctx_t *ctx) {
    CXCursor referenced = clang_getCursorReferenced(cursor);
    if (referenced.kind == CXCursor_VarDecl || referenced.kind == CXCursor_ParmDecl ||
        referenced.kind == CXCursor_FunctionDecl) {
        cg_ast_expr_t *expr = cg_ast_expr_new(CG_AST_EXPR_VAR_REF, cursor, ctx);
        if (expr == NULL) {
            return NULL;
        }
        CXString name = clang_getCursorSpelling(referenced);
        const char *raw_name = clang_getCString(name);
        expr->as.var_ref.name = cg_frontend_dup_cstr(raw_name != NULL ? raw_name : "");
        expr->as.var_ref.is_function = (referenced.kind == CXCursor_FunctionDecl);
        clang_disposeString(name);
        if (expr->as.var_ref.name == NULL) {
            ctx->oom = true;
            cg_frontend_ast_expr_free(expr);
            return NULL;
        }
        return expr;
    }
    if (referenced.kind == CXCursor_EnumConstantDecl) {
        int64_t value = 0;
        if (!cg_eval_int(cursor, &value)) {
            return cg_expr_unknown(cursor, ctx);
        }
        cg_ast_type_t *type = cg_extract_type(clang_getCursorType(cursor), ctx);
        if (type == NULL) {
            return NULL;
        }
        cg_ast_expr_t *expr = cg_ast_expr_new(CG_AST_EXPR_CONST_INT, cursor, ctx);
        if (expr == NULL) {
            cg_frontend_ast_type_free(type);
            return NULL;
        }
        expr->type = type;
        expr->as.const_int = value;
        return expr;
    }
    return cg_expr_unknown(cursor, ctx);
}

static cg_ast_expr_t *cg_extract_literal(CXCursor cursor, cg_extract_ctx_t *ctx) {
    switch (cursor.kind) {
    case CXCursor_IntegerLiteral: {
        int64_t value = 0;
        if (!cg_eval_int(cursor, &value)) {
            return cg_expr_unknown(cursor, ctx);
        }
        cg_ast_type_t *type = cg_extract_type(clang_getCursorType(cursor), ctx);
        if (type == NULL) {
            return NULL;
        }
        cg_ast_expr_t *expr = cg_ast_expr_new(CG_AST_EXPR_CONST_INT, cursor, ctx);
        if (expr == NULL) {
            cg_frontend_ast_type_free(type);
            return NULL;
        }
        expr->type = type;
        expr->as.const_int = value;
        return expr;
    }
    case CXCursor_FloatingLiteral: {
        double value = 0.0;
        if (!cg_eval_double(cursor, &value)) {
            return cg_expr_unknown(cursor, ctx);
        }
        cg_ast_type_t *type = cg_extract_type(clang_getCursorType(cursor), ctx);
        if (type == NULL) {
            return NULL;
        }
        cg_ast_expr_t *expr = cg_ast_expr_new(CG_AST_EXPR_CONST_FLOAT, cursor, ctx);
        if (expr == NULL) {
            cg_frontend_ast_type_free(type);
            return NULL;
        }
        expr->type = type;
        expr->as.const_float = value;
        return expr;
    }
    case CXCursor_StringLiteral: {
        CXString spelling = clang_getCursorSpelling(cursor);
        char *value = cg_string_literal_value(
            clang_getCString(spelling) != NULL ? clang_getCString(spelling) : "");
        clang_disposeString(spelling);
        if (value == NULL) {
            ctx->oom = true;
            return NULL;
        }
        cg_ast_type_t *type = cg_extract_type(clang_getCursorType(cursor), ctx);
        if (type == NULL) {
            free(value);
            return NULL;
        }
        cg_ast_expr_t *expr = cg_ast_expr_new(CG_AST_EXPR_CONST_STRING, cursor, ctx);
        if (expr == NULL) {
            cg_frontend_ast_type_free(type);
            free(value);
            return NULL;
        }
        expr->type = type;
        expr->as.const_string = value;
        return expr;
    }
    default:
        return cg_expr_unknown(cursor, ctx);
    }
}

static cg_ast_expr_t *cg_extract_cast_expr(CXCursor cursor, CXCursor operand_cursor,
                                           cg_extract_ctx_t *ctx) {
    cg_ast_type_t *target = cg_extract_type(clang_getCursorType(cursor), ctx);
    if (target == NULL) {
        return NULL;
    }
    cg_ast_expr_t *operand = cg_extract_expr(operand_cursor, ctx);
    if (operand == NULL) {
        cg_frontend_ast_type_free(target);
        return NULL;
    }
    cg_ast_expr_t *expr = cg_ast_expr_new(CG_AST_EXPR_CAST, cursor, ctx);
    if (expr == NULL) {
        cg_frontend_ast_type_free(target);
        cg_frontend_ast_expr_free(operand);
        return NULL;
    }
    expr->as.cast.target = target;
    expr->as.cast.operand = operand;
    return expr;
}

static cg_ast_expr_t *cg_extract_unary(CXCursor cursor, const cg_child_list_t *children,
                                       cg_extract_ctx_t *ctx) {
    if (children->count < 1) {
        return cg_expr_unknown(cursor, ctx);
    }
    enum CXUnaryOperatorKind unop_kind = clang_getCursorUnaryOperatorKind(cursor);
    if (unop_kind == CXUnaryOperator_AddrOf) {
        cg_ast_expr_t *operand = cg_extract_expr(children->items[0], ctx);
        if (operand == NULL) {
            return NULL;
        }
        cg_ast_expr_t *expr = cg_ast_expr_new(CG_AST_EXPR_ADDR_OF, cursor, ctx);
        if (expr != NULL) {
            expr->as.operand = operand;
        }
        return expr;
    }
    if (unop_kind == CXUnaryOperator_Deref) {
        cg_ast_expr_t *operand = cg_extract_expr(children->items[0], ctx);
        if (operand == NULL) {
            return NULL;
        }
        cg_ast_expr_t *expr = cg_ast_expr_new(CG_AST_EXPR_DEREF, cursor, ctx);
        if (expr != NULL) {
            expr->as.operand = operand;
        }
        return expr;
    }
    cg_ast_unop_t unop = CG_AST_UNOP_PLUS;
    if (!cg_map_unop(unop_kind, &unop)) {
        return cg_expr_unknown(cursor, ctx);
    }
    cg_ast_expr_t *operand = cg_extract_expr(children->items[0], ctx);
    if (operand == NULL) {
        return NULL;
    }
    cg_ast_expr_t *expr = cg_ast_expr_new(CG_AST_EXPR_UNARY, cursor, ctx);
    if (expr == NULL) {
        return NULL;
    }
    expr->as.unary.op = unop;
    expr->as.unary.operand = operand;
    return expr;
}

static cg_ast_expr_t *cg_extract_binary(CXCursor cursor, const cg_child_list_t *children,
                                        cg_extract_ctx_t *ctx) {
    cg_ast_binop_t binop = CG_AST_BINOP_ADD;
    if (children->count < 2 || !cg_map_binop(clang_getCursorBinaryOperatorKind(cursor), &binop)) {
        return cg_expr_unknown(cursor, ctx);
    }
    cg_ast_expr_t *lhs = cg_extract_expr(children->items[0], ctx);
    if (lhs == NULL) {
        return NULL;
    }
    cg_ast_expr_t *rhs = cg_extract_expr(children->items[1], ctx);
    if (rhs == NULL) {
        cg_frontend_ast_expr_free(lhs);
        return NULL;
    }
    cg_ast_expr_t *expr = cg_ast_expr_new(CG_AST_EXPR_BINARY, cursor, ctx);
    if (expr == NULL) {
        cg_frontend_ast_expr_free(lhs);
        cg_frontend_ast_expr_free(rhs);
        return NULL;
    }
    expr->as.binary.op = binop;
    expr->as.binary.lhs = lhs;
    expr->as.binary.rhs = rhs;
    return expr;
}

static cg_ast_expr_t *cg_extract_subscript(CXCursor cursor, const cg_child_list_t *children,
                                           cg_extract_ctx_t *ctx) {
    if (children->count < 2) {
        return cg_expr_unknown(cursor, ctx);
    }
    cg_ast_expr_t *base = cg_extract_expr(children->items[0], ctx);
    if (base == NULL) {
        return NULL;
    }
    cg_ast_expr_t *index = cg_extract_expr(children->items[1], ctx);
    if (index == NULL) {
        cg_frontend_ast_expr_free(base);
        return NULL;
    }
    cg_ast_expr_t *expr = cg_ast_expr_new(CG_AST_EXPR_INDEX, cursor, ctx);
    if (expr == NULL) {
        cg_frontend_ast_expr_free(base);
        cg_frontend_ast_expr_free(index);
        return NULL;
    }
    expr->as.index.base = base;
    expr->as.index.index = index;
    return expr;
}

static cg_ast_expr_t *cg_extract_member(CXCursor cursor, const cg_child_list_t *children,
                                        cg_extract_ctx_t *ctx) {
    if (children->count < 1) {
        return cg_expr_unknown(cursor, ctx);
    }
    cg_ast_expr_t *base = cg_extract_expr(children->items[0], ctx);
    if (base == NULL) {
        return NULL;
    }
    CXString field_name = clang_getCursorSpelling(cursor);
    const char *raw_name = clang_getCString(field_name);
    cg_ast_expr_t *expr = cg_ast_expr_new(CG_AST_EXPR_FIELD, cursor, ctx);
    if (expr != NULL && raw_name != NULL && raw_name[0] != '\0') {
        expr->as.field.field_name = cg_frontend_dup_cstr(raw_name);
        if (expr->as.field.field_name == NULL) {
            ctx->oom = true;
            cg_frontend_ast_expr_free(expr);
            expr = NULL;
        }
    }
    clang_disposeString(field_name);
    if (expr == NULL) {
        cg_frontend_ast_expr_free(base);
        return NULL;
    }
    expr->as.field.base = base;
    return expr;
}

static cg_ast_expr_t *cg_extract_call(CXCursor cursor, const cg_child_list_t *children,
                                      cg_extract_ctx_t *ctx) {
    if (children->count < 1) {
        return cg_expr_unknown(cursor, ctx);
    }
    cg_ast_expr_t *callee = cg_extract_expr(children->items[0], ctx);
    if (callee == NULL) {
        return NULL;
    }
    size_t arg_count = children->count - 1;
    cg_ast_expr_t **args = NULL;
    if (arg_count > 0) {
        args = (cg_ast_expr_t **)calloc(arg_count, sizeof(*args));
        if (args == NULL) {
            ctx->oom = true;
            return NULL;
        }
        for (size_t idx = 0; idx < arg_count; idx++) {
            args[idx] = cg_extract_expr(children->items[idx + 1], ctx);
            if (args[idx] == NULL) {
                ctx->oom = true;
                break;
            }
        }
    }
    if (ctx->oom) {
        for (size_t idx = 0; idx < arg_count; idx++) {
            cg_frontend_ast_expr_free(args[idx]);
        }
        free((void *)args);
        cg_frontend_ast_expr_free(callee);
        return NULL;
    }
    cg_ast_expr_t *expr = cg_ast_expr_new(CG_AST_EXPR_CALL, cursor, ctx);
    if (expr == NULL) {
        for (size_t idx = 0; idx < arg_count; idx++) {
            cg_frontend_ast_expr_free(args[idx]);
        }
        free((void *)args);
        cg_frontend_ast_expr_free(callee);
        return NULL;
    }
    expr->as.call.callee = callee;
    expr->as.call.args = args;
    expr->as.call.arg_count = arg_count;
    return expr;
}

static cg_ast_expr_t *cg_extract_expr(CXCursor cursor, cg_extract_ctx_t *ctx) {
    cg_child_list_t children = {0};
    if (!cg_collect_children(cursor, &children)) {
        ctx->oom = true;
        return NULL;
    }

    cg_ast_expr_t *expr = NULL;
    switch (cursor.kind) {
    case CXCursor_ParenExpr:
        if (children.count >= 1) {
            expr = cg_extract_expr(children.items[0], ctx);
        } else {
            expr = cg_expr_unknown(cursor, ctx);
        }
        break;
    case CXCursor_UnexposedExpr:
        if (children.count == 1 &&
            cg_is_transparent_implicit_cast(clang_getCursorType(cursor), children.items[0])) {
            expr = cg_extract_expr(children.items[0], ctx);
        } else if (children.count == 1) {
            expr = cg_extract_cast_expr(cursor, children.items[0], ctx);
        } else {
            expr = cg_expr_unknown(cursor, ctx);
        }
        break;
    case CXCursor_CStyleCastExpr: {
        /* An elaborated cast target (`(struct S *)x`) adds a TypeRef child
         * before the actual operand expression. */
        CXCursor operand_cursor = clang_getNullCursor();
        for (size_t idx = 0; idx < children.count; idx++) {
            if (children.items[idx].kind != CXCursor_TypeRef) {
                operand_cursor = children.items[idx];
                break;
            }
        }
        if (!clang_Cursor_isNull(operand_cursor)) {
            expr = cg_extract_cast_expr(cursor, operand_cursor, ctx);
        } else {
            expr = cg_expr_unknown(cursor, ctx);
        }
        break;
    }
    case CXCursor_DeclRefExpr:
        expr = cg_extract_decl_ref(cursor, ctx);
        break;
    case CXCursor_IntegerLiteral:
    case CXCursor_FloatingLiteral:
    case CXCursor_StringLiteral:
        expr = cg_extract_literal(cursor, ctx);
        break;
    case CXCursor_UnaryOperator:
        expr = cg_extract_unary(cursor, &children, ctx);
        break;
    case CXCursor_BinaryOperator:
        expr = cg_extract_binary(cursor, &children, ctx);
        break;
    case CXCursor_ArraySubscriptExpr:
        expr = cg_extract_subscript(cursor, &children, ctx);
        break;
    case CXCursor_MemberRefExpr:
        expr = cg_extract_member(cursor, &children, ctx);
        break;
    case CXCursor_CallExpr:
        expr = cg_extract_call(cursor, &children, ctx);
        break;
    default:
        expr = cg_expr_unknown(cursor, ctx);
        break;
    }

    cg_child_list_free(&children);
    return expr;
}

/* --- Statement extraction --- */

static cg_ast_stmt_t *cg_extract_stmt(CXCursor cursor, cg_extract_ctx_t *ctx);
static cg_ast_stmt_t *cg_extract_expr_stmt(CXCursor cursor, cg_extract_ctx_t *ctx);

static cg_ast_stmt_t *cg_ast_stmt_new(cg_ast_stmt_kind_t kind, CXCursor cursor,
                                      cg_extract_ctx_t *ctx) {
    cg_ast_stmt_t *stmt = (cg_ast_stmt_t *)calloc(1, sizeof(*stmt));
    if (stmt == NULL) {
        ctx->oom = true;
        return NULL;
    }
    stmt->kind = kind;
    if (!cg_extract_bool_span(cursor, ctx, &stmt->span)) {
        free(stmt);
        return NULL;
    }
    return stmt;
}

static cg_ast_stmt_t *cg_stmt_unknown(CXCursor cursor, cg_extract_ctx_t *ctx) {
    return cg_ast_stmt_new(CG_AST_STMT_UNKNOWN, cursor, ctx);
}

static cg_ast_variable_t *cg_extract_variable(CXCursor cursor, cg_extract_ctx_t *ctx) {
    cg_ast_variable_t *variable = (cg_ast_variable_t *)calloc(1, sizeof(*variable));
    if (variable == NULL) {
        ctx->oom = true;
        return NULL;
    }
    CXString name = clang_getCursorSpelling(cursor);
    variable->name =
        cg_frontend_dup_cstr(clang_getCString(name) != NULL ? clang_getCString(name) : "");
    clang_disposeString(name);
    variable->type = cg_extract_type(clang_getCursorType(cursor), ctx);
    if (variable->name == NULL || variable->type == NULL) {
        ctx->oom = true;
        cg_frontend_ast_variable_free(variable);
        return NULL;
    }
    if (!cg_extract_bool_span(cursor, ctx, &variable->span)) {
        cg_frontend_ast_variable_free(variable);
        return NULL;
    }

    /*
     * VarDecl children mix type references, array bounds, and the initializer.
     * TypeRef children are skipped; for array-typed variables the first
     * remaining child is the array bound unless it is an initializer list.
     * Function-pointer-typed variables also report the prototype's parameter
     * declarations among the children (an anonymous ParmDecl for `void (*fp)
     * (void *)`); the initializer is an expression, never a declaration, so
     * declaration-kind children are skipped as well.
     */
    cg_child_list_t children = {0};
    if (!cg_collect_children(cursor, &children)) {
        ctx->oom = true;
        cg_frontend_ast_variable_free(variable);
        return NULL;
    }
    size_t first_idx = SIZE_MAX;
    size_t second_idx = SIZE_MAX;
    size_t remaining_count = 0;
    for (size_t idx = 0; idx < children.count; idx++) {
        enum CXCursorKind child_kind = children.items[idx].kind;
        if (child_kind == CXCursor_TypeRef || child_kind == CXCursor_ParmDecl ||
            child_kind == CXCursor_FieldDecl || child_kind == CXCursor_VarDecl ||
            child_kind == CXCursor_EnumConstantDecl) {
            continue;
        }
        remaining_count++;
        if (first_idx == SIZE_MAX) {
            first_idx = idx;
        } else if (second_idx == SIZE_MAX) {
            second_idx = idx;
        }
    }

    bool has_initializer = false;
    CXCursor initializer_cursor = clang_getNullCursor();
    if (variable->type->kind == CG_AST_TYPE_ARRAY) {
        if (remaining_count >= 2) {
            initializer_cursor = children.items[second_idx];
            has_initializer = true;
        } else if (remaining_count == 1 &&
                   children.items[first_idx].kind == CXCursor_InitListExpr) {
            initializer_cursor = children.items[first_idx];
            has_initializer = true;
        }
    } else if (remaining_count >= 1) {
        initializer_cursor = children.items[first_idx];
        has_initializer = true;
    }
    cg_child_list_free(&children);

    if (has_initializer) {
        variable->initializer = cg_extract_expr(initializer_cursor, ctx);
        if (variable->initializer == NULL) {
            cg_frontend_ast_variable_free(variable);
            return NULL;
        }
    }
    return variable;
}

static bool cg_extract_stmt_list(CXCursor parent, cg_extract_ctx_t *ctx, cg_ast_stmt_t ***out_stmts,
                                 size_t *out_count) {
    *out_stmts = NULL;
    *out_count = 0;
    cg_child_list_t children = {0};
    if (!cg_collect_children(parent, &children)) {
        ctx->oom = true;
        return false;
    }
    if (children.count > 0) {
        size_t count = children.count;
        cg_ast_stmt_t **stmts = (cg_ast_stmt_t **)calloc(count, sizeof(*stmts));
        if (stmts == NULL) {
            ctx->oom = true;
            cg_child_list_free(&children);
            return false;
        }
        for (size_t idx = 0; idx < count; idx++) {
            stmts[idx] = cg_extract_stmt(children.items[idx], ctx);
            if (stmts[idx] == NULL) {
                ctx->oom = true;
                break;
            }
        }
        cg_child_list_free(&children);
        if (ctx->oom) {
            for (size_t idx = 0; idx < count; idx++) {
                cg_frontend_ast_stmt_free(stmts[idx]);
            }
            free((void *)stmts);
            return false;
        }
        *out_stmts = stmts;
        *out_count = count;
        return true;
    }
    cg_child_list_free(&children);
    return true;
}

static cg_ast_stmt_t *cg_extract_block(CXCursor cursor, cg_extract_ctx_t *ctx) {
    cg_ast_stmt_t **stmts = NULL;
    size_t count = 0;
    if (!cg_extract_stmt_list(cursor, ctx, &stmts, &count)) {
        return NULL;
    }
    cg_ast_stmt_t *stmt = cg_ast_stmt_new(CG_AST_STMT_BLOCK, cursor, ctx);
    if (stmt == NULL) {
        for (size_t idx = 0; idx < count; idx++) {
            cg_frontend_ast_stmt_free(stmts[idx]);
        }
        free((void *)stmts);
        return NULL;
    }
    stmt->as.block.stmts = stmts;
    stmt->as.block.count = count;
    return stmt;
}

static cg_ast_stmt_t *cg_extract_decl_stmt(CXCursor cursor, cg_extract_ctx_t *ctx) {
    cg_child_list_t children = {0};
    if (!cg_collect_children(cursor, &children)) {
        ctx->oom = true;
        return NULL;
    }

    size_t var_count = 0;
    for (size_t idx = 0; idx < children.count; idx++) {
        if (children.items[idx].kind == CXCursor_VarDecl) {
            var_count++;
        }
    }
    if (var_count == 0) {
        /* Declarations without variables (e.g., in-function typedefs) carry no
         * executable content for the IR. */
        cg_child_list_free(&children);
        return cg_ast_stmt_new(CG_AST_STMT_EMPTY, cursor, ctx);
    }

    cg_ast_stmt_t **decls = (cg_ast_stmt_t **)calloc(var_count, sizeof(*decls));
    if (decls == NULL) {
        ctx->oom = true;
        cg_child_list_free(&children);
        return NULL;
    }
    size_t decl_count = 0;
    for (size_t idx = 0; idx < children.count; idx++) {
        if (children.items[idx].kind != CXCursor_VarDecl) {
            continue;
        }
        cg_ast_variable_t *variable = cg_extract_variable(children.items[idx], ctx);
        if (variable == NULL) {
            break;
        }
        cg_ast_stmt_t *decl = cg_ast_stmt_new(CG_AST_STMT_DECL, children.items[idx], ctx);
        if (decl == NULL) {
            cg_frontend_ast_variable_free(variable);
            break;
        }
        decl->as.variable = variable;
        decls[decl_count++] = decl;
    }
    cg_child_list_free(&children);

    if (ctx->oom || decl_count != var_count) {
        for (size_t idx = 0; idx < decl_count; idx++) {
            cg_frontend_ast_stmt_free(decls[idx]);
        }
        free((void *)decls);
        return NULL;
    }

    if (decl_count == 1) {
        cg_ast_stmt_t *decl = decls[0];
        free((void *)decls);
        return decl;
    }
    cg_ast_stmt_t *block = cg_ast_stmt_new(CG_AST_STMT_BLOCK, cursor, ctx);
    if (block == NULL) {
        for (size_t idx = 0; idx < decl_count; idx++) {
            cg_frontend_ast_stmt_free(decls[idx]);
        }
        free((void *)decls);
        return NULL;
    }
    block->as.block.stmts = decls;
    block->as.block.count = decl_count;
    return block;
}

static cg_ast_stmt_t *cg_extract_if(CXCursor cursor, cg_extract_ctx_t *ctx) {
    cg_child_list_t children = {0};
    if (!cg_collect_children(cursor, &children)) {
        ctx->oom = true;
        return NULL;
    }
    /* libclang represents `else` (including `else if`) as a third child. */
    if (children.count < 2) {
        cg_child_list_free(&children);
        return cg_stmt_unknown(cursor, ctx);
    }
    bool has_else = children.count >= 3;
    cg_ast_expr_t *cond = cg_extract_expr(children.items[0], ctx);
    cg_ast_stmt_t *then_branch = cg_extract_stmt(children.items[1], ctx);
    cg_ast_stmt_t *else_branch = has_else ? cg_extract_stmt(children.items[2], ctx) : NULL;
    cg_child_list_free(&children);
    if (cond == NULL || then_branch == NULL || (has_else && else_branch == NULL)) {
        ctx->oom = true;
        cg_frontend_ast_expr_free(cond);
        cg_frontend_ast_stmt_free(then_branch);
        cg_frontend_ast_stmt_free(else_branch);
        return NULL;
    }
    cg_ast_stmt_t *stmt = cg_ast_stmt_new(CG_AST_STMT_IF, cursor, ctx);
    if (stmt == NULL) {
        cg_frontend_ast_expr_free(cond);
        cg_frontend_ast_stmt_free(then_branch);
        cg_frontend_ast_stmt_free(else_branch);
        return NULL;
    }
    stmt->as.if_stmt.cond = cond;
    stmt->as.if_stmt.then_branch = then_branch;
    stmt->as.if_stmt.else_branch = else_branch;
    return stmt;
}

static cg_ast_stmt_t *cg_extract_while(CXCursor cursor, cg_extract_ctx_t *ctx) {
    cg_child_list_t children = {0};
    if (!cg_collect_children(cursor, &children)) {
        ctx->oom = true;
        return NULL;
    }
    if (children.count < 2) {
        cg_child_list_free(&children);
        return cg_stmt_unknown(cursor, ctx);
    }
    cg_ast_expr_t *cond = cg_extract_expr(children.items[0], ctx);
    cg_ast_stmt_t *body = cg_extract_stmt(children.items[1], ctx);
    cg_child_list_free(&children);
    if (cond == NULL || body == NULL) {
        ctx->oom = true;
        cg_frontend_ast_expr_free(cond);
        cg_frontend_ast_stmt_free(body);
        return NULL;
    }
    cg_ast_stmt_t *stmt = cg_ast_stmt_new(CG_AST_STMT_WHILE, cursor, ctx);
    if (stmt == NULL) {
        cg_frontend_ast_expr_free(cond);
        cg_frontend_ast_stmt_free(body);
        return NULL;
    }
    stmt->as.while_stmt.cond = cond;
    stmt->as.while_stmt.body = body;
    return stmt;
}

/*
 * libclang skips missing `for` substatements, so the child list alone cannot
 * tell condition from step. Tokenizing the statement header and locating the
 * two separator semicolons assigns each child to its source slot.
 */
typedef struct cg_for_header_scan {
    int paren_depth;
    int brace_depth;
    unsigned int separators[2];
    size_t separator_count;
    bool header_done;
} cg_for_header_scan_t;

static void cg_track_punct_token(CXTranslationUnit cx_unit, CXToken token,
                                 cg_for_header_scan_t *scan) {
    CXString spelling = clang_getTokenSpelling(cx_unit, token);
    const char *text = clang_getCString(spelling);
    if (text != NULL) {
        if (strcmp(text, "(") == 0) {
            scan->paren_depth++;
        } else if (strcmp(text, ")") == 0) {
            if (scan->paren_depth > 0) {
                scan->paren_depth--;
            }
            if (scan->paren_depth == 0) {
                scan->header_done = true;
            }
        } else if (strcmp(text, "{") == 0) {
            scan->brace_depth++;
        } else if (strcmp(text, "}") == 0) {
            if (scan->brace_depth > 0) {
                scan->brace_depth--;
            }
        } else if (strcmp(text, ";") == 0 && scan->paren_depth == 1 && scan->brace_depth == 0 &&
                   scan->separator_count < 2) {
            CXSourceLocation loc = clang_getRangeStart(clang_getTokenExtent(cx_unit, token));
            CXFile token_file = NULL;
            unsigned int line = 0;
            unsigned int column = 0;
            unsigned int offset = 0;
            clang_getExpansionLocation(loc, &token_file, &line, &column, &offset);
            scan->separators[scan->separator_count] = offset;
            scan->separator_count++;
        }
    }
    clang_disposeString(spelling);
}

static bool cg_find_for_separators(CXTranslationUnit cx_unit, CXCursor for_cursor,
                                   unsigned int *out_semi1, unsigned int *out_semi2) {
    CXSourceRange range = clang_getCursorExtent(for_cursor);
    CXToken *tokens = NULL;
    unsigned int token_count = 0;
    clang_tokenize(cx_unit, range, &tokens, &token_count);
    if (tokens == NULL) {
        return false;
    }

    cg_for_header_scan_t scan;
    memset(&scan, 0, sizeof(scan));
    for (unsigned int idx = 0; idx < token_count && !scan.header_done; idx++) {
        if (clang_getTokenKind(tokens[idx]) == CXToken_Punctuation) {
            cg_track_punct_token(cx_unit, tokens[idx], &scan);
        }
    }
    clang_disposeTokens(cx_unit, tokens, token_count);

    if (scan.separator_count != 2) {
        return false;
    }
    *out_semi1 = scan.separators[0];
    *out_semi2 = scan.separators[1];
    return true;
}

static unsigned int cg_cursor_start_offset(CXCursor cursor);

static void cg_assign_for_slots(const cg_child_list_t *children, size_t part_count,
                                bool have_separators, unsigned int semi1, unsigned int semi2,
                                CXCursor *init_cursor, CXCursor *cond_cursor,
                                CXCursor *step_cursor) {
    for (size_t idx = 0; idx < part_count; idx++) {
        CXCursor part = children->items[idx];
        if (part.kind == CXCursor_DeclStmt) {
            *init_cursor = part;
            continue;
        }
        if (have_separators) {
            unsigned int offset = cg_cursor_start_offset(part);
            if (offset < semi1) {
                *init_cursor = part;
            } else if (offset < semi2) {
                *cond_cursor = part;
            } else {
                *step_cursor = part;
            }
        } else if (clang_Cursor_isNull(*cond_cursor)) {
            /* Defensive fallback: valid C always yields both separators. */
            *cond_cursor = part;
        } else if (clang_Cursor_isNull(*step_cursor)) {
            *step_cursor = part;
        }
    }
}

static unsigned int cg_cursor_start_offset(CXCursor cursor) {
    CXSourceLocation loc = clang_getRangeStart(clang_getCursorExtent(cursor));
    CXFile file = NULL;
    unsigned int line = 0;
    unsigned int column = 0;
    unsigned int offset = 0;
    clang_getExpansionLocation(loc, &file, &line, &column, &offset);
    return offset;
}

static bool cg_map_compound_assign(enum CXBinaryOperatorKind clang_op, cg_ast_binop_t *out_op) {
    switch (clang_op) {
    case CXBinaryOperator_MulAssign:
        *out_op = CG_AST_BINOP_MUL;
        return true;
    case CXBinaryOperator_DivAssign:
        *out_op = CG_AST_BINOP_DIV;
        return true;
    case CXBinaryOperator_RemAssign:
        *out_op = CG_AST_BINOP_MOD;
        return true;
    case CXBinaryOperator_AddAssign:
        *out_op = CG_AST_BINOP_ADD;
        return true;
    case CXBinaryOperator_SubAssign:
        *out_op = CG_AST_BINOP_SUB;
        return true;
    case CXBinaryOperator_ShlAssign:
        *out_op = CG_AST_BINOP_SHL;
        return true;
    case CXBinaryOperator_ShrAssign:
        *out_op = CG_AST_BINOP_SHR;
        return true;
    case CXBinaryOperator_AndAssign:
        *out_op = CG_AST_BINOP_BIT_AND;
        return true;
    case CXBinaryOperator_XorAssign:
        *out_op = CG_AST_BINOP_BIT_XOR;
        return true;
    case CXBinaryOperator_OrAssign:
        *out_op = CG_AST_BINOP_BIT_OR;
        return true;
    default:
        return false;
    }
}

static cg_ast_stmt_t *cg_extract_for(CXCursor cursor, cg_extract_ctx_t *ctx) {
    cg_child_list_t children = {0};
    if (!cg_collect_children(cursor, &children)) {
        ctx->oom = true;
        return NULL;
    }
    if (children.count == 0) {
        cg_child_list_free(&children);
        return cg_stmt_unknown(cursor, ctx);
    }

    CXCursor body_cursor = children.items[children.count - 1];
    size_t part_count = children.count - 1;
    unsigned int semi1 = 0;
    unsigned int semi2 = 0;
    bool have_separators = cg_find_for_separators(ctx->cx_unit, cursor, &semi1, &semi2);

    CXCursor init_cursor = clang_getNullCursor();
    CXCursor cond_cursor = clang_getNullCursor();
    CXCursor step_cursor = clang_getNullCursor();
    cg_assign_for_slots(&children, part_count, have_separators, semi1, semi2, &init_cursor,
                        &cond_cursor, &step_cursor);

    cg_ast_stmt_t *init_stmt = NULL;
    if (!clang_Cursor_isNull(init_cursor)) {
        init_stmt = cg_extract_stmt(init_cursor, ctx);
        if (init_stmt == NULL) {
            ctx->oom = true;
        }
    }
    cg_ast_expr_t *cond_expr = NULL;
    if (!clang_Cursor_isNull(cond_cursor)) {
        cond_expr = cg_extract_expr(cond_cursor, ctx);
        if (cond_expr == NULL) {
            ctx->oom = true;
        }
    }
    /*
     * The IR models the loop step as a statement so mutating forms such as
     * `++idx` and `idx += 1` translate faithfully instead of degrading to
     * unknown nodes.
     */
    cg_ast_stmt_t *step_stmt = NULL;
    if (!clang_Cursor_isNull(step_cursor)) {
        step_stmt = cg_extract_expr_stmt(step_cursor, ctx);
        if (step_stmt == NULL) {
            ctx->oom = true;
        }
    }
    cg_ast_stmt_t *body_stmt = cg_extract_stmt(body_cursor, ctx);
    if (body_stmt == NULL) {
        ctx->oom = true;
    }
    cg_child_list_free(&children);

    if (ctx->oom) {
        cg_frontend_ast_stmt_free(init_stmt);
        cg_frontend_ast_expr_free(cond_expr);
        cg_frontend_ast_stmt_free(step_stmt);
        cg_frontend_ast_stmt_free(body_stmt);
        return NULL;
    }

    cg_ast_stmt_t *stmt = cg_ast_stmt_new(CG_AST_STMT_FOR, cursor, ctx);
    if (stmt == NULL) {
        cg_frontend_ast_stmt_free(init_stmt);
        cg_frontend_ast_expr_free(cond_expr);
        cg_frontend_ast_stmt_free(step_stmt);
        cg_frontend_ast_stmt_free(body_stmt);
        return NULL;
    }
    stmt->as.for_stmt.init = init_stmt;
    stmt->as.for_stmt.cond = cond_expr;
    stmt->as.for_stmt.step = step_stmt;
    stmt->as.for_stmt.body = body_stmt;
    return stmt;
}

/* --- Switch extraction --- */

typedef struct cg_case_builder {
    cg_ast_case_t *cases;
    size_t case_count;
    size_t case_capacity;
    cg_ast_expr_t **cur_values;
    size_t cur_value_count;
    size_t cur_value_capacity;
    cg_ast_stmt_t **cur_stmts;
    size_t cur_stmt_count;
    size_t cur_stmt_capacity;
    bool in_case;
} cg_case_builder_t;

static void cg_case_builder_init(cg_case_builder_t *builder) {
    memset(builder, 0, sizeof(*builder));
}

static void cg_case_builder_free(cg_case_builder_t *builder) {
    for (size_t idx = 0; idx < builder->case_count; idx++) {
        for (size_t val_idx = 0; val_idx < builder->cases[idx].value_count; val_idx++) {
            cg_frontend_ast_expr_free(builder->cases[idx].values[val_idx]);
        }
        free((void *)builder->cases[idx].values);
        for (size_t stmt_idx = 0; stmt_idx < builder->cases[idx].stmt_count; stmt_idx++) {
            cg_frontend_ast_stmt_free(builder->cases[idx].stmts[stmt_idx]);
        }
        free((void *)builder->cases[idx].stmts);
    }
    free((void *)builder->cases);
    for (size_t idx = 0; idx < builder->cur_value_count; idx++) {
        cg_frontend_ast_expr_free(builder->cur_values[idx]);
    }
    free((void *)builder->cur_values);
    for (size_t idx = 0; idx < builder->cur_stmt_count; idx++) {
        cg_frontend_ast_stmt_free(builder->cur_stmts[idx]);
    }
    free((void *)builder->cur_stmts);
    memset(builder, 0, sizeof(*builder));
}

static bool cg_case_push_value(cg_case_builder_t *builder, cg_ast_expr_t *value) {
    if (builder->cur_value_count == builder->cur_value_capacity) {
        size_t new_capacity =
            builder->cur_value_capacity == 0 ? 4 : builder->cur_value_capacity * 2;
        cg_ast_expr_t **grown =
            (cg_ast_expr_t **)realloc((void *)builder->cur_values, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        builder->cur_values = grown;
        builder->cur_value_capacity = new_capacity;
    }
    builder->cur_values[builder->cur_value_count++] = value;
    return true;
}

static bool cg_case_push_stmt(cg_case_builder_t *builder, cg_ast_stmt_t *stmt) {
    if (builder->cur_stmt_count == builder->cur_stmt_capacity) {
        size_t new_capacity = builder->cur_stmt_capacity == 0 ? 4 : builder->cur_stmt_capacity * 2;
        cg_ast_stmt_t **grown =
            (cg_ast_stmt_t **)realloc((void *)builder->cur_stmts, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        builder->cur_stmts = grown;
        builder->cur_stmt_capacity = new_capacity;
    }
    builder->cur_stmts[builder->cur_stmt_count++] = stmt;
    return true;
}

/* Moves the accumulated values/statements into a finalized case. */
static bool cg_case_flush(cg_case_builder_t *builder) {
    if (!builder->in_case) {
        return true;
    }
    if (builder->case_count == builder->case_capacity) {
        size_t new_capacity = builder->case_capacity == 0 ? 4 : builder->case_capacity * 2;
        cg_ast_case_t *grown =
            (cg_ast_case_t *)realloc((void *)builder->cases, new_capacity * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        builder->cases = grown;
        builder->case_capacity = new_capacity;
    }
    cg_ast_case_t *case_item = &builder->cases[builder->case_count];
    case_item->values = builder->cur_values;
    case_item->value_count = builder->cur_value_count;
    case_item->stmts = builder->cur_stmts;
    case_item->stmt_count = builder->cur_stmt_count;
    builder->case_count++;
    builder->cur_values = NULL;
    builder->cur_value_count = 0;
    builder->cur_value_capacity = 0;
    builder->cur_stmts = NULL;
    builder->cur_stmt_count = 0;
    builder->cur_stmt_capacity = 0;
    builder->in_case = false;
    return true;
}

static cg_ast_expr_t *cg_case_value(CXCursor value_cursor, cg_extract_ctx_t *ctx) {
    int64_t value = 0;
    if (cg_eval_int(value_cursor, &value)) {
        cg_ast_type_t *type = cg_extract_type(clang_getCursorType(value_cursor), ctx);
        if (type == NULL) {
            return NULL;
        }
        cg_ast_expr_t *expr = cg_ast_expr_new(CG_AST_EXPR_CONST_INT, value_cursor, ctx);
        if (expr == NULL) {
            cg_frontend_ast_type_free(type);
            return NULL;
        }
        expr->type = type;
        expr->as.const_int = value;
        return expr;
    }
    /* Non-constant case values stay as regular (possibly unknown) expressions. */
    return cg_extract_expr(value_cursor, ctx);
}

static bool cg_collect_case_labels(CXCursor label_cursor, cg_case_builder_t *builder,
                                   cg_extract_ctx_t *ctx) {
    cg_child_list_t children = {0};
    if (!cg_collect_children(label_cursor, &children)) {
        ctx->oom = true;
        return false;
    }
    /*
     * Only CaseStmt carries a value child; a DefaultStmt's children are all
     * statements.
     */
    size_t idx = 0;
    bool first_is_value = label_cursor.kind == CXCursor_CaseStmt && children.count > 0 &&
                          children.items[0].kind != CXCursor_CaseStmt &&
                          children.items[0].kind != CXCursor_DefaultStmt;
    if (first_is_value) {
        cg_ast_expr_t *value = cg_case_value(children.items[0], ctx);
        if (value == NULL) {
            ctx->oom = true;
            cg_child_list_free(&children);
            return false;
        }
        if (!cg_case_push_value(builder, value)) {
            ctx->oom = true;
            cg_frontend_ast_expr_free(value);
            cg_child_list_free(&children);
            return false;
        }
        idx = 1;
    }
    for (; idx < children.count; idx++) {
        CXCursor child = children.items[idx];
        if (child.kind == CXCursor_CaseStmt || child.kind == CXCursor_DefaultStmt) {
            /* Fall-through labels merge into the case being accumulated. */
            if (!cg_collect_case_labels(child, builder, ctx)) {
                cg_child_list_free(&children);
                return false;
            }
            continue;
        }
        cg_ast_stmt_t *stmt = cg_extract_stmt(child, ctx);
        if (stmt == NULL) {
            ctx->oom = true;
            cg_child_list_free(&children);
            return false;
        }
        if (!cg_case_push_stmt(builder, stmt)) {
            ctx->oom = true;
            cg_frontend_ast_stmt_free(stmt);
            cg_child_list_free(&children);
            return false;
        }
    }
    cg_child_list_free(&children);
    return true;
}

/*
 * Walks the switch body: labels start cases, trailing statements (e.g.
 * `break`) attach to the current case. Statements before the first label
 * cannot be attached to the IR switch model and are skipped.
 */
static bool cg_collect_switch_body(CXCursor body_cursor, cg_case_builder_t *builder,
                                   cg_extract_ctx_t *ctx) {
    cg_child_list_t body_children = {0};
    if (!cg_collect_children(body_cursor, &body_children)) {
        ctx->oom = true;
        return false;
    }
    for (size_t idx = 0; idx < body_children.count && !ctx->oom; idx++) {
        CXCursor child = body_children.items[idx];
        if (child.kind == CXCursor_CaseStmt || child.kind == CXCursor_DefaultStmt) {
            if (!cg_case_flush(builder)) {
                ctx->oom = true;
                break;
            }
            builder->in_case = true;
            if (!cg_collect_case_labels(child, builder, ctx)) {
                break;
            }
        } else if (builder->in_case) {
            cg_ast_stmt_t *stmt = cg_extract_stmt(child, ctx);
            if (stmt == NULL) {
                ctx->oom = true;
                break;
            }
            if (!cg_case_push_stmt(builder, stmt)) {
                ctx->oom = true;
                cg_frontend_ast_stmt_free(stmt);
                break;
            }
        }
    }
    cg_child_list_free(&body_children);
    if (!ctx->oom && !cg_case_flush(builder)) {
        ctx->oom = true;
        return false;
    }
    return !ctx->oom;
}

static cg_ast_stmt_t *cg_extract_switch(CXCursor cursor, cg_extract_ctx_t *ctx) {
    cg_child_list_t children = {0};
    if (!cg_collect_children(cursor, &children)) {
        ctx->oom = true;
        return NULL;
    }
    if (children.count < 2) {
        cg_child_list_free(&children);
        return cg_stmt_unknown(cursor, ctx);
    }

    cg_ast_expr_t *cond = cg_extract_expr(children.items[0], ctx);
    if (cond == NULL) {
        ctx->oom = true;
        cg_child_list_free(&children);
        return NULL;
    }
    CXCursor body_cursor = children.items[1];
    if (body_cursor.kind != CXCursor_CompoundStmt) {
        /* A brace-less switch body cannot map onto the IR case model. */
        cg_child_list_free(&children);
        cg_frontend_ast_expr_free(cond);
        return cg_stmt_unknown(cursor, ctx);
    }
    cg_child_list_free(&children);

    cg_case_builder_t builder;
    cg_case_builder_init(&builder);
    if (!cg_collect_switch_body(body_cursor, &builder, ctx)) {
        cg_case_builder_free(&builder);
        cg_frontend_ast_expr_free(cond);
        return NULL;
    }

    cg_ast_stmt_t *stmt = cg_ast_stmt_new(CG_AST_STMT_SWITCH, cursor, ctx);
    if (stmt == NULL) {
        cg_case_builder_free(&builder);
        cg_frontend_ast_expr_free(cond);
        return NULL;
    }
    stmt->as.switch_stmt.cond = cond;
    stmt->as.switch_stmt.cases = builder.cases;
    stmt->as.switch_stmt.case_count = builder.case_count;
    return stmt;
}

static cg_ast_stmt_t *cg_extract_goto(CXCursor cursor, cg_extract_ctx_t *ctx) {
    cg_child_list_t children = {0};
    if (!cg_collect_children(cursor, &children)) {
        ctx->oom = true;
        return NULL;
    }
    char *label = NULL;
    bool label_alloc_failed = false;
    if (children.count >= 1) {
        CXString label_name = clang_getCursorSpelling(children.items[0]);
        const char *raw_name = clang_getCString(label_name);
        if (raw_name != NULL && raw_name[0] != '\0') {
            label = cg_frontend_dup_cstr(raw_name);
            label_alloc_failed = (label == NULL);
        }
        clang_disposeString(label_name);
    }
    cg_child_list_free(&children);
    if (label_alloc_failed) {
        ctx->oom = true;
        return NULL;
    }
    if (label == NULL) {
        return cg_stmt_unknown(cursor, ctx);
    }
    cg_ast_stmt_t *stmt = cg_ast_stmt_new(CG_AST_STMT_GOTO, cursor, ctx);
    if (stmt == NULL) {
        free(label);
        return NULL;
    }
    stmt->as.label.label = label;
    stmt->as.label.body = NULL;
    return stmt;
}

static cg_ast_stmt_t *cg_extract_label(CXCursor cursor, cg_extract_ctx_t *ctx) {
    CXString label_name = clang_getCursorSpelling(cursor);
    const char *raw_name = clang_getCString(label_name);
    char *label = (raw_name != NULL && raw_name[0] != '\0') ? cg_frontend_dup_cstr(raw_name) : NULL;
    clang_disposeString(label_name);
    if (label == NULL) {
        if (raw_name != NULL && raw_name[0] != '\0') {
            ctx->oom = true;
        }
        return cg_stmt_unknown(cursor, ctx);
    }

    /*
     * IR labels carry no body, so the labeled statement is flattened into a
     * block: [LABEL, labeled-stmt...].
     */
    cg_ast_stmt_t **body_stmts = NULL;
    size_t body_count = 0;
    if (!cg_extract_stmt_list(cursor, ctx, &body_stmts, &body_count)) {
        free(label);
        return NULL;
    }
    cg_ast_stmt_t **all_stmts = (cg_ast_stmt_t **)calloc(body_count + 1, sizeof(*all_stmts));
    if (all_stmts == NULL) {
        ctx->oom = true;
        for (size_t idx = 0; idx < body_count; idx++) {
            cg_frontend_ast_stmt_free(body_stmts[idx]);
        }
        free((void *)body_stmts);
        free(label);
        return NULL;
    }
    cg_ast_stmt_t *label_stmt = cg_ast_stmt_new(CG_AST_STMT_LABEL, cursor, ctx);
    if (label_stmt == NULL) {
        for (size_t idx = 0; idx < body_count; idx++) {
            cg_frontend_ast_stmt_free(body_stmts[idx]);
        }
        free((void *)body_stmts);
        free((void *)all_stmts);
        free(label);
        return NULL;
    }
    label_stmt->as.label.label = label;
    label_stmt->as.label.body = NULL;
    all_stmts[0] = label_stmt;
    for (size_t idx = 0; idx < body_count; idx++) {
        all_stmts[idx + 1] = body_stmts[idx];
    }
    free((void *)body_stmts);

    cg_ast_stmt_t *block = cg_ast_stmt_new(CG_AST_STMT_BLOCK, cursor, ctx);
    if (block == NULL) {
        for (size_t idx = 0; idx <= body_count; idx++) {
            cg_frontend_ast_stmt_free(all_stmts[idx]);
        }
        free((void *)all_stmts);
        return NULL;
    }
    block->as.block.stmts = all_stmts;
    block->as.block.count = body_count + 1;
    return block;
}

/*
 * Expression statements: simple and compound assignments plus increment and
 * decrement become ASSIGN statements; every other expression becomes an
 * expression statement.
 */
static bool cg_make_assign(cg_ast_stmt_t **out_stmt, cg_ast_expr_t *target, cg_ast_expr_t *value,
                           CXCursor cursor, cg_extract_ctx_t *ctx) {
    cg_ast_stmt_t *stmt = cg_ast_stmt_new(CG_AST_STMT_ASSIGN, cursor, ctx);
    if (stmt == NULL) {
        cg_frontend_ast_expr_free(target);
        cg_frontend_ast_expr_free(value);
        return false;
    }
    stmt->as.assign.target = target;
    stmt->as.assign.value = value;
    *out_stmt = stmt;
    return true;
}

/* Builds `lhs <op> rhs`, the value side of an expanded assignment. On
 * failure both operands are released. */
static cg_ast_expr_t *cg_build_assign_value(CXCursor cursor, cg_ast_binop_t binop,
                                            cg_ast_expr_t *lhs, cg_ast_expr_t *rhs,
                                            cg_extract_ctx_t *ctx) {
    cg_ast_expr_t *value = cg_ast_expr_new(CG_AST_EXPR_BINARY, cursor, ctx);
    if (value == NULL) {
        cg_frontend_ast_expr_free(lhs);
        cg_frontend_ast_expr_free(rhs);
        return NULL;
    }
    value->as.binary.op = binop;
    value->as.binary.lhs = lhs;
    value->as.binary.rhs = rhs;
    return value;
}

static bool cg_finish_assign_stmt(cg_ast_stmt_t **out_stmt, cg_ast_expr_t *target,
                                  cg_ast_expr_t *value, CXCursor cursor, cg_extract_ctx_t *ctx) {
    if (target == NULL || value == NULL) {
        ctx->oom = true;
        cg_frontend_ast_expr_free(target);
        cg_frontend_ast_expr_free(value);
        return false;
    }
    return cg_make_assign(out_stmt, target, value, cursor, ctx);
}

static cg_ast_stmt_t *cg_extract_simple_assign_stmt(const cg_child_list_t *children,
                                                    CXCursor cursor, cg_extract_ctx_t *ctx) {
    if (children->count < 2) {
        return cg_stmt_unknown(cursor, ctx);
    }
    cg_ast_expr_t *target = cg_extract_expr(children->items[0], ctx);
    cg_ast_expr_t *value = cg_extract_expr(children->items[1], ctx);
    cg_ast_stmt_t *stmt = NULL;
    if (!cg_finish_assign_stmt(&stmt, target, value, cursor, ctx)) {
        return NULL;
    }
    return stmt;
}

static cg_ast_stmt_t *cg_extract_compound_assign_stmt(const cg_child_list_t *children,
                                                      CXCursor cursor, cg_extract_ctx_t *ctx) {
    cg_ast_binop_t binop = CG_AST_BINOP_ADD;
    if (children->count < 2 ||
        !cg_map_compound_assign(clang_getCursorBinaryOperatorKind(cursor), &binop)) {
        return cg_stmt_unknown(cursor, ctx);
    }
    cg_ast_expr_t *target = cg_extract_expr(children->items[0], ctx);
    /* The left-hand side appears on both sides of the expanded form. */
    cg_ast_expr_t *lhs_copy = cg_extract_expr(children->items[0], ctx);
    cg_ast_expr_t *rhs = cg_extract_expr(children->items[1], ctx);
    cg_ast_expr_t *value = cg_build_assign_value(cursor, binop, lhs_copy, rhs, ctx);
    cg_ast_stmt_t *stmt = NULL;
    if (value == NULL || !cg_finish_assign_stmt(&stmt, target, value, cursor, ctx)) {
        return NULL;
    }
    return stmt;
}

static cg_ast_stmt_t *cg_extract_increment_stmt(const cg_child_list_t *children, CXCursor cursor,
                                                cg_extract_ctx_t *ctx) {
    enum CXUnaryOperatorKind unop_kind = clang_getCursorUnaryOperatorKind(cursor);
    bool is_increment = unop_kind == CXUnaryOperator_PreInc || unop_kind == CXUnaryOperator_PostInc;
    bool is_decrement = unop_kind == CXUnaryOperator_PreDec || unop_kind == CXUnaryOperator_PostDec;
    if (children->count < 1 || (!is_increment && !is_decrement)) {
        return cg_stmt_unknown(cursor, ctx);
    }
    cg_ast_binop_t binop = is_increment ? CG_AST_BINOP_ADD : CG_AST_BINOP_SUB;
    cg_ast_expr_t *target = cg_extract_expr(children->items[0], ctx);
    cg_ast_expr_t *lhs_copy = cg_extract_expr(children->items[0], ctx);
    cg_ast_type_t *one_type = cg_extract_type(clang_getCursorType(cursor), ctx);
    if (target == NULL || lhs_copy == NULL || one_type == NULL) {
        ctx->oom = true;
        cg_frontend_ast_expr_free(target);
        cg_frontend_ast_expr_free(lhs_copy);
        return NULL;
    }
    cg_ast_expr_t *one = cg_ast_expr_new(CG_AST_EXPR_CONST_INT, cursor, ctx);
    if (one == NULL) {
        cg_frontend_ast_expr_free(target);
        cg_frontend_ast_expr_free(lhs_copy);
        return NULL;
    }
    one->type = one_type;
    one->as.const_int = 1;
    cg_ast_expr_t *value = cg_build_assign_value(cursor, binop, lhs_copy, one, ctx);
    cg_ast_stmt_t *stmt = NULL;
    if (value == NULL || !cg_finish_assign_stmt(&stmt, target, value, cursor, ctx)) {
        return NULL;
    }
    return stmt;
}

static cg_ast_stmt_t *cg_extract_expr_stmt(CXCursor cursor, cg_extract_ctx_t *ctx) {
    cg_child_list_t children = {0};
    if (!cg_collect_children(cursor, &children)) {
        ctx->oom = true;
        return NULL;
    }

    cg_ast_stmt_t *stmt = NULL;
    if (cursor.kind == CXCursor_BinaryOperator &&
        clang_getCursorBinaryOperatorKind(cursor) == CXBinaryOperator_Assign) {
        stmt = cg_extract_simple_assign_stmt(&children, cursor, ctx);
    } else if (cursor.kind == CXCursor_CompoundAssignOperator) {
        stmt = cg_extract_compound_assign_stmt(&children, cursor, ctx);
    } else if (cursor.kind == CXCursor_UnaryOperator) {
        stmt = cg_extract_increment_stmt(&children, cursor, ctx);
    } else {
        cg_ast_expr_t *expr = cg_extract_expr(cursor, ctx);
        if (expr != NULL) {
            stmt = cg_ast_stmt_new(CG_AST_STMT_EXPR, cursor, ctx);
            if (stmt != NULL) {
                stmt->as.expr = expr;
            } else {
                cg_frontend_ast_expr_free(expr);
            }
        }
    }

    cg_child_list_free(&children);
    return stmt;
}

static cg_ast_stmt_t *cg_extract_stmt(CXCursor cursor, cg_extract_ctx_t *ctx) {
    switch (cursor.kind) {
    case CXCursor_NullStmt:
        return cg_ast_stmt_new(CG_AST_STMT_EMPTY, cursor, ctx);
    case CXCursor_CompoundStmt:
        return cg_extract_block(cursor, ctx);
    case CXCursor_DeclStmt:
        return cg_extract_decl_stmt(cursor, ctx);
    case CXCursor_IfStmt:
        return cg_extract_if(cursor, ctx);
    case CXCursor_WhileStmt:
        return cg_extract_while(cursor, ctx);
    case CXCursor_DoStmt:
        /* The IR has no do-while node; keep it explicitly unknown. */
        return cg_stmt_unknown(cursor, ctx);
    case CXCursor_ForStmt:
        return cg_extract_for(cursor, ctx);
    case CXCursor_SwitchStmt:
        return cg_extract_switch(cursor, ctx);
    case CXCursor_ReturnStmt: {
        cg_child_list_t children = {0};
        if (!cg_collect_children(cursor, &children)) {
            ctx->oom = true;
            return NULL;
        }
        cg_ast_expr_t *value = NULL;
        if (children.count >= 1) {
            value = cg_extract_expr(children.items[0], ctx);
            if (value == NULL) {
                ctx->oom = true;
            }
        }
        cg_child_list_free(&children);
        cg_ast_stmt_t *stmt = cg_ast_stmt_new(CG_AST_STMT_RETURN, cursor, ctx);
        if (stmt == NULL) {
            cg_frontend_ast_expr_free(value);
            return NULL;
        }
        stmt->as.ret.value = value;
        return stmt;
    }
    case CXCursor_BreakStmt:
        return cg_ast_stmt_new(CG_AST_STMT_BREAK, cursor, ctx);
    case CXCursor_ContinueStmt:
        return cg_ast_stmt_new(CG_AST_STMT_CONTINUE, cursor, ctx);
    case CXCursor_GotoStmt:
        return cg_extract_goto(cursor, ctx);
    case CXCursor_LabelStmt:
        return cg_extract_label(cursor, ctx);
    default:
        if (cursor.kind >= CXCursor_FirstExpr && cursor.kind <= CXCursor_LastExpr) {
            return cg_extract_expr_stmt(cursor, ctx);
        }
        return cg_stmt_unknown(cursor, ctx);
    }
}

/* --- Function extraction --- */

static bool cg_append_function(cg_extract_ctx_t *ctx, cg_ast_function_t *function) {
    if (ctx->unit->function_count == ctx->function_cap) {
        size_t new_capacity = ctx->function_cap == 0 ? 8 : ctx->function_cap * 2;
        cg_ast_function_t **grown = (cg_ast_function_t **)realloc((void *)ctx->unit->functions,
                                                                  new_capacity * sizeof(*grown));
        if (grown == NULL) {
            ctx->oom = true;
            return false;
        }
        ctx->unit->functions = grown;
        ctx->function_cap = new_capacity;
    }
    ctx->unit->functions[ctx->unit->function_count] = function;
    ctx->unit->function_count++;
    return true;
}

static bool cg_collect_function_parts(CXCursor cursor, cg_ast_function_t *function,
                                      cg_ast_variable_t ***out_params, size_t *out_param_count,
                                      cg_extract_ctx_t *ctx) {
    *out_params = NULL;
    *out_param_count = 0;

    cg_child_list_t children = {0};
    if (!cg_collect_children(cursor, &children)) {
        ctx->oom = true;
        return false;
    }
    size_t param_count = 0;
    for (size_t idx = 0; idx < children.count; idx++) {
        if (children.items[idx].kind == CXCursor_ParmDecl) {
            param_count++;
        }
    }

    /* One slot is allocated even for parameterless functions so the fill
     * loop below never touches a NULL array. */
    size_t alloc_count = param_count > 0 ? param_count : 1;
    cg_ast_variable_t **params = (cg_ast_variable_t **)calloc(alloc_count, sizeof(*params));
    if (params == NULL) {
        ctx->oom = true;
        cg_child_list_free(&children);
        return false;
    }

    size_t filled_params = 0;
    for (size_t idx = 0; idx < children.count && !ctx->oom; idx++) {
        CXCursor child = children.items[idx];
        if (child.kind == CXCursor_ParmDecl) {
            params[filled_params] = cg_extract_variable(child, ctx);
            if (params[filled_params] == NULL) {
                ctx->oom = true;
                break;
            }
            filled_params++;
        } else if (child.kind == CXCursor_CompoundStmt && function->body == NULL) {
            function->body = cg_extract_stmt(child, ctx);
            if (function->body == NULL) {
                ctx->oom = true;
                break;
            }
        }
    }
    cg_child_list_free(&children);

    if (ctx->oom || filled_params != param_count) {
        for (size_t idx = 0; idx < filled_params; idx++) {
            cg_frontend_ast_variable_free(params[idx]);
        }
        free((void *)params);
        return false;
    }
    *out_params = params;
    *out_param_count = param_count;
    return true;
}

static bool cg_extract_function(CXCursor cursor, cg_extract_ctx_t *ctx) {
    cg_ast_function_t *function = (cg_ast_function_t *)calloc(1, sizeof(*function));
    if (function == NULL) {
        ctx->oom = true;
        return false;
    }
    CXString name = clang_getCursorSpelling(cursor);
    function->name =
        cg_frontend_dup_cstr(clang_getCString(name) != NULL ? clang_getCString(name) : "");
    clang_disposeString(name);
    function->type = cg_extract_type(clang_getCursorType(cursor), ctx);
    if (function->name == NULL || function->type == NULL ||
        !cg_extract_bool_span(cursor, ctx, &function->span)) {
        ctx->oom = true;
        cg_frontend_ast_function_free(function);
        return false;
    }

    cg_ast_variable_t **params = NULL;
    size_t param_count = 0;
    if (!cg_collect_function_parts(cursor, function, &params, &param_count, ctx)) {
        cg_frontend_ast_function_free(function);
        return false;
    }

    function->params = params;
    function->param_count = param_count;
    if (!cg_append_function(ctx, function)) {
        cg_frontend_ast_function_free(function);
        return false;
    }
    return true;
}

static bool cg_append_global(cg_extract_ctx_t *ctx, cg_ast_variable_t *variable) {
    if (ctx->unit->global_count == ctx->global_cap) {
        size_t new_capacity = ctx->global_cap == 0 ? 8 : ctx->global_cap * 2;
        cg_ast_variable_t **grown = (cg_ast_variable_t **)realloc((void *)ctx->unit->globals,
                                                                  new_capacity * sizeof(*grown));
        if (grown == NULL) {
            ctx->oom = true;
            return false;
        }
        ctx->unit->globals = grown;
        ctx->global_cap = new_capacity;
    }
    ctx->unit->globals[ctx->unit->global_count] = variable;
    ctx->unit->global_count++;
    return true;
}

static enum CXChildVisitResult cg_top_level_visitor(CXCursor cursor, CXCursor parent,
                                                    CXClientData client_data) {
    (void)parent;
    cg_extract_ctx_t *ctx = (cg_extract_ctx_t *)client_data;
    if (ctx->oom) {
        return CXChildVisit_Break;
    }
    if (cursor.kind != CXCursor_FunctionDecl && cursor.kind != CXCursor_VarDecl) {
        return CXChildVisit_Continue;
    }
    if (!cg_cursor_in_main_file(cursor, ctx->main_file)) {
        return CXChildVisit_Continue;
    }
    if (cursor.kind == CXCursor_FunctionDecl) {
        if (!cg_extract_function(cursor, ctx)) {
            ctx->oom = true;
            return CXChildVisit_Break;
        }
        return CXChildVisit_Continue;
    }
    /* File-scope variable: a global storage location. The initializer is
     * captured into the AST, but lowering does not model a global's initial
     * value — only in-function assignments carry values into the analysis. */
    cg_ast_variable_t *variable = cg_extract_variable(cursor, ctx);
    if (variable == NULL) {
        ctx->oom = true;
        return CXChildVisit_Break;
    }
    if (!cg_append_global(ctx, variable)) {
        cg_frontend_ast_variable_free(variable);
        ctx->oom = true;
        return CXChildVisit_Break;
    }
    return CXChildVisit_Continue;
}

bool cg_frontend_extract_functions(CXTranslationUnit cx_unit, CXFile main_file,
                                   cg_frontend_unit_t *unit) {
    if (cx_unit == NULL || unit == NULL) {
        return false;
    }
    cg_extract_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.unit = unit;
    ctx.cx_unit = cx_unit;
    ctx.main_file = main_file;

    CXCursor root_cursor = clang_getTranslationUnitCursor(cx_unit);
    (void)clang_visitChildren(root_cursor, cg_top_level_visitor, &ctx);
    return !ctx.oom;
}
