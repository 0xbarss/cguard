#ifndef CGUARD_IR_H
#define CGUARD_IR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Frontend-independent internal representation (IR).
 *
 * All IR nodes, types, and interned strings are owned by a cg_ir_module_t
 * and remain valid until cg_ir_module_free() is called. Builder functions
 * return NULL on invalid input (NULL required arguments or rejected values);
 * nodes returned by builders must not be freed by callers.
 */

typedef struct cg_ir_loc {
    const char *file;
    unsigned int line;
    unsigned int column;
} cg_ir_loc_t;

typedef struct cg_ir_span {
    cg_ir_loc_t begin;
    cg_ir_loc_t end;
} cg_ir_span_t;

/* --- Types --- */

typedef enum cg_ir_type_kind {
    CG_IR_TYPE_UNKNOWN = 0,
    CG_IR_TYPE_VOID,
    CG_IR_TYPE_BOOL,
    CG_IR_TYPE_INTEGER,
    CG_IR_TYPE_FLOAT,
    CG_IR_TYPE_POINTER,
    CG_IR_TYPE_ARRAY,
    CG_IR_TYPE_STRUCT,
    CG_IR_TYPE_UNION,
    CG_IR_TYPE_FUNCTION,
} cg_ir_type_kind_t;

#define CG_IR_ARRAY_LEN_UNKNOWN ((size_t)SIZE_MAX)

typedef struct cg_ir_type {
    cg_ir_type_kind_t kind;
    unsigned int width_bits;
    bool is_signed;
    const struct cg_ir_type *child;
    const struct cg_ir_type *const *params;
    size_t param_count;
    size_t array_length;
    struct cg_ir_field *fields;
    size_t field_count;
} cg_ir_type_t;

typedef struct cg_ir_field {
    const char *name;
    const cg_ir_type_t *type;
    size_t offset_bytes;
} cg_ir_field_t;

/* --- Operators --- */

typedef enum cg_ir_binop {
    CG_IR_BINOP_ADD = 0,
    CG_IR_BINOP_SUB,
    CG_IR_BINOP_MUL,
    CG_IR_BINOP_DIV,
    CG_IR_BINOP_MOD,
    CG_IR_BINOP_BIT_AND,
    CG_IR_BINOP_BIT_OR,
    CG_IR_BINOP_BIT_XOR,
    CG_IR_BINOP_SHL,
    CG_IR_BINOP_SHR,
    CG_IR_BINOP_EQ,
    CG_IR_BINOP_NE,
    CG_IR_BINOP_LT,
    CG_IR_BINOP_LE,
    CG_IR_BINOP_GT,
    CG_IR_BINOP_GE,
    CG_IR_BINOP_LOGICAL_AND,
    CG_IR_BINOP_LOGICAL_OR,
} cg_ir_binop_t;

typedef enum cg_ir_unop {
    CG_IR_UNOP_PLUS = 0,
    CG_IR_UNOP_MINUS,
    CG_IR_UNOP_BIT_NOT,
    CG_IR_UNOP_LOGICAL_NOT,
} cg_ir_unop_t;

/* --- Variables --- */

typedef struct cg_ir_expr cg_ir_expr_t;

typedef struct cg_ir_variable {
    const char *name;
    const cg_ir_type_t *type;
    cg_ir_expr_t *initializer;
    cg_ir_span_t span;
} cg_ir_variable_t;

/* --- Expressions --- */

typedef enum cg_ir_expr_kind {
    CG_IR_EXPR_UNKNOWN = 0,
    CG_IR_EXPR_CONST_INT,
    CG_IR_EXPR_CONST_FLOAT,
    CG_IR_EXPR_CONST_STRING,
    CG_IR_EXPR_CONST_NULL,
    CG_IR_EXPR_VAR_REF,
    CG_IR_EXPR_ADDR_OF,
    CG_IR_EXPR_DEREF,
    CG_IR_EXPR_FIELD,
    CG_IR_EXPR_INDEX,
    CG_IR_EXPR_CAST,
    CG_IR_EXPR_BINARY,
    CG_IR_EXPR_UNARY,
    CG_IR_EXPR_CALL,
    CG_IR_EXPR_FUNC_REF,
} cg_ir_expr_kind_t;

