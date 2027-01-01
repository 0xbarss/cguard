#include "cguard/config.h"

#include "cguard/contracts.h"

#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * The configuration parser: a strict TOML-subset reader producing validated
 * function contracts. Parsing builds a small raw-value tree per key-value
 * pair (strings, integers, booleans, arrays, inline tables); the schema layer
 * interprets the tree for the two schema keys (`return`, `parameters`) and
 * rejects everything the contract schema does not describe. Every syntax or
 * validation problem becomes an issue with its line and column; the document
 * is applied only when parsing finishes with no issues at all.
 *
 * Recovery invariants: the literal and key parsers never move past the
 * offending token; every composite parser skips to the next line boundary at
 * its own recovery points, so one malformed construct does not hide the
 * others and the cursor always lands somewhere the document loop can
 * continue from.
 */

/* Sentinel for "no table open" in the parse state. */
#define CG_CFG_NO_FUNCTION ((size_t)-1)

/* Bits of the per-function schema-key seen mask. */
#define CG_CFG_KEY_SEEN_RETURN ((unsigned char)1)
#define CG_CFG_KEY_SEEN_PARAMETERS ((unsigned char)2)

/* --- Raw value tree (parse-internal) --- */

typedef enum cg_cfg_raw_kind {
    CG_CFG_RAW_STRING = 0,
    CG_CFG_RAW_INTEGER,
    CG_CFG_RAW_BOOLEAN,
    CG_CFG_RAW_ARRAY,
    CG_CFG_RAW_TABLE,
} cg_cfg_raw_kind_t;

typedef struct cg_cfg_raw_value {
    cg_cfg_raw_kind_t kind;
    /* Position of the value's opening token (issue reporting). */
    size_t line;
    size_t column;
    /* STRING: the decoded, owned string content. */
    char *string;
    /* INTEGER: the decoded value (the schema rejects negative indices). */
    long long integer;
    /* BOOLEAN: the parsed boolean. */
    bool boolean;
    /* ARRAY: the element values in written order. */
    struct cg_cfg_raw_value **items;
    size_t item_count;
    size_t item_capacity;
    /* TABLE: the keys in written order with their values. */
    char **keys;
    struct cg_cfg_raw_value **values;
    size_t key_count;
    size_t key_capacity;
} cg_cfg_raw_value_t;

static void cfg_raw_free(cg_cfg_raw_value_t *value) {
    if (value == NULL) {
        return;
    }
    free(value->string);
    for (size_t idx = 0; idx < value->item_count; idx++) {
        cfg_raw_free(value->items[idx]);
    }
    free((void *)value->items);
    for (size_t idx = 0; idx < value->key_count; idx++) {
        free(value->keys[idx]);
        cfg_raw_free(value->values[idx]);
    }
    free((void *)value->keys);
    free((void *)value->values);
    free(value);
}

/* --- Parser state --- */

typedef struct cg_config_parse {
    const char *text;
    size_t pos;
    size_t line; /* 1-based position of the cursor. */
    size_t column;
    cg_config_t *config;
    /* Parallel growth capacities of the config's function list and of every
     * function's parameter list (the public structs carry no capacities). */
    size_t function_capacity;
    size_t *param_capacity;
    cg_config_issue_t *issues;
    size_t issue_count;
    size_t issue_capacity;
    bool oom;
    /* The function contract the current table opened, or CG_CFG_NO_FUNCTION
     * outside one; the parallel entry records which schema keys were seen. */
    size_t current;
    unsigned char *key_seen;
} cg_config_parse_t;

static bool cfg_at_end(const cg_config_parse_t *parse) {
    return parse->text[parse->pos] == '\0';
}

static char cfg_peek(const cg_config_parse_t *parse) {
    return parse->text[parse->pos];
}

static void cfg_advance(cg_config_parse_t *parse) {
    if (parse->text[parse->pos] == '\n') {
        parse->line++;
        parse->column = 1;
    } else {
        parse->column++;
    }
    parse->pos++;
}

/* Records one issue with an owned message; returns false when the issue list
 * or the message could not be allocated (the parse aborts on out-of-memory). */
static bool cfg_issue_v(cg_config_parse_t *parse, size_t line, size_t column, const char *format,
                        va_list args) {
    va_list copy;
    va_copy(copy, args);
    int length = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    if (length < 0) {
        parse->oom = true;
        return false;
    }
    char *message = (char *)malloc((size_t)length + 1);
    if (message == NULL) {
        parse->oom = true;
        return false;
    }
    (void)vsnprintf(message, (size_t)length + 1, format, args);
    if (parse->issue_count == parse->issue_capacity) {
        size_t capacity = parse->issue_capacity == 0 ? 4 : parse->issue_capacity * 2;
        cg_config_issue_t *grown =
            (cg_config_issue_t *)realloc(parse->issues, capacity * sizeof(*grown));
        if (grown == NULL) {
            free(message);
            parse->oom = true;
            return false;
        }
        parse->issues = grown;
        parse->issue_capacity = capacity;
    }
    cg_config_issue_t *issue = &parse->issues[parse->issue_count++];
    issue->line = line;
    issue->column = column;
    issue->message = message;
    return true;
}

static bool cfg_issue(cg_config_parse_t *parse, size_t line, size_t column, const char *format,
                      ...) {
    va_list args;
    va_start(args, format);
    bool recorded = cfg_issue_v(parse, line, column, format, args);
    va_end(args);
    return recorded;
}

