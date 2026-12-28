#ifndef CGUARD_PROJECT_H
#define CGUARD_PROJECT_H

#include <stdbool.h>
#include <stddef.h>

typedef struct cg_translation_unit {
    char *file;
    char *directory;
    char **arguments;
    size_t argument_count;
} cg_translation_unit_t;

typedef struct cg_project {
    char *root_path;
    char *compile_commands_path;
    cg_translation_unit_t *units;
    size_t unit_count;
} cg_project_t;

void cg_project_init(cg_project_t *project);
void cg_project_free(cg_project_t *project);

bool cg_project_discover(const char *target_path, const char *compile_commands_path,
                         cg_project_t *out_project, char *err_buf, size_t err_buf_size);

bool cg_compile_commands_load(const char *json_path, cg_project_t *out_project, char *err_buf,
                              size_t err_buf_size);

#endif
