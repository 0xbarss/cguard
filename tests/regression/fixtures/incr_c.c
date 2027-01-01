/* Incremental-regression fixture unit c: does NOT include the shared
   header; a header change must leave this unit's cache hot. Carries one
   leak. Prototypes keep the file self-contained. */
void *malloc(unsigned long size);

int incr_c_main(void) {
    char *buffer = (char *)malloc(8);
    buffer[0] = 3;
    return 0;
}