static bool cfg_issue_current(cg_config_parse_t *parse, const char *format, ...) {
    va_list args;
    va_start(args, format);
    bool recorded = cfg_issue_v(parse, parse->line, parse->column, format, args);
    va_end(args);
    return recorded;
}

/* Skips spaces, tabs, and carriage returns (no newlines, no comments). */
static void cfg_skip_spaces(cg_config_parse_t *parse) {
    while (cfg_peek(parse) == ' ' || cfg_peek(parse) == '\t' || cfg_peek(parse) == '\r') {
        cfg_advance(parse);
    }
}

/* Skips whitespace (newlines included) and comments: everything between
 * syntactically significant tokens. */
static void cfg_skip_trivia(cg_config_parse_t *parse) {
    for (;;) {
        char character = cfg_peek(parse);
        if (character == ' ' || character == '\t' || character == '\r' || character == '\n') {
            cfg_advance(parse);
            continue;
        }
        if (character == '#') {
            while (!cfg_at_end(parse) && cfg_peek(parse) != '\n') {
                cfg_advance(parse);
            }
            continue;
        }
        return;
    }
}

/* Consumes the rest of the current line (error recovery boundary). */
static void cfg_skip_line(cg_config_parse_t *parse) {
    while (!cfg_at_end(parse) && cfg_peek(parse) != '\n') {
        cfg_advance(parse);
    }
    if (!cfg_at_end(parse)) {
        cfg_advance(parse);
    }
}

/* Consumes the line ending after a complete construct: spaces and comments
 * included, the newline (or the end of input) expected. Trailing content is
 * an issue and consumes the line. `construct` names the construct in the
 * issue message. */
static void cfg_require_line_end(cg_config_parse_t *parse, const char *construct) {
    for (;;) {
        cfg_skip_spaces(parse);
        if (cfg_peek(parse) == '#') {
            /* The comment stops at the line ending, which this function
             * consumes below. */
            while (!cfg_at_end(parse) && cfg_peek(parse) != '\n') {
                cfg_advance(parse);
            }
            continue;
        }
        break;
    }
    if (cfg_at_end(parse)) {
        return;
    }
    if (cfg_peek(parse) == '\n') {
        cfg_advance(parse);
        return;
    }
    (void)cfg_issue_current(parse, "unexpected content after %s", construct);
    cfg_skip_line(parse);
}

/* --- Literals --- */

static bool cfg_is_bare_key_char(char character) {
    return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
           (character >= '0' && character <= '9') || character == '_' || character == '-';
}

/*
 * Parses a basic string literal (the cursor at the opening quote) into an
 * owned buffer. The supported escapes are \" and \\; any other escape and an
 * unterminated literal (a newline or the end of input before the closing
 * quote) are issues. On failure records the issue and returns NULL with the
 * cursor at the offending token (the caller skips the line).
 */
static char *cfg_parse_string_literal(cg_config_parse_t *parse) {
    size_t start_line = parse->line;
    size_t start_column = parse->column;
    cfg_advance(parse); /* opening quote */
    size_t capacity = 16;
    size_t length = 0;
    char *buffer = (char *)malloc(capacity);
    if (buffer == NULL) {
        parse->oom = true;
        return NULL;
    }
    bool failed = false;
    for (;;) {
        char character = cfg_peek(parse);
        if (character == '\0' || character == '\n') {
            (void)cfg_issue(parse, start_line, start_column, "unterminated string");
            failed = true;
            break;
        }
        if (character == '"') {
            cfg_advance(parse);
            break;
        }
        if (character == '\\') {
            size_t escape_line = parse->line;
            size_t escape_column = parse->column;
            cfg_advance(parse); /* past the backslash */
            char escaped = cfg_peek(parse);
            if (escaped != '"' && escaped != '\\') {
                (void)cfg_issue(parse, escape_line, escape_column, "unsupported escape sequence");
                failed = true;
                break;
            }
            character = escaped;
            cfg_advance(parse); /* past the escaped character */
        } else {
            cfg_advance(parse); /* past the plain character */
        }
        if (length == capacity) {
            size_t grown_capacity = capacity * 2;
            char *grown = (char *)realloc(buffer, grown_capacity);
            if (grown == NULL) {
                parse->oom = true;
                failed = true;
                break;
            }
            buffer = grown;
            capacity = grown_capacity;
        }
        buffer[length++] = character;
    }
    if (failed) {
        free(buffer);
        return NULL;
    }
    buffer[length] = '\0';
    return buffer;
}

/*
 * Parses a bare or quoted key into an owned buffer. A bare key is one or more
 * key characters; a quoted key is a basic string (its literals' issues are
 * the string parser's). Returns NULL when the cursor is not at a key; the
 * cursor never moves on failure.
 */
static char *cfg_parse_key(cg_config_parse_t *parse) {
    if (cfg_peek(parse) == '"') {
        return cfg_parse_string_literal(parse);
    }
    size_t start = parse->pos;
    size_t length = 0;
    while (cfg_is_bare_key_char(cfg_peek(parse))) {
        length++;
        cfg_advance(parse);
    }
    if (length == 0) {
        return NULL;
    }
    char *key = (char *)malloc(length + 1);
    if (key == NULL) {
        parse->oom = true;
        return NULL;
    }
    memcpy(key, parse->text + start, length);
    key[length] = '\0';
    return key;
}

