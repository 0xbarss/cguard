/* Borrow regression fixture: each function carries one overlapping-access
   scenario that the exclusive-borrow policy rejects (valid C, policy
   violation). Prototypes keep the file self-contained. */
void *malloc(unsigned long size);
void free(void *ptr);

/* Two writes through aliasing pointers in one statement sequence: the
   mutable-mutable overlap proven by statement order. */
void bug_two_writes(void) {
    int *data = malloc(4);
    int *alias = data;
    *data = 10;
    *alias = 20;
    free(data);
}

/* A read and a write through aliasing pointers: the mutable-immutable
   overlap the exclusive-borrow policy rejects. */
void bug_read_then_write(void) {
    int *data = malloc(4);
    int *alias = data;
    int value = *data;
    *alias = value;
    free(data);
}

/* A write in one branch and a write after the merge: the blocks are
   mutually reachable, so the overlap is a may-overlap (strict tier). */
void bug_cross_block(int flag) {
    int *data = malloc(4);
    int *alias = data;
    if (flag) {
        *data = 10;
    }
    *alias = 20;
    free(data);
}