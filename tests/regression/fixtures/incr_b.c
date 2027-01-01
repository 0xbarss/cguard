/* Incremental-regression fixture unit b: includes the shared header and
   carries one use-after-free. Prototypes keep the file self-contained. */
#include "incr_shared.h"

void *malloc(unsigned long size);
void free(void *ptr);

int incr_b_value(void) {
    char *buffer = (char *)malloc(INCR_SHARED_SIZE);
    free(buffer);
    buffer[0] = 2;
    return 0;
}