typedef struct cg_ir_expr {
    cg_ir_expr_kind_t kind;
    const cg_ir_type_t *type;
    cg_ir_span_t span;
    union {
        int64_t const_int;
        double const_float;
        const char *const_string;
        const cg_ir_variable_t *var;
        cg_ir_expr_t *operand;
        struct {
            cg_ir_expr_t *base;
            size_t field_index;
        } field;
        struct {
            cg_ir_expr_t *base;
            cg_ir_expr_t *index;
        } index;
        struct {
            const cg_ir_type_t *target;
            cg_ir_expr_t *operand;
        } cast;
        struct {
            cg_ir_binop_t op;
            cg_ir_expr_t *lhs;
            cg_ir_expr_t *rhs;
        } binary;
        struct {
            cg_ir_unop_t op;
            cg_ir_expr_t *operand;
        } unary;
        struct {
            cg_ir_expr_t *callee;
            cg_ir_expr_t **args;
            size_t arg_count;
        } call;
        struct {
            const char *func_name;
        } func_ref;
    } as;
} cg_ir_expr_t;

/* --- Statements --- */

typedef enum cg_ir_stmt_kind {
    CG_IR_STMT_EMPTY = 0,
    CG_IR_STMT_BLOCK,
    CG_IR_STMT_DECL,
    CG_IR_STMT_ASSIGN,
    CG_IR_STMT_EXPR,
    CG_IR_STMT_RETURN,
    CG_IR_STMT_IF,
    CG_IR_STMT_WHILE,
    CG_IR_STMT_FOR,
    CG_IR_STMT_BREAK,
    CG_IR_STMT_CONTINUE,
    CG_IR_STMT_SWITCH,
    CG_IR_STMT_GOTO,
    CG_IR_STMT_LABEL,
    CG_IR_STMT_UNKNOWN,
} cg_ir_stmt_kind_t;

typedef struct cg_ir_stmt cg_ir_stmt_t;

typedef struct cg_ir_case {
    cg_ir_expr_t *const *values;
    size_t value_count;
    cg_ir_stmt_t *stmt;
} cg_ir_case_t;

typedef struct cg_ir_stmt {
    cg_ir_stmt_kind_t kind;
    cg_ir_span_t span;
    union {
        struct {
            cg_ir_stmt_t **stmts;
            size_t count;
        } block;
        struct {
            const cg_ir_variable_t *variable;
        } decl;
        struct {
            cg_ir_expr_t *target;
            cg_ir_expr_t *value;
        } assign;
        struct {
            cg_ir_expr_t *expr;
        } expr_stmt;
        struct {
            cg_ir_expr_t *value;
        } ret;
        struct {
            cg_ir_expr_t *cond;
            cg_ir_stmt_t *then_branch;
            cg_ir_stmt_t *else_branch;
        } if_stmt;
        struct {
            cg_ir_expr_t *cond;
            cg_ir_stmt_t *body;
        } while_stmt;
        struct {
            cg_ir_stmt_t *init;
            cg_ir_expr_t *cond;
            cg_ir_stmt_t *step;
            cg_ir_stmt_t *body;
        } for_stmt;
        struct {
            cg_ir_expr_t *cond;
            cg_ir_case_t *cases;
            size_t case_count;
        } switch_stmt;
        struct {
            const char *label;
        } goto_stmt;
        struct {
            const char *label;
        } label_stmt;
    } as;
} cg_ir_stmt_t;

/* --- Functions --- */

typedef struct cg_ir_function {
    const char *name;
    const cg_ir_type_t *type;
    cg_ir_variable_t **params;
    size_t param_count;
    cg_ir_variable_t **locals;
    size_t local_count;
    cg_ir_stmt_t *body;
    bool is_definition;
    cg_ir_span_t span;
} cg_ir_function_t;

/* --- Module --- */

typedef struct cg_ir_module cg_ir_module_t;

cg_ir_module_t *cg_ir_module_new(void);
void cg_ir_module_free(cg_ir_module_t *module);
const char *cg_ir_module_intern_str(cg_ir_module_t *module, const char *str);
size_t cg_ir_module_function_count(const cg_ir_module_t *module);
cg_ir_function_t *cg_ir_module_function_at(const cg_ir_module_t *module, size_t index);

