/* Incremental-regression fixture unit a: includes the shared header,
   carries one leak, and calls the function unit b defines. Prototypes
   keep the file self-contained. */
#include "incr_shared.h"

void *malloc(unsigned long size);

int incr_a_main(void) {
    char *buffer = (char *)malloc(INCR_SHARED_SIZE);
    buffer[0] = 1;
    return incr_b_value();
}