static bool cfg_parse_integer_literal(cg_config_parse_t *parse, long long *out) {
    size_t start_line = parse->line;
    size_t start_column = parse->column;
    bool negative = false;
    char character = cfg_peek(parse);
    if (character == '+' || character == '-') {
        negative = character == '-';
        cfg_advance(parse);
    }
    unsigned long long magnitude = 0;
    size_t digits = 0;
    while (cfg_peek(parse) >= '0' && cfg_peek(parse) <= '9') {
        unsigned digit = (unsigned)(cfg_peek(parse) - '0');
        if (magnitude > (ULLONG_MAX - digit) / 10) {
            (void)cfg_issue(parse, start_line, start_column, "integer out of range");
            return false;
        }
        magnitude = (magnitude * 10) + digit;
        digits++;
        cfg_advance(parse);
    }
    if (digits == 0) {
        (void)cfg_issue(parse, start_line, start_column, "malformed integer literal");
        return false;
    }
    if (negative) {
        if (magnitude > (unsigned long long)LLONG_MAX + 1ULL) {
            (void)cfg_issue(parse, start_line, start_column, "integer out of range");
            return false;
        }
        *out = -(long long)magnitude;
    } else {
        if (magnitude > (unsigned long long)LLONG_MAX) {
            (void)cfg_issue(parse, start_line, start_column, "integer out of range");
            return false;
        }
        *out = (long long)magnitude;
    }
    return true;
}

/* --- Raw values --- */

static cg_cfg_raw_value_t *cfg_raw_new(cg_cfg_raw_kind_t kind, size_t line, size_t column) {
    cg_cfg_raw_value_t *value = (cg_cfg_raw_value_t *)calloc(1, sizeof(*value));
    if (value == NULL) {
        return NULL;
    }
    value->kind = kind;
    value->line = line;
    value->column = column;
    return value;
}

static bool cfg_raw_push_item(cg_config_parse_t *parse, cg_cfg_raw_value_t *array,
                              cg_cfg_raw_value_t *item) {
    if (array->item_count == array->item_capacity) {
        size_t capacity = array->item_capacity == 0 ? 4 : array->item_capacity * 2;
        cg_cfg_raw_value_t **grown =
            (cg_cfg_raw_value_t **)realloc((void *)array->items, capacity * sizeof(*grown));
        if (grown == NULL) {
            parse->oom = true;
            return false;
        }
        array->items = grown;
        array->item_capacity = capacity;
    }
    array->items[array->item_count++] = item;
    return true;
}

static bool cfg_raw_push_key(cg_config_parse_t *parse, cg_cfg_raw_value_t *table, char *key,
                             cg_cfg_raw_value_t *value) {
    if (table->key_count == table->key_capacity) {
        size_t capacity = table->key_capacity == 0 ? 4 : table->key_capacity * 2;
        char **grown_keys = (char **)realloc((void *)table->keys, capacity * sizeof(*grown_keys));
        if (grown_keys == NULL) {
            parse->oom = true;
            return false;
        }
        table->keys = grown_keys;
        cg_cfg_raw_value_t **grown_values =
            (cg_cfg_raw_value_t **)realloc((void *)table->values, capacity * sizeof(*grown_values));
        if (grown_values == NULL) {
            parse->oom = true;
            return false;
        }
        table->values = grown_values;
        table->key_capacity = capacity;
    }
    table->keys[table->key_count] = key;
    table->values[table->key_count] = value;
    table->key_count++;
    return true;
}

/* True when the table already carries `key`. */
static bool cfg_raw_has_key(const cg_cfg_raw_value_t *table, const char *key) {
    for (size_t idx = 0; idx < table->key_count; idx++) {
        if (strcmp(table->keys[idx], key) == 0) {
            return true;
        }
    }
    return false;
}

static cg_cfg_raw_value_t *cfg_parse_value(cg_config_parse_t *parse);

/* Parses an array literal (the cursor at the opening bracket). Elements may
 * span lines and a trailing comma is allowed. On a syntax failure the array
 * reports failure (the caller rejects the document — the issues carry the
 * detail) after recovering at line boundaries. */
static cg_cfg_raw_value_t *cfg_parse_array(cg_config_parse_t *parse) {
    size_t start_line = parse->line;
    size_t start_column = parse->column;
    cfg_advance(parse); /* opening bracket */
    cg_cfg_raw_value_t *array = cfg_raw_new(CG_CFG_RAW_ARRAY, start_line, start_column);
    if (array == NULL) {
        parse->oom = true;
        return NULL;
    }
    bool failed = false;
    for (;;) {
        cfg_skip_trivia(parse);
        if (cfg_at_end(parse)) {
            (void)cfg_issue(parse, start_line, start_column, "unterminated array");
            failed = true;
            break;
        }
        char character = cfg_peek(parse);
        if (character == ']') {
            cfg_advance(parse);
            break;
        }
        cg_cfg_raw_value_t *item = cfg_parse_value(parse);
        if (item == NULL) {
            cfg_skip_line(parse);
            continue;
        }
        if (!cfg_raw_push_item(parse, array, item)) {
            cfg_raw_free(item);
            failed = true;
            break;
        }
        cfg_skip_trivia(parse);
        if (cfg_at_end(parse)) {
            (void)cfg_issue(parse, start_line, start_column, "unterminated array");
            failed = true;
            break;
        }
        character = cfg_peek(parse);
        if (character == ',') {
            cfg_advance(parse);
            continue;
        }
        if (character == ']') {
            cfg_advance(parse);
            break;
        }
        /* A missing separator: report it and resync at the next token (one
         * parsed-and-discarded value, or a single character when the token
         * is not a value at all), so the array still reaches its closer. */
        (void)cfg_issue_current(parse, "expected ',' or ']' in array");
        cg_cfg_raw_value_t *garbage = cfg_parse_value(parse);
        if (garbage != NULL) {
            cfg_raw_free(garbage);
        } else {
            cfg_advance(parse);
        }
    }
    if (failed) {
        cfg_raw_free(array);
        return NULL;
    }
    return array;
}