/*
 * File-scope (global) variables. A global is a `cg_ir_variable_t` owned by the
 * module's variables pool; the module additionally records it in its globals
 * list in insertion order. Globals are the storage locations names outside
 * any function body resolve to; function bodies reference them through
 * ordinary variable references.
 */
bool cg_ir_module_add_global(cg_ir_module_t *module, cg_ir_variable_t *variable);
size_t cg_ir_module_global_count(const cg_ir_module_t *module);
const cg_ir_variable_t *cg_ir_module_global_at(const cg_ir_module_t *module, size_t index);

/* --- Type constructors --- */

const cg_ir_type_t *cg_ir_type_unknown(cg_ir_module_t *module);
const cg_ir_type_t *cg_ir_type_void(cg_ir_module_t *module);
const cg_ir_type_t *cg_ir_type_bool(cg_ir_module_t *module);
const cg_ir_type_t *cg_ir_type_integer(cg_ir_module_t *module, unsigned int width_bits,
                                       bool is_signed);
const cg_ir_type_t *cg_ir_type_float(cg_ir_module_t *module, unsigned int width_bits);
const cg_ir_type_t *cg_ir_type_pointer(cg_ir_module_t *module, const cg_ir_type_t *pointee);
const cg_ir_type_t *cg_ir_type_array(cg_ir_module_t *module, const cg_ir_type_t *element,
                                     size_t length);
const cg_ir_type_t *cg_ir_type_composite(cg_ir_module_t *module, cg_ir_type_kind_t kind,
                                         const cg_ir_field_t *fields, size_t field_count);
const cg_ir_type_t *cg_ir_type_function(cg_ir_module_t *module, const cg_ir_type_t *return_type,
                                        const cg_ir_type_t *const *param_types, size_t param_count);

/* --- Expression constructors --- */

cg_ir_expr_t *cg_ir_expr_const_int(cg_ir_module_t *module, int64_t value, const cg_ir_type_t *type,
                                   cg_ir_span_t span);
cg_ir_expr_t *cg_ir_expr_const_float(cg_ir_module_t *module, double value, const cg_ir_type_t *type,
                                     cg_ir_span_t span);
cg_ir_expr_t *cg_ir_expr_const_string(cg_ir_module_t *module, const char *value,
                                      const cg_ir_type_t *type, cg_ir_span_t span);
cg_ir_expr_t *cg_ir_expr_const_null(cg_ir_module_t *module, const cg_ir_type_t *type,
                                    cg_ir_span_t span);
cg_ir_expr_t *cg_ir_expr_var_ref(cg_ir_module_t *module, const cg_ir_variable_t *var,
                                 cg_ir_span_t span);
cg_ir_expr_t *cg_ir_expr_addr_of(cg_ir_module_t *module, cg_ir_expr_t *operand, cg_ir_span_t span);
cg_ir_expr_t *cg_ir_expr_deref(cg_ir_module_t *module, cg_ir_expr_t *operand, cg_ir_span_t span);
cg_ir_expr_t *cg_ir_expr_field(cg_ir_module_t *module, cg_ir_expr_t *base, size_t field_index,
                               cg_ir_span_t span);
cg_ir_expr_t *cg_ir_expr_index(cg_ir_module_t *module, cg_ir_expr_t *base, cg_ir_expr_t *index,
                               cg_ir_span_t span);
cg_ir_expr_t *cg_ir_expr_cast(cg_ir_module_t *module, const cg_ir_type_t *target,
                              cg_ir_expr_t *operand, cg_ir_span_t span);
cg_ir_expr_t *cg_ir_expr_binary(cg_ir_module_t *module, cg_ir_binop_t binop, cg_ir_expr_t *lhs,
                                cg_ir_expr_t *rhs, cg_ir_span_t span);
cg_ir_expr_t *cg_ir_expr_unary(cg_ir_module_t *module, cg_ir_unop_t unop, cg_ir_expr_t *operand,
                               cg_ir_span_t span);
cg_ir_expr_t *cg_ir_expr_call(cg_ir_module_t *module, cg_ir_expr_t *callee,
                              cg_ir_expr_t *const *args, size_t arg_count, cg_ir_span_t span);
