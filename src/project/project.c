#include "cguard/project.h"

#include <dirent.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "project_internal.h"

typedef struct cg_dir_queue {
    char **items;
    size_t count;
} cg_dir_queue_t;

void cg_set_err(char *err_buf, size_t err_buf_size, const char *fmt, ...) {
    if (err_buf == NULL || err_buf_size == 0) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    (void)vsnprintf(err_buf, err_buf_size, fmt, args);
    va_end(args);
}

char *cg_strndup(const char *str, size_t len) {
    if (str == NULL) {
        return NULL;
    }
    char *copy = malloc(len + 1);
    if (copy == NULL) {
        return NULL;
    }
    if (len > 0) {
        memcpy(copy, str, len);
    }
    copy[len] = '\0';
    return copy;
}

char *cg_strdup(const char *str) {
    if (str == NULL) {
        return NULL;
    }
    return cg_strndup(str, strlen(str));
}

char *cg_path_join(const char *dir, const char *entry) {
    if (dir == NULL || entry == NULL) {
        return NULL;
    }
    size_t dir_len = strlen(dir);
    size_t entry_len = strlen(entry);
    bool needs_slash = dir_len > 0 && dir[dir_len - 1] != '/';

    size_t total = dir_len + (needs_slash ? 1U : 0U) + entry_len;
    char *joined = malloc(total + 1);
    if (joined == NULL) {
        return NULL;
    }

    if (dir_len > 0) {
        memcpy(joined, dir, dir_len);
    }
    size_t offset = dir_len;
    if (needs_slash) {
        joined[offset] = '/';
        offset++;
    }
    if (entry_len > 0) {
        memcpy(joined + offset, entry, entry_len);
    }
    joined[total] = '\0';
    return joined;
}

bool cg_has_c_extension(const char *path) {
    if (path == NULL) {
        return false;
    }
    size_t len = strlen(path);
    if (len < 2) {
        return false;
    }
    return strcmp(path + (len - 2), ".c") == 0;
}

void cg_unit_free_contents(cg_translation_unit_t *unit) {
    if (unit == NULL) {
        return;
    }
    free(unit->file);
    free(unit->directory);
    if (unit->arguments != NULL) {
        for (size_t i = 0; i < unit->argument_count; i++) {
            free(unit->arguments[i]);
        }
        free((void *)unit->arguments);
    }
    unit->file = NULL;
    unit->directory = NULL;
    unit->arguments = NULL;
    unit->argument_count = 0;
}

void cg_project_init(cg_project_t *project) {
    if (project == NULL) {
        return;
    }
    project->root_path = NULL;
    project->compile_commands_path = NULL;
    project->units = NULL;
    project->unit_count = 0;
}

void cg_project_free(cg_project_t *project) {
    if (project == NULL) {
        return;
    }
    free(project->root_path);
    free(project->compile_commands_path);
    if (project->units != NULL) {
        for (size_t i = 0; i < project->unit_count; i++) {
            cg_unit_free_contents(&project->units[i]);
        }
        free(project->units);
    }
    cg_project_init(project);
}

bool cg_project_add_unit(cg_project_t *project, char *file, char *directory, char **arguments,
                         size_t argument_count) {
    if (project == NULL || file == NULL) {
        return false;
    }
    size_t next_count = project->unit_count + 1;
    cg_translation_unit_t *resized =
        realloc(project->units, next_count * sizeof(cg_translation_unit_t));
    if (resized == NULL) {
        return false;
    }
    project->units = resized;
    project->units[project->unit_count].file = file;
    project->units[project->unit_count].directory = directory;
    project->units[project->unit_count].arguments = arguments;
    project->units[project->unit_count].argument_count = argument_count;
    project->unit_count = next_count;
    return true;
}

