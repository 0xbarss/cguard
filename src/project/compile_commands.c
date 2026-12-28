#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cguard/project.h"
#include "project_internal.h"

enum {
    CG_JSON_MAX_DEPTH = 64,
    CG_MAX_FILE_BYTES = 64 * 1024 * 1024,
};

typedef struct cg_json_cursor {
    const char *pos;
    const char *end;
} cg_json_cursor_t;

typedef struct cg_str_list {
    char **items;
    size_t count;
} cg_str_list_t;

typedef struct cg_char_buf {
    char *data;
    size_t len;
    size_t cap;
} cg_char_buf_t;

static void cg_str_list_free(cg_str_list_t *list) {
    if (list == NULL) {
        return;
    }
    if (list->items != NULL) {
        for (size_t i = 0; i < list->count; i++) {
            free(list->items[i]);
        }
        free((void *)list->items);
    }
    list->items = NULL;
    list->count = 0;
}

static bool cg_str_list_push(cg_str_list_t *list, char *value) {
    if (list == NULL || value == NULL) {
        return false;
    }
    char **resized = (char **)realloc((void *)list->items, (list->count + 1) * sizeof(char *));
    if (resized == NULL) {
        return false;
    }
    list->items = resized;
    list->items[list->count] = value;
    list->count++;
    return true;
}

static bool cg_char_buf_append(cg_char_buf_t *buf, char byte) {
    if (buf->len + 2 > buf->cap) {
        size_t next_cap = buf->cap == 0 ? 32U : buf->cap * 2U;
        char *resized = realloc(buf->data, next_cap);
        if (resized == NULL) {
            return false;
        }
        buf->data = resized;
        buf->cap = next_cap;
    }
    buf->data[buf->len++] = byte;
    return true;
}

static bool cg_read_file_text(const char *path, char **out_buf, size_t *out_len, char *err_buf,
                              size_t err_buf_size) {
    FILE *file_ptr = fopen(path, "rb");
    if (file_ptr == NULL) {
        cg_set_err(err_buf, err_buf_size, "failed to open compile_commands.json: '%s'", path);
        return false;
    }

    size_t cap = 4096;
    size_t len = 0;
    char *buf = malloc(cap);
    if (buf == NULL) {
        (void)fclose(file_ptr);
        cg_set_err(err_buf, err_buf_size, "out of memory");
        return false;
    }

    while (true) {
        if (cap - len < 1024U) {
            if (cap >= (size_t)CG_MAX_FILE_BYTES) {
                free(buf);
                (void)fclose(file_ptr);
                cg_set_err(err_buf, err_buf_size, "compile_commands.json exceeds size limit");
                return false;
            }
            size_t next_cap = cap * 2U;
            char *resized = realloc(buf, next_cap);
            if (resized == NULL) {
                free(buf);
                (void)fclose(file_ptr);
                cg_set_err(err_buf, err_buf_size, "out of memory");
                return false;
            }
            buf = resized;
            cap = next_cap;
        }

        size_t avail = cap - len - 1U;
        size_t nread = fread(buf + len, 1, avail, file_ptr);
        len += nread;
        if (nread < avail) {
            if (ferror(file_ptr) != 0) {
                free(buf);
                (void)fclose(file_ptr);
                cg_set_err(err_buf, err_buf_size, "failed to read compile_commands.json: '%s'",
                           path);
                return false;
            }
            break;
        }
    }

    (void)fclose(file_ptr);
    buf[len] = '\0';
    *out_buf = buf;
    *out_len = len;
    return true;
}

static void cg_json_skip_ws(cg_json_cursor_t *cur) {
    while (cur->pos < cur->end) {
        unsigned char cur_byte = (unsigned char)*cur->pos;
        if (cur_byte == ' ' || cur_byte == '\t' || cur_byte == '\n' || cur_byte == '\r') {
            cur->pos++;
        } else {
            break;
        }
    }
}

static bool cg_json_consume(cg_json_cursor_t *cur, char expected) {
    cg_json_skip_ws(cur);
    if (cur->pos >= cur->end || *cur->pos != expected) {
        return false;
    }
    cur->pos++;
    return true;
}

static char cg_json_decode_escape(char esc) {
    switch (esc) {
    case '"':
    case '\\':
    case '/':
        return esc;
    case 'b':
        return '\b';
    case 'f':
        return '\f';
    case 'n':
        return '\n';
    case 'r':
        return '\r';
    case 't':
        return '\t';
    default:
        return '\0';
    }
}