/* Parses one `key = value` pair of an inline table into the table; the
 * cursor sits after the opening brace's first entry position. On failure
 * recovers at the line boundary. */
static bool cfg_parse_inline_entry(cg_config_parse_t *parse, cg_cfg_raw_value_t *table) {
    char *key = cfg_parse_key(parse);
    if (key == NULL) {
        (void)cfg_issue_current(parse, "expected a key in inline table");
        cfg_skip_line(parse);
        return true;
    }
    cfg_skip_spaces(parse);
    if (cfg_peek(parse) != '=') {
        (void)cfg_issue_current(parse, "expected '=' after key '%s' in inline table", key);
        free(key);
        cfg_skip_line(parse);
        return true;
    }
    cfg_advance(parse);
    cfg_skip_spaces(parse);
    cg_cfg_raw_value_t *value = cfg_parse_value(parse);
    if (value == NULL) {
        free(key);
        cfg_skip_line(parse);
        return true;
    }
    if (cfg_raw_has_key(table, key)) {
        (void)cfg_issue_current(parse, "duplicate key '%s' in inline table", key);
        free(key);
        cfg_raw_free(value);
        cfg_skip_line(parse);
        return true;
    }
    if (!cfg_raw_push_key(parse, table, key, value)) {
        free(key);
        cfg_raw_free(value);
        return false;
    }
    return true;
}

/* Parses an inline table literal (the cursor at the opening brace). Inline
 * tables are single-line in the strict subset's spirit, but whitespace
 * (newlines included) inside them is accepted like inside arrays; a trailing
 * comma is rejected. On a syntax failure the table reports failure after
 * recovering at line boundaries. */
static cg_cfg_raw_value_t *cfg_parse_inline_table(cg_config_parse_t *parse) {
    size_t start_line = parse->line;
    size_t start_column = parse->column;
    cfg_advance(parse); /* opening brace */
    cg_cfg_raw_value_t *table = cfg_raw_new(CG_CFG_RAW_TABLE, start_line, start_column);
    if (table == NULL) {
        parse->oom = true;
        return NULL;
    }
    bool failed = false;
    bool after_comma = false;
    for (;;) {
        cfg_skip_trivia(parse);
        if (cfg_at_end(parse)) {
            (void)cfg_issue(parse, start_line, start_column, "unterminated inline table");
            failed = true;
            break;
        }
        char character = cfg_peek(parse);
        if (character == '}') {
            if (after_comma) {
                (void)cfg_issue_current(parse, "expected a key after ',' in inline table");
            }
            cfg_advance(parse);
            break;
        }
        if (!cfg_parse_inline_entry(parse, table)) {
            failed = true;
            break;
        }
        cfg_skip_trivia(parse);
        if (cfg_at_end(parse)) {
            (void)cfg_issue(parse, start_line, start_column, "unterminated inline table");
            failed = true;
            break;
        }
        character = cfg_peek(parse);
        after_comma = false;
        if (character == ',') {
            cfg_advance(parse);
            after_comma = true;
            continue;
        }
        if (character == '}') {
            cfg_advance(parse);
            break;
        }
        /* A missing separator: report it and resync at the next token (the
         * array's rule), so the table still reaches its closer. */
        (void)cfg_issue_current(parse, "expected ',' or '}' in inline table");
        cg_cfg_raw_value_t *garbage = cfg_parse_value(parse);
        if (garbage != NULL) {
            cfg_raw_free(garbage);
        } else {
            cfg_advance(parse);
        }
    }
    if (failed) {
        cfg_raw_free(table);
        return NULL;
    }
    return table;
}

/* Parses the `true`/`false` literal (the cursor at 't' or 'f', `is_true`
 * reports which); a mismatch — or a word longer than the literal — records
 * "expected a value" and returns NULL. */
static cg_cfg_raw_value_t *cfg_parse_boolean_value(cg_config_parse_t *parse, bool is_true,
                                                   size_t start_line, size_t start_column) {
    const char *word = is_true ? "true" : "false";
    size_t length = strlen(word);
    bool matches = strncmp(parse->text + parse->pos, word, length) == 0;
    if (matches && cfg_is_bare_key_char(parse->text[parse->pos + length])) {
        matches = false;
    }
    if (!matches) {
        (void)cfg_issue_current(parse, "expected a value");
        return NULL;
    }
    for (size_t idx = 0; idx < length; idx++) {
        cfg_advance(parse);
    }
    cg_cfg_raw_value_t *node = cfg_raw_new(CG_CFG_RAW_BOOLEAN, start_line, start_column);
    if (node == NULL) {
        parse->oom = true;
        return NULL;
    }
    node->boolean = is_true;
    return node;
}