/*
 * Reference to a function by name. `type` may be NULL, in which case the
 * reference is typed as unknown (e.g., calls to functions declared outside
 * the translated module).
 */
cg_ir_expr_t *cg_ir_expr_func_ref(cg_ir_module_t *module, const char *name,
                                  const cg_ir_type_t *type, cg_ir_span_t span);
cg_ir_expr_t *cg_ir_expr_unknown(cg_ir_module_t *module, cg_ir_span_t span);

/* --- Variable constructors --- */

cg_ir_variable_t *cg_ir_variable_new(cg_ir_module_t *module, const char *name,
                                     const cg_ir_type_t *type, cg_ir_span_t span);
bool cg_ir_variable_set_initializer(cg_ir_variable_t *var, cg_ir_expr_t *initializer);

/* --- Statement constructors --- */

cg_ir_stmt_t *cg_ir_stmt_empty(cg_ir_module_t *module, cg_ir_span_t span);
cg_ir_stmt_t *cg_ir_stmt_block(cg_ir_module_t *module, cg_ir_stmt_t *const *stmts, size_t count,
                               cg_ir_span_t span);
cg_ir_stmt_t *cg_ir_stmt_decl(cg_ir_module_t *module, const cg_ir_variable_t *variable,
                              cg_ir_span_t span);
cg_ir_stmt_t *cg_ir_stmt_assign(cg_ir_module_t *module, cg_ir_expr_t *target, cg_ir_expr_t *value,
                                cg_ir_span_t span);
cg_ir_stmt_t *cg_ir_stmt_expr(cg_ir_module_t *module, cg_ir_expr_t *expr, cg_ir_span_t span);
cg_ir_stmt_t *cg_ir_stmt_return(cg_ir_module_t *module, cg_ir_expr_t *value, cg_ir_span_t span);
cg_ir_stmt_t *cg_ir_stmt_if(cg_ir_module_t *module, cg_ir_expr_t *cond, cg_ir_stmt_t *then_branch,
                            cg_ir_stmt_t *else_branch, cg_ir_span_t span);
cg_ir_stmt_t *cg_ir_stmt_while(cg_ir_module_t *module, cg_ir_expr_t *cond, cg_ir_stmt_t *body,
                               cg_ir_span_t span);
/*
 * The loop step is a statement (typically an assignment or expression
 * statement) so that mutating step forms such as `++idx` and `idx += 1`
 * translate faithfully instead of degrading to unknown nodes.
 */
cg_ir_stmt_t *cg_ir_stmt_for(cg_ir_module_t *module, cg_ir_stmt_t *init, cg_ir_expr_t *cond,
                             cg_ir_stmt_t *step, cg_ir_stmt_t *body, cg_ir_span_t span);
cg_ir_stmt_t *cg_ir_stmt_break(cg_ir_module_t *module, cg_ir_span_t span);
cg_ir_stmt_t *cg_ir_stmt_continue(cg_ir_module_t *module, cg_ir_span_t span);
cg_ir_stmt_t *cg_ir_stmt_switch(cg_ir_module_t *module, cg_ir_expr_t *cond,
                                const cg_ir_case_t *cases, size_t case_count, cg_ir_span_t span);
cg_ir_stmt_t *cg_ir_stmt_goto(cg_ir_module_t *module, const char *label, cg_ir_span_t span);
cg_ir_stmt_t *cg_ir_stmt_label(cg_ir_module_t *module, const char *label, cg_ir_span_t span);
cg_ir_stmt_t *cg_ir_stmt_unknown(cg_ir_module_t *module, cg_ir_span_t span);

/* --- Function constructors --- */

cg_ir_function_t *cg_ir_function_new(cg_ir_module_t *module, const char *name,
                                     const cg_ir_type_t *type, cg_ir_span_t span);
bool cg_ir_function_add_param(cg_ir_function_t *function, cg_ir_variable_t *param);
bool cg_ir_function_add_local(cg_ir_function_t *function, cg_ir_variable_t *local);
bool cg_ir_function_set_body(cg_ir_function_t *function, cg_ir_stmt_t *body);

#endif /* CGUARD_IR_H */