static bool cg_json_parse_unicode(cg_json_cursor_t *cur, char *out_char, char *err_buf,
                                  size_t err_buf_size) {
    if (cur->end - cur->pos < 4) {
        cg_set_err(err_buf, err_buf_size, "invalid compile_commands.json: invalid unicode escape");
        return false;
    }
    unsigned int code = 0;
    for (int i = 0; i < 4; i++) {
        char hex = cur->pos[i];
        if (isxdigit((unsigned char)hex) == 0) {
            cg_set_err(err_buf, err_buf_size,
                       "invalid compile_commands.json: invalid hex in unicode escape");
            return false;
        }
        code <<= 4U;
        if (hex >= '0' && hex <= '9') {
            code |= (unsigned int)(hex - '0');
        } else if (hex >= 'a' && hex <= 'f') {
            code |= (unsigned int)(hex - 'a' + 10);
        } else {
            code |= (unsigned int)(hex - 'A' + 10);
        }
    }
    cur->pos += 4;
    *out_char = (code <= 0x7FU) ? (char)code : '?';
    return true;
}

static bool cg_json_parse_escape(cg_json_cursor_t *cur, char *out_char, char *err_buf,
                                 size_t err_buf_size) {
    if (cur->pos >= cur->end) {
        cg_set_err(err_buf, err_buf_size, "invalid compile_commands.json: unterminated escape");
        return false;
    }
    char esc = *cur->pos++;
    if (esc == 'u') {
        return cg_json_parse_unicode(cur, out_char, err_buf, err_buf_size);
    }
    char decoded = cg_json_decode_escape(esc);
    if (decoded == '\0') {
        cg_set_err(err_buf, err_buf_size, "invalid compile_commands.json: unknown escape sequence");
        return false;
    }
    *out_char = decoded;
    return true;
}

static bool cg_json_parse_string(cg_json_cursor_t *cur, char **out_str, char *err_buf,
                                 size_t err_buf_size) {
    cg_json_skip_ws(cur);
    if (cur->pos >= cur->end || *cur->pos != '"') {
        cg_set_err(err_buf, err_buf_size, "invalid compile_commands.json: expected string");
        return false;
    }
    cur->pos++;

    cg_char_buf_t buf = {malloc(32), 0, 32};
    if (buf.data == NULL) {
        cg_set_err(err_buf, err_buf_size, "out of memory");
        return false;
    }

    while (cur->pos < cur->end) {
        char cur_char = *cur->pos++;
        if (cur_char == '"') {
            buf.data[buf.len] = '\0';
            *out_str = buf.data;
            return true;
        }
        if ((unsigned char)cur_char < 0x20U) {
            free(buf.data);
            cg_set_err(err_buf, err_buf_size,
                       "invalid compile_commands.json: unescaped control character");
            return false;
        }
        if (cur_char == '\\' && !cg_json_parse_escape(cur, &cur_char, err_buf, err_buf_size)) {
            free(buf.data);
            return false;
        }
        if (!cg_char_buf_append(&buf, cur_char)) {
            free(buf.data);
            cg_set_err(err_buf, err_buf_size, "out of memory");
            return false;
        }
    }

    free(buf.data);
    cg_set_err(err_buf, err_buf_size, "invalid compile_commands.json: unterminated string");
    return false;
}

static bool cg_json_skip_literal(cg_json_cursor_t *cur, const char *lit, size_t len) {
    if ((size_t)(cur->end - cur->pos) < len || memcmp(cur->pos, lit, len) != 0) {
        return false;
    }
    cur->pos += len;
    return true;
}

static bool cg_json_consume_digits(cg_json_cursor_t *cur) {
    if (cur->pos >= cur->end || isdigit((unsigned char)*cur->pos) == 0) {
        return false;
    }
    while (cur->pos < cur->end && isdigit((unsigned char)*cur->pos) != 0) {
        cur->pos++;
    }
    return true;
}

static bool cg_json_skip_number(cg_json_cursor_t *cur) {
    if (cur->pos < cur->end && *cur->pos == '-') {
        cur->pos++;
    }
    if (!cg_json_consume_digits(cur)) {
        return false;
    }
    if (cur->pos < cur->end && *cur->pos == '.') {
        cur->pos++;
        if (!cg_json_consume_digits(cur)) {
            return false;
        }
    }
    if (cur->pos < cur->end && (*cur->pos == 'e' || *cur->pos == 'E')) {
        cur->pos++;
        if (cur->pos < cur->end && (*cur->pos == '+' || *cur->pos == '-')) {
            cur->pos++;
        }
        if (!cg_json_consume_digits(cur)) {
            return false;
        }
    }
    return true;
}