/* Parses a value (the cursor at its opening token): a basic string, an
 * integer, a boolean, an array, or an inline table. Records the syntax issue
 * and returns NULL on failure (the cursor stays at the offending token; the
 * caller skips the line). */
static cg_cfg_raw_value_t *cfg_parse_value(cg_config_parse_t *parse) {
    size_t start_line = parse->line;
    size_t start_column = parse->column;
    char character = cfg_peek(parse);
    if (character == '"') {
        char *content = cfg_parse_string_literal(parse);
        if (content == NULL) {
            return NULL;
        }
        cg_cfg_raw_value_t *node = cfg_raw_new(CG_CFG_RAW_STRING, start_line, start_column);
        if (node == NULL) {
            parse->oom = true;
            free(content);
            return NULL;
        }
        node->string = content;
        return node;
    }
    if (character == '{') {
        return cfg_parse_inline_table(parse);
    }
    if (character == '[') {
        return cfg_parse_array(parse);
    }
    if ((character >= '0' && character <= '9') || character == '+' || character == '-') {
        long long integer = 0;
        if (!cfg_parse_integer_literal(parse, &integer)) {
            return NULL;
        }
        cg_cfg_raw_value_t *node = cfg_raw_new(CG_CFG_RAW_INTEGER, start_line, start_column);
        if (node == NULL) {
            parse->oom = true;
            return NULL;
        }
        node->integer = integer;
        return node;
    }
    if (character == 't' || character == 'f') {
        return cfg_parse_boolean_value(parse, character == 't', start_line, start_column);
    }
    (void)cfg_issue_current(parse, "expected a value");
    return NULL;
}

/* --- Schema layer --- */

/* Appends one parameter entry to the function contract (written order);
 * returns false on allocation failure. */
static bool cfg_function_push_parameter(cg_config_parse_t *parse, size_t function_index,
                                        cg_config_parameter_t parameter) {
    cg_config_function_t *function = &parse->config->functions[function_index];
    if (function->parameter_count == parse->param_capacity[function_index]) {
        size_t capacity = parse->param_capacity[function_index] == 0
                              ? 4
                              : parse->param_capacity[function_index] * 2;
        cg_config_parameter_t *grown =
            (cg_config_parameter_t *)realloc(function->parameters, capacity * sizeof(*grown));
        if (grown == NULL) {
            parse->oom = true;
            return false;
        }
        function->parameters = grown;
        parse->param_capacity[function_index] = capacity;
    }
    function->parameters[function->parameter_count++] = parameter;
    return true;
}

/* True when the function contract already declares `index`. */
static bool cfg_function_has_index(const cg_config_function_t *function, size_t index) {
    for (size_t idx = 0; idx < function->parameter_count; idx++) {
        if (function->parameters[idx].index == index) {
            return true;
        }
    }
    return false;
}

/* Applies one parameter entry (an inline table with `index` and `behavior`)
 * to the function contract at `function_index`. */
static bool cfg_apply_parameter_entry(cg_config_parse_t *parse, size_t function_index,
                                      const cg_cfg_raw_value_t *entry) {
    if (entry->kind != CG_CFG_RAW_TABLE) {
        (void)cfg_issue(parse, entry->line, entry->column,
                        "parameter entry must be an inline table");
        return false;
    }
    bool has_index = false;
    bool has_behavior = false;
    size_t index = 0;
    cg_contract_param_behavior_t behavior = CG_CONTRACT_PARAM_CONSUME;
    for (size_t idx = 0; idx < entry->key_count; idx++) {
        const cg_cfg_raw_value_t *value = entry->values[idx];
        if (strcmp(entry->keys[idx], "index") == 0) {
            if (value->kind != CG_CFG_RAW_INTEGER) {
                (void)cfg_issue(parse, value->line, value->column,
                                "'index' expects an integer value");
                return false;
            }
            if (value->integer < 0) {
                (void)cfg_issue(parse, value->line, value->column,
                                "parameter index must not be negative");
                return false;
            }
            index = (size_t)value->integer;
            has_index = true;
            continue;
        }
        if (strcmp(entry->keys[idx], "behavior") == 0) {
            if (value->kind != CG_CFG_RAW_STRING) {
                (void)cfg_issue(parse, value->line, value->column,
                                "'behavior' expects a string value");
                return false;
            }
            if (strcmp(value->string, "consume") == 0) {
                behavior = CG_CONTRACT_PARAM_CONSUME;
            } else if (strcmp(value->string, "borrow") == 0) {
                behavior = CG_CONTRACT_PARAM_BORROW;
            } else {
                (void)cfg_issue(parse, value->line, value->column,
                                "unknown parameter behavior '%s' (expected \"consume\" or "
                                "\"borrow\")",
                                value->string);
                return false;
            }
            has_behavior = true;
            continue;
        }
        (void)cfg_issue(parse, entry->line, entry->column, "unknown key '%s' in parameter entry",
                        entry->keys[idx]);
        return false;
    }
    if (!has_index) {
        (void)cfg_issue(parse, entry->line, entry->column, "parameter entry is missing 'index'");
        return false;
    }
    if (!has_behavior) {
        (void)cfg_issue(parse, entry->line, entry->column, "parameter entry is missing 'behavior'");
        return false;
    }
    if (cfg_function_has_index(&parse->config->functions[function_index], index)) {
        (void)cfg_issue(parse, entry->line, entry->column, "duplicate parameter index %zu", index);
        return false;
    }
    cg_config_parameter_t parameter = {index, behavior};
    return cfg_function_push_parameter(parse, function_index, parameter);
}

