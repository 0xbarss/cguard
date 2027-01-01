#ifndef CGUARD_CONFIG_H
#define CGUARD_CONFIG_H

#include "cguard/contracts.h"

#include <stdbool.h>
#include <stddef.h>

/*
 * Project configuration: a validated configuration document describing
 * function contracts for functions the analysis cannot see — external library
 * functions in particular.
 *
 * The file format is a strict subset of TOML:
 *
 *  - `#` comments run to the end of their line (whole-line or trailing);
 *  - `[functions.NAME]` table headers open one function contract each (NAME
 *    is a bare key or a quoted string; the only supported table is
 *    `functions` — any other table is a clear error);
 *  - inside a table, `key = value` pairs, one per line, with the schema keys
 *    `return` (a string, "owned" or "borrowed") and `parameters` (an array of
 *    inline tables `{ index = <integer>, behavior = <string> }`, behavior
 *    "consume" or "borrow");
 *  - values are basic strings (the escapes \" and \\), non-negative
 *    integers, or the booleans true/false (the schema uses none of the
 *    booleans yet — a boolean where a string is expected is a type error);
 *  - arrays may span lines and carry a trailing comma; inline tables are
 *    single-line and carry no trailing comma; whitespace (newlines included)
 *    is allowed anywhere inside an array or an inline table.
 *
 * Validation is total: unknown tables and keys, duplicate function tables,
 * duplicate `return`/`parameters` keys, duplicate, missing, or negative
 * parameter indices, unknown behavior/return strings, and every syntax error
 * produce an issue carrying its line, column, and message. Any issue rejects
 * the whole document — a configuration is applied only when it parses and
 * validates completely, so a malformed file never half-applies. All issues
 * found are reported (parsing recovers at line and structure boundaries).
 *
 * The schema covers parameter behavior and return behavior; the wider final
 * schema (retention, mutation, nullability, error paths, analysis limits,
 * suppressions) grows with the analyses that consume them.
 *
 * All parsed data is owned; everything remains valid until
 * cg_config_free is called.
 */

/* One configuration issue: where the problem is and what it is. */
typedef struct cg_config_issue {
    /* 1-based line of the offending construct. */
    size_t line;
    /* 1-based column of the offending construct. */
    size_t column;
    /* Owned message describing the problem. */
    char *message;
} cg_config_issue_t;

/* One validated parameter entry of a function contract. */
typedef struct cg_config_parameter {
    size_t index;
    cg_contract_param_behavior_t behavior;
} cg_config_parameter_t;

/*
 * One validated `[functions.NAME]` entry. `parameters` holds the entries in
 * written order (duplicate indices are rejected), NULL when the function
 * declares none; `has_return` reports whether the function declares a return
 * behavior.
 */
typedef struct cg_config_function {
    /* Owned function name. */
    char *name;
    bool has_return;
    cg_contract_return_behavior_t return_behavior;
    cg_config_parameter_t *parameters;
    size_t parameter_count;
} cg_config_function_t;

/* A validated configuration document. A zeroed document is empty. */
typedef struct cg_config {
    cg_config_function_t *functions;
    size_t function_count;
} cg_config_t;

/*
 * Parses the configuration text `text`. On success returns an owned document
 * and writes no issues (*issues NULL, *issue_count 0 when the out-params are
 * non-NULL). On any syntax or validation issue returns NULL and writes the
 * owned issue list to *issues and *issue_count; the out-params may be NULL, in
 * which case a rejected document's issues are freed internally. NULL `text`
 * returns NULL without writing issues.
 */
cg_config_t *cg_config_parse_string(const char *text, cg_config_issue_t **issues,
                                    size_t *issue_count);

/*
 * Reads the file at `path` and parses it as a configuration document. A read
 * failure reports one issue ("cannot read file '<path>'"). Same result and
 * issue contract as cg_config_parse_string.
 */
cg_config_t *cg_config_parse_file(const char *path, cg_config_issue_t **issues,
                                  size_t *issue_count);

/*
 * Builds a contract registry from the validated document: every
 * `[functions.NAME]` entry becomes a user contract in document order. The
 * name and parameter entries are deep-copied, so the document may be freed
 * independently of the registry. Returns an owned registry (empty for a
 * document with no function entries), or NULL when `config` is NULL or
 * memory allocation fails.
 */
cg_contract_registry_t *cg_contract_registry_from_config(const cg_config_t *config);

/* Releases document-owned storage; a NULL document is ignored. */
void cg_config_free(cg_config_t *config);

/* Releases an owned issue list; a NULL list with zero count is ignored. */
void cg_config_issues_free(cg_config_issue_t *issues, size_t issue_count);

#endif /* CGUARD_CONFIG_H */