static bool cg_json_skip_scalar(cg_json_cursor_t *cur, char *err_buf, size_t err_buf_size) {
    char cur_char = *cur->pos;
    if (cur_char == '"') {
        char *tmp = NULL;
        bool parsed = cg_json_parse_string(cur, &tmp, err_buf, err_buf_size);
        free(tmp);
        return parsed;
    }
    if (cur_char == 't' && cg_json_skip_literal(cur, "true", 4)) {
        return true;
    }
    if (cur_char == 'f' && cg_json_skip_literal(cur, "false", 5)) {
        return true;
    }
    if (cur_char == 'n' && cg_json_skip_literal(cur, "null", 4)) {
        return true;
    }
    if ((cur_char == '-' || isdigit((unsigned char)cur_char) != 0) && cg_json_skip_number(cur)) {
        return true;
    }
    cg_set_err(err_buf, err_buf_size, "invalid compile_commands.json: unexpected token");
    return false;
}

static bool cg_json_prepare_object_key(cg_json_cursor_t *cur, char *err_buf, size_t err_buf_size) {
    char *key = NULL;
    if (!cg_json_parse_string(cur, &key, err_buf, err_buf_size)) {
        return false;
    }
    free(key);
    if (!cg_json_consume(cur, ':')) {
        cg_set_err(err_buf, err_buf_size, "invalid compile_commands.json: expected ':'");
        return false;
    }
    return true;
}

static bool cg_json_advance_containers(cg_json_cursor_t *cur, const char *stack, int *depth,
                                       bool *need_more, char *err_buf, size_t err_buf_size) {
    *need_more = false;
    while (*depth > 0) {
        cg_json_skip_ws(cur);
        char expected_close = stack[*depth - 1];
        if (cur->pos < cur->end && *cur->pos == ',') {
            cur->pos++;
            if (expected_close == '}' && !cg_json_prepare_object_key(cur, err_buf, err_buf_size)) {
                return false;
            }
            *need_more = true;
            return true;
        }
        if (cur->pos < cur->end && *cur->pos == expected_close) {
            cur->pos++;
            (*depth)--;
            continue;
        }
        cg_set_err(err_buf, err_buf_size, "invalid compile_commands.json: malformed container");
        return false;
    }
    return true;
}

static bool cg_json_enter_container(cg_json_cursor_t *cur, char *stack, int *depth, bool *entered,
                                    char *err_buf, size_t err_buf_size) {
    *entered = false;
    if (*depth >= CG_JSON_MAX_DEPTH) {
        cg_set_err(err_buf, err_buf_size, "invalid compile_commands.json: nesting too deep");
        return false;
    }
    char open_char = *cur->pos++;
    cg_json_skip_ws(cur);
    char close_char = (open_char == '{') ? '}' : ']';
    if (cur->pos < cur->end && *cur->pos == close_char) {
        cur->pos++;
        return true;
    }
    stack[(*depth)++] = close_char;
    *entered = true;
    if (close_char == '}') {
        return cg_json_prepare_object_key(cur, err_buf, err_buf_size);
    }
    return true;
}

static bool cg_json_skip_value(cg_json_cursor_t *cur, char *err_buf, size_t err_buf_size) {
    char stack[CG_JSON_MAX_DEPTH];
    int depth = 0;

    while (true) {
        cg_json_skip_ws(cur);
        if (cur->pos >= cur->end) {
            cg_set_err(err_buf, err_buf_size,
                       "invalid compile_commands.json: unexpected end of input");
            return false;
        }

        char cur_char = *cur->pos;
        if (cur_char == '{' || cur_char == '[') {
            bool entered = false;
            if (!cg_json_enter_container(cur, stack, &depth, &entered, err_buf, err_buf_size)) {
                return false;
            }
            if (entered) {
                continue;
            }
        } else if (!cg_json_skip_scalar(cur, err_buf, err_buf_size)) {
            return false;
        }

        bool need_more = false;
        if (!cg_json_advance_containers(cur, stack, &depth, &need_more, err_buf, err_buf_size)) {
            return false;
        }
        if (!need_more) {
            return true;
        }
    }
}