/* Applies the `parameters` value (an array of parameter entries) to the
 * function contract at `function_index`. */
static bool cfg_apply_parameters(cg_config_parse_t *parse, size_t function_index,
                                 const cg_cfg_raw_value_t *value) {
    if (value->kind != CG_CFG_RAW_ARRAY) {
        (void)cfg_issue(parse, value->line, value->column,
                        "'parameters' expects an array of inline tables");
        return false;
    }
    for (size_t idx = 0; idx < value->item_count; idx++) {
        if (!cfg_apply_parameter_entry(parse, function_index, value->items[idx])) {
            return false;
        }
    }
    return true;
}

/* Applies the `return` value to the function contract at `function_index`. */
static bool cfg_apply_return(cg_config_parse_t *parse, size_t function_index,
                             const cg_cfg_raw_value_t *value) {
    cg_config_function_t *function = &parse->config->functions[function_index];
    if (value->kind != CG_CFG_RAW_STRING) {
        (void)cfg_issue(parse, value->line, value->column, "'return' expects a string value");
        return false;
    }
    if (strcmp(value->string, "owned") == 0) {
        function->return_behavior = CG_CONTRACT_RETURN_OWNED;
    } else if (strcmp(value->string, "borrowed") == 0) {
        function->return_behavior = CG_CONTRACT_RETURN_BORROWED;
    } else {
        (void)cfg_issue(parse, value->line, value->column,
                        "unknown return behavior '%s' (expected \"owned\" or \"borrowed\")",
                        value->string);
        return false;
    }
    function->has_return = true;
    return true;
}

/* --- Tables and key-value pairs --- */

/* Opens one `[functions.NAME]` table: validates the header, applies the
 * duplicate-function rule, and appends the contract entry. On any issue the
 * current table stays unchanged (the document rejects regardless). */
static void cfg_parse_table_header(cg_config_parse_t *parse) {
    size_t header_line = parse->line;
    size_t header_column = parse->column;
    cfg_advance(parse); /* opening bracket */
    cfg_skip_spaces(parse);
    char *first = cfg_parse_key(parse);
    if (first == NULL) {
        (void)cfg_issue_current(parse, "expected a table name after '['");
        cfg_skip_line(parse);
        return;
    }
    if (strcmp(first, "functions") != 0) {
        (void)cfg_issue(parse, header_line, header_column,
                        "unsupported table '%s' (only [functions.NAME] tables are supported)",
                        first);
        free(first);
        cfg_skip_line(parse);
        return;
    }
    free(first);
    cfg_skip_spaces(parse);
    if (cfg_peek(parse) != '.') {
        (void)cfg_issue_current(parse, "expected '.' after 'functions' in table header");
        cfg_skip_line(parse);
        return;
    }
    cfg_advance(parse);
    cfg_skip_spaces(parse);
    size_t name_line = parse->line;
    size_t name_column = parse->column;
    char *name = cfg_parse_key(parse);
    if (name == NULL) {
        (void)cfg_issue_current(parse, "expected a function name in table header");
        cfg_skip_line(parse);
        return;
    }
    if (name[0] == '\0') {
        (void)cfg_issue(parse, name_line, name_column, "empty function name in table header");
        free(name);
        cfg_skip_line(parse);
        return;
    }
    cfg_skip_spaces(parse);
    if (cfg_peek(parse) != ']') {
        (void)cfg_issue_current(parse, "expected ']' to close the table header");
        free(name);
        cfg_skip_line(parse);
        return;
    }
    cfg_advance(parse);
    for (size_t idx = 0; idx < parse->config->function_count; idx++) {
        if (strcmp(parse->config->functions[idx].name, name) == 0) {
            (void)cfg_issue(parse, header_line, header_column,
                            "duplicate contract for function '%s'", name);
            free(name);
            cfg_require_line_end(parse, "table header");
            return;
        }
    }
    if (parse->config->function_count == parse->function_capacity) {
        size_t capacity = parse->function_capacity == 0 ? 4 : parse->function_capacity * 2;
        cg_config_function_t *grown_functions = (cg_config_function_t *)realloc(
            parse->config->functions, capacity * sizeof(*grown_functions));
        if (grown_functions == NULL) {
            free(name);
            parse->oom = true;
            return;
        }
        parse->config->functions = grown_functions;
        parse->function_capacity = capacity;
        /* The per-function bookkeeping arrays track the function list's
         * capacity; a failed growth aborts the parse before the new entry
         * is used. */
        unsigned char *grown_seen =
            (unsigned char *)realloc(parse->key_seen, capacity * sizeof(*grown_seen));
        if (grown_seen == NULL) {
            free(name);
            parse->oom = true;
            return;
        }
        parse->key_seen = grown_seen;
        size_t *grown_params =
            (size_t *)realloc(parse->param_capacity, capacity * sizeof(*grown_params));
        if (grown_params == NULL) {
            free(name);
            parse->oom = true;
            return;
        }
        parse->param_capacity = grown_params;
    }
    cg_config_function_t *function = &parse->config->functions[parse->config->function_count];
    memset(function, 0, sizeof(*function));
    function->name = name;
    parse->config->function_count++;
    parse->current = parse->config->function_count - 1;
    /* The new function's bookkeeping starts empty (the grown arrays carry
     * uninitialized slots beyond their previous length). */
    parse->key_seen[parse->current] = 0;
    parse->param_capacity[parse->current] = 0;
    cfg_require_line_end(parse, "table header");
}