static int cg_compare_units(const void *lhs, const void *rhs) {
    const cg_translation_unit_t *unit_a = (const cg_translation_unit_t *)lhs;
    const cg_translation_unit_t *unit_b = (const cg_translation_unit_t *)rhs;
    const char *a_file = unit_a->file != NULL ? unit_a->file : "";
    const char *b_file = unit_b->file != NULL ? unit_b->file : "";
    int cmp = strcmp(a_file, b_file);
    if (cmp != 0) {
        return cmp;
    }
    const char *a_dir = unit_a->directory != NULL ? unit_a->directory : "";
    const char *b_dir = unit_b->directory != NULL ? unit_b->directory : "";
    return strcmp(a_dir, b_dir);
}

void cg_project_sort_units(cg_project_t *project) {
    if (project == NULL || project->units == NULL || project->unit_count < 2) {
        return;
    }
    qsort(project->units, project->unit_count, sizeof(cg_translation_unit_t), cg_compare_units);
}

static bool cg_is_directory(const char *path) {
    struct stat file_stat;
    if (stat(path, &file_stat) != 0) {
        return false;
    }
    return S_ISDIR(file_stat.st_mode);
}

static bool cg_is_regular_file(const char *path) {
    struct stat file_stat;
    if (stat(path, &file_stat) != 0) {
        return false;
    }
    return S_ISREG(file_stat.st_mode);
}

static void cg_dir_queue_free(cg_dir_queue_t *queue) {
    if (queue->items != NULL) {
        for (size_t i = 0; i < queue->count; i++) {
            free(queue->items[i]);
        }
        free((void *)queue->items);
    }
    queue->items = NULL;
    queue->count = 0;
}

static bool cg_dir_queue_push(cg_dir_queue_t *queue, char *dir_path) {
    char **resized = (char **)realloc((void *)queue->items, (queue->count + 1) * sizeof(char *));
    if (resized == NULL) {
        return false;
    }
    queue->items = resized;
    queue->items[queue->count] = dir_path;
    queue->count++;
    return true;
}