static bool cg_json_parse_string_array(cg_json_cursor_t *cur, cg_str_list_t *out_list,
                                       char *err_buf, size_t err_buf_size) {
    if (!cg_json_consume(cur, '[')) {
        cg_set_err(err_buf, err_buf_size,
                   "invalid compile_commands.json: expected '[' for arguments");
        return false;
    }
    cg_json_skip_ws(cur);
    if (cur->pos < cur->end && *cur->pos == ']') {
        cur->pos++;
        return true;
    }

    while (cur->pos < cur->end) {
        char *item = NULL;
        if (!cg_json_parse_string(cur, &item, err_buf, err_buf_size)) {
            return false;
        }
        if (!cg_str_list_push(out_list, item)) {
            free(item);
            cg_set_err(err_buf, err_buf_size, "out of memory");
            return false;
        }
        cg_json_skip_ws(cur);
        if (cur->pos < cur->end && *cur->pos == ',') {
            cur->pos++;
            continue;
        }
        if (cur->pos < cur->end && *cur->pos == ']') {
            cur->pos++;
            return true;
        }
        break;
    }

    cg_set_err(err_buf, err_buf_size, "invalid compile_commands.json: malformed arguments array");
    return false;
}

static bool cg_split_next_token(const char **cursor_ptr, char **out_token, char *err_buf,
                                size_t err_buf_size) {
    const char *cursor = *cursor_ptr;
    cg_char_buf_t tok = {malloc(32), 0, 32};
    if (tok.data == NULL) {
        cg_set_err(err_buf, err_buf_size, "out of memory");
        return false;
    }

    char quote = '\0';
    while (*cursor != '\0') {
        char cur_char = *cursor;
        if (quote == '\0' && isspace((unsigned char)cur_char) != 0) {
            break;
        }
        cursor++;
        if (quote == '\0' && (cur_char == '\'' || cur_char == '"')) {
            quote = cur_char;
            continue;
        }
        if (quote != '\0' && cur_char == quote) {
            quote = '\0';
            continue;
        }
        if (cur_char == '\\' && quote != '\'' && *cursor != '\0') {
            cur_char = *cursor++;
        }
        if (!cg_char_buf_append(&tok, cur_char)) {
            free(tok.data);
            cg_set_err(err_buf, err_buf_size, "out of memory");
            return false;
        }
    }

    tok.data[tok.len] = '\0';
    *cursor_ptr = cursor;
    *out_token = tok.data;
    return true;
}

static bool cg_split_command(const char *command, cg_str_list_t *out_list, char *err_buf,
                             size_t err_buf_size) {
    const char *cursor = command;
    while (*cursor != '\0') {
        while (*cursor != '\0' && isspace((unsigned char)*cursor) != 0) {
            cursor++;
        }
        if (*cursor == '\0') {
            break;
        }

        char *token = NULL;
        if (!cg_split_next_token(&cursor, &token, err_buf, err_buf_size)) {
            return false;
        }
        if (!cg_str_list_push(out_list, token)) {
            free(token);
            cg_set_err(err_buf, err_buf_size, "out of memory");
            return false;
        }
    }
    return true;
}

static bool cg_parse_entry_field(cg_json_cursor_t *cur, const char *key, char **directory,
                                 char **file, char **command, cg_str_list_t *args, bool *has_args,
                                 char *err_buf, size_t err_buf_size) {
    if (strcmp(key, "directory") == 0) {
        free(*directory);
        *directory = NULL;
        return cg_json_parse_string(cur, directory, err_buf, err_buf_size);
    }
    if (strcmp(key, "file") == 0) {
        free(*file);
        *file = NULL;
        return cg_json_parse_string(cur, file, err_buf, err_buf_size);
    }
    if (strcmp(key, "command") == 0) {
        free(*command);
        *command = NULL;
        return cg_json_parse_string(cur, command, err_buf, err_buf_size);
    }
    if (strcmp(key, "arguments") == 0) {
        cg_str_list_free(args);
        *has_args = true;
        return cg_json_parse_string_array(cur, args, err_buf, err_buf_size);
    }
    return cg_json_skip_value(cur, err_buf, err_buf_size);
}

static bool cg_finalize_entry(cg_project_t *project, char *directory, char *file, char *command,
                              cg_str_list_t *args, bool has_args, char *err_buf,
                              size_t err_buf_size) {
    if (directory == NULL || directory[0] == '\0' || file == NULL || file[0] == '\0') {
        free(directory);
        free(file);
        free(command);
        cg_str_list_free(args);
        cg_set_err(err_buf, err_buf_size,
                   "invalid compile_commands.json: entry missing 'directory' or 'file'");
        return false;
    }

    char *resolved_file = file[0] == '/' ? file : cg_path_join(directory, file);
    if (resolved_file != file) {
        free(file);
    }
    if (resolved_file == NULL) {
        free(directory);
        free(command);
        cg_str_list_free(args);
        cg_set_err(err_buf, err_buf_size, "out of memory");
        return false;
    }

    if (!cg_has_c_extension(resolved_file)) {
        free(directory);
        free(resolved_file);
        free(command);
        cg_str_list_free(args);
        return true;
    }

    if (!has_args && command != NULL) {
        if (!cg_split_command(command, args, err_buf, err_buf_size)) {
            free(directory);
            free(resolved_file);
            free(command);
            cg_str_list_free(args);
            return false;
        }
    }
    free(command);

    if (!cg_project_add_unit(project, resolved_file, directory, args->items, args->count)) {
        free(directory);
        free(resolved_file);
        cg_str_list_free(args);
        cg_set_err(err_buf, err_buf_size, "out of memory");
        return false;
    }
    args->items = NULL;
    args->count = 0;
    return true;
}