/* Applies a schema key's value to the current function contract. */
static void cfg_apply_schema_key(cg_config_parse_t *parse, const char *key, size_t key_line,
                                 size_t key_column, const cg_cfg_raw_value_t *value) {
    size_t function_index = parse->current;
    unsigned char seen = parse->key_seen[function_index];
    if (strcmp(key, "return") == 0) {
        if ((seen & CG_CFG_KEY_SEEN_RETURN) != 0) {
            (void)cfg_issue(parse, key_line, key_column,
                            "duplicate 'return' key in contract for '%s'",
                            parse->config->functions[function_index].name);
            return;
        }
        parse->key_seen[function_index] |= CG_CFG_KEY_SEEN_RETURN;
        (void)cfg_apply_return(parse, function_index, value);
        return;
    }
    /* The caller passes only "return" or "parameters". */
    if ((seen & CG_CFG_KEY_SEEN_PARAMETERS) != 0) {
        (void)cfg_issue(parse, key_line, key_column,
                        "duplicate 'parameters' key in contract for '%s'",
                        parse->config->functions[function_index].name);
        return;
    }
    parse->key_seen[function_index] |= CG_CFG_KEY_SEEN_PARAMETERS;
    (void)cfg_apply_parameters(parse, function_index, value);
}

/* Parses one `key = value` pair of the current table. */
static void cfg_parse_key_value(cg_config_parse_t *parse) {
    size_t key_line = parse->line;
    size_t key_column = parse->column;
    char *key = cfg_parse_key(parse);
    if (key == NULL) {
        (void)cfg_issue_current(parse, "expected a key or a '[functions.NAME]' table header");
        cfg_skip_line(parse);
        return;
    }
    if (parse->current == CG_CFG_NO_FUNCTION) {
        (void)cfg_issue(parse, key_line, key_column, "key '%s' outside a [functions.NAME] table",
                        key);
        free(key);
        cfg_skip_line(parse);
        return;
    }
    cfg_skip_spaces(parse);
    if (cfg_peek(parse) != '=') {
        (void)cfg_issue_current(parse, "expected '=' after key '%s'", key);
        free(key);
        cfg_skip_line(parse);
        return;
    }
    cfg_advance(parse);
    cfg_skip_spaces(parse);
    cg_cfg_raw_value_t *value = cfg_parse_value(parse);
    if (value == NULL) {
        free(key);
        cfg_skip_line(parse);
        return;
    }
    if (strcmp(key, "return") == 0 || strcmp(key, "parameters") == 0) {
        cfg_apply_schema_key(parse, key, key_line, key_column, value);
    } else {
        (void)cfg_issue(parse, key_line, key_column, "unknown key '%s' in contract for '%s'", key,
                        parse->config->functions[parse->current].name);
    }
    cfg_raw_free(value);
    free(key);
    cfg_require_line_end(parse, "key-value pair");
}

/* Parses the whole document: table headers open contracts, key-value pairs
 * fill them; everything else is an issue. Recovery is at line boundaries, so
 * one malformed construct does not hide the others. */
static void cfg_parse_document(cg_config_parse_t *parse) {
    while (!parse->oom) {
        cfg_skip_trivia(parse);
        if (cfg_at_end(parse)) {
            return;
        }
        if (cfg_peek(parse) == '[') {
            cfg_parse_table_header(parse);
            continue;
        }
        cfg_parse_key_value(parse);
    }
}

/* --- Public API --- */

cg_config_t *cg_config_parse_string(const char *text, cg_config_issue_t **issues,
                                    size_t *issue_count) {
    if (issues != NULL) {
        *issues = NULL;
    }
    if (issue_count != NULL) {
        *issue_count = 0;
    }
    if (text == NULL) {
        return NULL;
    }
    cg_config_parse_t parse;
    memset(&parse, 0, sizeof(parse));
    parse.text = text;
    parse.line = 1;
    parse.column = 1;
    parse.current = CG_CFG_NO_FUNCTION;
    parse.config = (cg_config_t *)calloc(1, sizeof(*parse.config));
    if (parse.config == NULL) {
        return NULL;
    }
    cfg_parse_document(&parse);
    /* The parse-state bookkeeping arrays are done once the document is read. */
    free(parse.key_seen);
    free(parse.param_capacity);
    parse.key_seen = NULL;
    parse.param_capacity = NULL;
    if (parse.oom && parse.issue_count == 0) {
        (void)cfg_issue(&parse, parse.line, parse.column, "out of memory");
    }
    if (parse.oom || parse.issue_count > 0) {
        cg_config_free(parse.config);
        if (issues != NULL) {
            *issues = parse.issues;
        } else {
            cg_config_issues_free(parse.issues, parse.issue_count);
        }
        if (issue_count != NULL) {
            *issue_count = parse.issue_count;
        }
        return NULL;
    }
    cg_config_issues_free(parse.issues, parse.issue_count);
    return parse.config;
}

