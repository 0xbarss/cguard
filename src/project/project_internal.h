#ifndef CGUARD_PROJECT_INTERNAL_H
#define CGUARD_PROJECT_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>

#include "cguard/project.h"

void cg_set_err(char *err_buf, size_t err_buf_size, const char *fmt, ...);
char *cg_strdup(const char *str);
char *cg_strndup(const char *str, size_t len);
char *cg_path_join(const char *dir, const char *entry);
bool cg_has_c_extension(const char *path);

bool cg_project_add_unit(cg_project_t *project, char *file, char *directory, char **arguments,
                         size_t argument_count);
void cg_project_sort_units(cg_project_t *project);
void cg_unit_free_contents(cg_translation_unit_t *unit);

#endif