static bool cg_scan_single_dir(const char *dir_path, const char *root_dir, cg_dir_queue_t *queue,
                               cg_project_t *project, char *err_buf, size_t err_buf_size) {
    DIR *dir = opendir(dir_path);
    if (dir == NULL) {
        cg_set_err(err_buf, err_buf_size, "failed to open directory '%s'", dir_path);
        return false;
    }

    bool success = true;
    const struct dirent *entry = NULL;
    while (success && (entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        char *child = cg_path_join(dir_path, entry->d_name);
        if (child == NULL) {
            cg_set_err(err_buf, err_buf_size, "out of memory");
            success = false;
            break;
        }

        struct stat child_stat;
        if (stat(child, &child_stat) != 0) {
            free(child);
            continue;
        }

        if (S_ISDIR(child_stat.st_mode)) {
            if (!cg_dir_queue_push(queue, child)) {
                free(child);
                cg_set_err(err_buf, err_buf_size, "out of memory");
                success = false;
            }
        } else if (S_ISREG(child_stat.st_mode) && cg_has_c_extension(child)) {
            char *dir_copy = cg_strdup(root_dir);
            if (dir_copy == NULL || !cg_project_add_unit(project, child, dir_copy, NULL, 0)) {
                free(dir_copy);
                free(child);
                cg_set_err(err_buf, err_buf_size, "out of memory");
                success = false;
            }
        } else {
            free(child);
        }
    }

    (void)closedir(dir);
    return success;
}

static bool cg_scan_directory(const char *root_dir, cg_project_t *project, char *err_buf,
                              size_t err_buf_size) {
    cg_dir_queue_t queue = {NULL, 0};
    char *root_copy = cg_strdup(root_dir);
    if (root_copy == NULL || !cg_dir_queue_push(&queue, root_copy)) {
        free(root_copy);
        cg_set_err(err_buf, err_buf_size, "out of memory");
        return false;
    }

    bool success = true;
    for (size_t idx = 0; success && idx < queue.count; idx++) {
        success =
            cg_scan_single_dir(queue.items[idx], root_dir, &queue, project, err_buf, err_buf_size);
    }

    cg_dir_queue_free(&queue);
    return success;
}

static char *cg_find_compile_commands(const char *target_dir) {
    char *direct = cg_path_join(target_dir, "compile_commands.json");
    if (direct != NULL && cg_is_regular_file(direct)) {
        return direct;
    }
    free(direct);

    char *build_dir = cg_path_join(target_dir, "build");
    if (build_dir == NULL) {
        return NULL;
    }
    char *nested = cg_path_join(build_dir, "compile_commands.json");
    free(build_dir);
    if (nested != NULL && cg_is_regular_file(nested)) {
        return nested;
    }
    free(nested);
    return NULL;
}

static bool cg_discover_with_explicit_cc(const char *cc_path, cg_project_t *out_project,
                                         char *err_buf, size_t err_buf_size) {
    if (cg_is_directory(cc_path)) {
        char *joined = cg_path_join(cc_path, "compile_commands.json");
        if (joined == NULL) {
            cg_set_err(err_buf, err_buf_size, "out of memory");
            return false;
        }
        bool success = cg_compile_commands_load(joined, out_project, err_buf, err_buf_size);
        free(joined);
        return success;
    }
    return cg_compile_commands_load(cc_path, out_project, err_buf, err_buf_size);
}

bool cg_project_discover(const char *target_path, const char *compile_commands_path,
                         cg_project_t *out_project, char *err_buf, size_t err_buf_size) {
    if (out_project == NULL) {
        cg_set_err(err_buf, err_buf_size, "invalid output project pointer");
        return false;
    }
    cg_project_init(out_project);

    if (target_path == NULL || target_path[0] == '\0') {
        cg_set_err(err_buf, err_buf_size, "missing target path");
        return false;
    }

    struct stat target_stat;
    if (stat(target_path, &target_stat) != 0) {
        cg_set_err(err_buf, err_buf_size, "target path does not exist: '%s'", target_path);
        return false;
    }

    out_project->root_path = cg_strdup(target_path);
    if (out_project->root_path == NULL) {
        cg_set_err(err_buf, err_buf_size, "out of memory");
        cg_project_free(out_project);
        return false;
    }

    if (compile_commands_path != NULL && compile_commands_path[0] != '\0') {
        if (!cg_discover_with_explicit_cc(compile_commands_path, out_project, err_buf,
                                          err_buf_size)) {
            cg_project_free(out_project);
            return false;
        }
        return true;
    }

    if (S_ISDIR(target_stat.st_mode)) {
        char *auto_cc = cg_find_compile_commands(target_path);
        if (auto_cc != NULL) {
            bool success = cg_compile_commands_load(auto_cc, out_project, err_buf, err_buf_size);
            free(auto_cc);
            if (!success) {
                cg_project_free(out_project);
                return false;
            }
            return true;
        }

        if (!cg_scan_directory(target_path, out_project, err_buf, err_buf_size)) {
            cg_project_free(out_project);
            return false;
        }
        cg_project_sort_units(out_project);
        return true;
    }

    if (S_ISREG(target_stat.st_mode)) {
        if (!cg_has_c_extension(target_path)) {
            cg_set_err(err_buf, err_buf_size, "target file is not a C source file: '%s'",
                       target_path);
            cg_project_free(out_project);
            return false;
        }
        char *file_copy = cg_strdup(target_path);
        char *dir_copy = cg_strdup(".");
        if (file_copy == NULL || dir_copy == NULL ||
            !cg_project_add_unit(out_project, file_copy, dir_copy, NULL, 0)) {
            free(file_copy);
            free(dir_copy);
            cg_set_err(err_buf, err_buf_size, "out of memory");
            cg_project_free(out_project);
            return false;
        }
        return true;
    }

    cg_set_err(err_buf, err_buf_size, "unsupported target path type: '%s'", target_path);
    cg_project_free(out_project);
    return false;
}
