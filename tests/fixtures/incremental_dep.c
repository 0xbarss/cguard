/* Incremental-layer fixture: includes a local header (dependency tracking)
   and carries one known leak. Prototypes keep the file self-contained. */
#include "incremental_dep.h"

void *malloc(unsigned long size);

int incremental_dep_main(void) {
    char *buffer = (char *)malloc(INCREMENTAL_DEP_SIZE);
    buffer[0] = 1;
    return 0;
}
