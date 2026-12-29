#ifndef CGUARD_FRONTEND_AST_H
#define CGUARD_FRONTEND_AST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Frontend-owned abstract syntax tree produced by the libclang adapter.
 *
 * The AST is a faithful, frontend-specific mirror of the supported C
 * constructs. It is deliberately separate from the core IR (cguard/ir.h):
 * the lowering layer (cg_frontend_lower_unit) translates it into module-owned
 * IR so that no analysis code ever touches libclang-specific structures.
 *
 * All AST nodes are owned by the cg_frontend_unit_t that contains them and
 * remain valid until cg_frontend_unit_free() is called.
 */

typedef struct cg_source_loc {
    char *file;
    unsigned int line;
    unsigned int column;
} cg_source_loc_t;

typedef struct cg_ast_span {
    cg_source_loc_t begin;
    cg_source_loc_t end;
} cg_ast_span_t;

#define CG_AST_ARRAY_LEN_UNKNOWN ((size_t)SIZE_MAX)

/* --- Types --- */

typedef enum cg_ast_type_kind {
    CG_AST_TYPE_UNKNOWN = 0,
    CG_AST_TYPE_VOID,
    CG_AST_TYPE_BOOL,
    CG_AST_TYPE_INTEGER,
    CG_AST_TYPE_FLOAT,
    CG_AST_TYPE_POINTER,
    CG_AST_TYPE_ARRAY,
    CG_AST_TYPE_STRUCT,
    CG_AST_TYPE_UNION,
    CG_AST_TYPE_FUNCTION,
} cg_ast_type_kind_t;

typedef struct cg_ast_type cg_ast_type_t;

typedef struct cg_ast_field {
    char *name;
    cg_ast_type_t *type;
    size_t offset_bytes;
} cg_ast_field_t;

struct cg_ast_type {
    cg_ast_type_kind_t kind;
    unsigned int width_bits;
    bool is_signed;
    cg_ast_type_t *child;
    cg_ast_type_t **params;
    size_t param_count;
    cg_ast_field_t *fields;
    size_t field_count;
    size_t array_length;
};

/* --- Operators --- */

typedef enum cg_ast_binop {
    CG_AST_BINOP_ADD = 0,
    CG_AST_BINOP_SUB,
    CG_AST_BINOP_MUL,
    CG_AST_BINOP_DIV,
    CG_AST_BINOP_MOD,
    CG_AST_BINOP_BIT_AND,
    CG_AST_BINOP_BIT_OR,
    CG_AST_BINOP_BIT_XOR,
    CG_AST_BINOP_SHL,
    CG_AST_BINOP_SHR,
    CG_AST_BINOP_EQ,
    CG_AST_BINOP_NE,
    CG_AST_BINOP_LT,
    CG_AST_BINOP_LE,
    CG_AST_BINOP_GT,
    CG_AST_BINOP_GE,
    CG_AST_BINOP_LOGICAL_AND,
    CG_AST_BINOP_LOGICAL_OR,
} cg_ast_binop_t;

typedef enum cg_ast_unop {
    CG_AST_UNOP_PLUS = 0,
    CG_AST_UNOP_MINUS,
    CG_AST_UNOP_BIT_NOT,
    CG_AST_UNOP_LOGICAL_NOT,
} cg_ast_unop_t;

/* --- Expressions --- */

typedef struct cg_ast_expr cg_ast_expr_t;

typedef enum cg_ast_expr_kind {
    CG_AST_EXPR_UNKNOWN = 0,
    CG_AST_EXPR_CONST_INT,
    CG_AST_EXPR_CONST_FLOAT,
    CG_AST_EXPR_CONST_STRING,
    CG_AST_EXPR_VAR_REF,
    CG_AST_EXPR_ADDR_OF,
    CG_AST_EXPR_DEREF,
    CG_AST_EXPR_FIELD,
    CG_AST_EXPR_INDEX,
    CG_AST_EXPR_CAST,
    CG_AST_EXPR_BINARY,
    CG_AST_EXPR_UNARY,
    CG_AST_EXPR_CALL,
} cg_ast_expr_kind_t;