/* Records the file-read issue (line 1, column 1) and returns NULL. */
static cg_config_t *cfg_file_issue(const char *path, cg_config_issue_t **issues,
                                   size_t *issue_count) {
    cg_config_issue_t *issue = (cg_config_issue_t *)calloc(1, sizeof(*issue));
    if (issue == NULL) {
        return NULL;
    }
    issue->line = 1;
    issue->column = 1;
    int length = snprintf(NULL, 0, "cannot read file '%s'", path);
    if (length < 0) {
        free(issue);
        return NULL;
    }
    issue->message = (char *)malloc((size_t)length + 1);
    if (issue->message == NULL) {
        free(issue);
        return NULL;
    }
    (void)snprintf(issue->message, (size_t)length + 1, "cannot read file '%s'", path);
    if (issues != NULL) {
        *issues = issue;
    } else {
        cg_config_issues_free(issue, 1);
    }
    if (issue_count != NULL) {
        *issue_count = 1;
    }
    return NULL;
}

cg_config_t *cg_config_parse_file(const char *path, cg_config_issue_t **issues,
                                  size_t *issue_count) {
    if (issues != NULL) {
        *issues = NULL;
    }
    if (issue_count != NULL) {
        *issue_count = 0;
    }
    if (path == NULL) {
        return NULL;
    }
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        return cfg_file_issue(path, issues, issue_count);
    }
    /* The streaming read grows the buffer until a short read ends the file
     * (the compile-commands loader's pattern); a read error reports the
     * file issue. */
    size_t capacity = 4096;
    size_t length = 0;
    char *text = (char *)malloc(capacity);
    if (text == NULL) {
        (void)fclose(file);
        return NULL;
    }
    bool read_failed = false;
    for (;;) {
        if (capacity - length < 1024U) {
            size_t next_capacity = capacity * 2;
            char *grown = (char *)realloc(text, next_capacity);
            if (grown == NULL) {
                free(text);
                (void)fclose(file);
                return NULL;
            }
            text = grown;
            capacity = next_capacity;
        }
        size_t avail = capacity - length - 1;
        size_t nread = fread(text + length, 1, avail, file);
        length += nread;
        if (nread < avail) {
            if (ferror(file) != 0) {
                read_failed = true;
            }
            break;
        }
    }
    (void)fclose(file);
    if (read_failed) {
        free(text);
        return cfg_file_issue(path, issues, issue_count);
    }
    text[length] = '\0';
    cg_config_t *config = cg_config_parse_string(text, issues, issue_count);
    free(text);
    return config;
}

void cg_config_free(cg_config_t *config) {
    if (config == NULL) {
        return;
    }
    for (size_t idx = 0; idx < config->function_count; idx++) {
        free(config->functions[idx].name);
        free(config->functions[idx].parameters);
    }
    free(config->functions);
    free(config);
}

void cg_config_issues_free(cg_config_issue_t *issues, size_t issue_count) {
    if (issues == NULL) {
        return;
    }
    for (size_t idx = 0; idx < issue_count; idx++) {
        free(issues[idx].message);
    }
    free(issues);
}

/* Copies one document parameter entry list into an owned contract parameter
 * array; NULL when the function declares none. */
static cg_contract_parameter_t *cfg_contract_parameters_copy(const cg_config_function_t *function) {
    if (function->parameter_count == 0) {
        return NULL;
    }
    cg_contract_parameter_t *parameters =
        (cg_contract_parameter_t *)malloc(function->parameter_count * sizeof(*parameters));
    if (parameters == NULL) {
        return NULL;
    }
    for (size_t idx = 0; idx < function->parameter_count; idx++) {
        parameters[idx].index = function->parameters[idx].index;
        parameters[idx].behavior = function->parameters[idx].behavior;
    }
    return parameters;
}

cg_contract_registry_t *cg_contract_registry_from_config(const cg_config_t *config) {
    if (config == NULL) {
        return NULL;
    }
    cg_contract_registry_t *registry = (cg_contract_registry_t *)calloc(1, sizeof(*registry));
    if (registry == NULL) {
        return NULL;
    }
    if (config->function_count > 0) {
        registry->contracts =
            (cg_contract_t *)calloc(config->function_count, sizeof(*registry->contracts));
        if (registry->contracts == NULL) {
            free(registry);
            return NULL;
        }
    }
    for (size_t idx = 0; idx < config->function_count; idx++) {
        const cg_config_function_t *function = &config->functions[idx];
        size_t name_length = strlen(function->name);
        char *name = (char *)malloc(name_length + 1);
        if (name == NULL) {
            cg_contract_registry_free(registry);
            return NULL;
        }
        memcpy(name, function->name, name_length + 1);
        /* Commit the name before building the parameters so the single
         * cleanup path releases a partially built entry too. */
        registry->contracts[idx].name = name;
        registry->contracts[idx].has_return = function->has_return;
        registry->contracts[idx].return_behavior = function->return_behavior;
        registry->contracts[idx].parameter_count = function->parameter_count;
        registry->count = idx + 1;
        cg_contract_parameter_t *parameters = cfg_contract_parameters_copy(function);
        if (function->parameter_count > 0 && parameters == NULL) {
            cg_contract_registry_free(registry);
            return NULL;
        }
        registry->contracts[idx].parameters = parameters;
    }
    return registry;
}