static bool cg_parse_cc_entry(cg_json_cursor_t *cur, cg_project_t *project, char *err_buf,
                              size_t err_buf_size) {
    if (!cg_json_consume(cur, '{')) {
        cg_set_err(err_buf, err_buf_size, "invalid compile_commands.json: expected '{' for entry");
        return false;
    }

    char *directory = NULL;
    char *file = NULL;
    char *command = NULL;
    cg_str_list_t args = {NULL, 0};
    bool has_args = false;

    cg_json_skip_ws(cur);
    if (cur->pos < cur->end && *cur->pos == '}') {
        cur->pos++;
        return cg_finalize_entry(project, directory, file, command, &args, has_args, err_buf,
                                 err_buf_size);
    }

    while (cur->pos < cur->end) {
        char *key = NULL;
        if (!cg_json_parse_string(cur, &key, err_buf, err_buf_size)) {
            goto fail;
        }
        if (!cg_json_consume(cur, ':')) {
            free(key);
            cg_set_err(err_buf, err_buf_size, "invalid compile_commands.json: expected ':'");
            goto fail;
        }
        bool field_ok = cg_parse_entry_field(cur, key, &directory, &file, &command, &args,
                                             &has_args, err_buf, err_buf_size);
        free(key);
        if (!field_ok) {
            goto fail;
        }

        cg_json_skip_ws(cur);
        if (cur->pos < cur->end && *cur->pos == ',') {
            cur->pos++;
            continue;
        }
        if (cur->pos < cur->end && *cur->pos == '}') {
            cur->pos++;
            return cg_finalize_entry(project, directory, file, command, &args, has_args, err_buf,
                                     err_buf_size);
        }
        cg_set_err(err_buf, err_buf_size, "invalid compile_commands.json: expected ',' or '}'");
        goto fail;
    }

    cg_set_err(err_buf, err_buf_size, "invalid compile_commands.json: unterminated entry object");

fail:
    free(directory);
    free(file);
    free(command);
    cg_str_list_free(&args);
    return false;
}

bool cg_compile_commands_load(const char *json_path, cg_project_t *out_project, char *err_buf,
                              size_t err_buf_size) {
    if (json_path == NULL || json_path[0] == '\0' || out_project == NULL) {
        cg_set_err(err_buf, err_buf_size, "invalid compile_commands.json path");
        return false;
    }

    char *raw = NULL;
    size_t raw_len = 0;
    if (!cg_read_file_text(json_path, &raw, &raw_len, err_buf, err_buf_size)) {
        return false;
    }

    free(out_project->compile_commands_path);
    out_project->compile_commands_path = cg_strdup(json_path);
    if (out_project->compile_commands_path == NULL) {
        free(raw);
        cg_set_err(err_buf, err_buf_size, "out of memory");
        return false;
    }

    cg_json_cursor_t cur = {raw, raw + raw_len};
    if (!cg_json_consume(&cur, '[')) {
        free(raw);
        cg_set_err(err_buf, err_buf_size,
                   "invalid compile_commands.json: expected top-level array");
        return false;
    }

    cg_json_skip_ws(&cur);
    if (cur.pos < cur.end && *cur.pos == ']') {
        cur.pos++;
    } else {
        while (cur.pos < cur.end) {
            if (!cg_parse_cc_entry(&cur, out_project, err_buf, err_buf_size)) {
                free(raw);
                return false;
            }
            cg_json_skip_ws(&cur);
            if (cur.pos < cur.end && *cur.pos == ',') {
                cur.pos++;
                continue;
            }
            if (cur.pos < cur.end && *cur.pos == ']') {
                cur.pos++;
                break;
            }
            free(raw);
            cg_set_err(err_buf, err_buf_size, "invalid compile_commands.json: expected ',' or ']'");
            return false;
        }
    }

    cg_json_skip_ws(&cur);
    if (cur.pos != cur.end) {
        free(raw);
        cg_set_err(err_buf, err_buf_size, "invalid compile_commands.json: trailing content");
        return false;
    }

    free(raw);
    cg_project_sort_units(out_project);
    return true;
}