struct cg_ast_expr {
    cg_ast_expr_kind_t kind;
    /*
     * Static type, populated only where the frontend knows it directly:
     * constant literals and cast targets. Other kinds derive their type
     * during lowering from the operands and declarations.
     */
    cg_ast_type_t *type;
    cg_ast_span_t span;
    union {
        int64_t const_int;
        double const_float;
        char *const_string;
        struct {
            char *name;
            bool is_function;
        } var_ref;
        cg_ast_expr_t *operand;
        struct {
            cg_ast_expr_t *base;
            char *field_name;
        } field;
        struct {
            cg_ast_expr_t *base;
            cg_ast_expr_t *index;
        } index;
        struct {
            cg_ast_type_t *target;
            cg_ast_expr_t *operand;
        } cast;
        struct {
            cg_ast_binop_t op;
            cg_ast_expr_t *lhs;
            cg_ast_expr_t *rhs;
        } binary;
        struct {
            cg_ast_unop_t op;
            cg_ast_expr_t *operand;
        } unary;
        struct {
            cg_ast_expr_t *callee;
            cg_ast_expr_t **args;
            size_t arg_count;
        } call;
    } as;
};

/* --- Statements --- */

typedef struct cg_ast_stmt cg_ast_stmt_t;

typedef enum cg_ast_stmt_kind {
    CG_AST_STMT_UNKNOWN = 0,
    CG_AST_STMT_EMPTY,
    CG_AST_STMT_BLOCK,
    CG_AST_STMT_DECL,
    CG_AST_STMT_ASSIGN,
    CG_AST_STMT_EXPR,
    CG_AST_STMT_RETURN,
    CG_AST_STMT_IF,
    CG_AST_STMT_WHILE,
    CG_AST_STMT_FOR,
    CG_AST_STMT_BREAK,
    CG_AST_STMT_CONTINUE,
    CG_AST_STMT_SWITCH,
    CG_AST_STMT_GOTO,
    CG_AST_STMT_LABEL,
} cg_ast_stmt_kind_t;

typedef struct cg_ast_variable {
    char *name;
    cg_ast_type_t *type;
    cg_ast_expr_t *initializer;
    cg_ast_span_t span;
} cg_ast_variable_t;

/*
 * One switch case: the (possibly merged, for fall-through labels) set of
 * constant values and the statement list executed for this case.
 */
typedef struct cg_ast_case {
    cg_ast_expr_t **values;
    size_t value_count;
    cg_ast_stmt_t **stmts;
    size_t stmt_count;
} cg_ast_case_t;

struct cg_ast_stmt {
    cg_ast_stmt_kind_t kind;
    cg_ast_span_t span;
    union {
        struct {
            cg_ast_stmt_t **stmts;
            size_t count;
        } block;
        cg_ast_variable_t *variable;
        struct {
            cg_ast_expr_t *target;
            cg_ast_expr_t *value;
        } assign;
        cg_ast_expr_t *expr;
        struct {
            cg_ast_expr_t *value;
        } ret;
        struct {
            cg_ast_expr_t *cond;
            cg_ast_stmt_t *then_branch;
            cg_ast_stmt_t *else_branch;
        } if_stmt;
        struct {
            cg_ast_expr_t *cond;
            cg_ast_stmt_t *body;
        } while_stmt;
        struct {
            cg_ast_stmt_t *init;
            cg_ast_expr_t *cond;
            /*
             * The step is a statement (assignment or expression statement) so
             * mutating forms such as `++idx` and `idx += 1` survive extraction.
             */
            cg_ast_stmt_t *step;
            cg_ast_stmt_t *body;
        } for_stmt;
        struct {
            cg_ast_expr_t *cond;
            cg_ast_case_t *cases;
            size_t case_count;
        } switch_stmt;
        struct {
            char *label;
            /* Labeled statement for CG_AST_STMT_LABEL; NULL for CG_AST_STMT_GOTO. */
            cg_ast_stmt_t *body;
        } label;
    } as;
};

/* --- Functions --- */

typedef struct cg_ast_function {
    char *name;
    cg_ast_type_t *type;
    cg_ast_variable_t **params;
    size_t param_count;
    cg_ast_stmt_t *body;
    cg_ast_span_t span;
} cg_ast_function_t;

#endif /* CGUARD_FRONTEND_AST_H */
