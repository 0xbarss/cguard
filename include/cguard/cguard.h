#ifndef CGUARD_CGUARD_H
#define CGUARD_CGUARD_H

#ifndef CGUARD_VERSION
#define CGUARD_VERSION "0.1.0"
#endif

typedef enum cg_exit_code {
    CGUARD_EXIT_OK = 0,
    CGUARD_EXIT_ERROR = 1,
    CGUARD_EXIT_USAGE = 2,
} cg_exit_code_t;

const char *cguard_version(void);

#endif
