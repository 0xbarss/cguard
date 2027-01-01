/* Borrow clean fixture: every function is legal under the borrowing policy
   (and under C); the regression suite requires zero borrow findings here
   under every policy. Prototypes keep the file self-contained. */
void *malloc(unsigned long size);
void free(void *ptr);

/* Sequential writes through one pointer: a reborrow, not a conflict. */
void clean_sequential_writes(void) {
    int *data = malloc(4);
    *data = 10;
    *data = 20;
    free(data);
}

/* Two reads through aliasing pointers: simultaneous immutable borrows are
   permitted. */
void clean_two_reads(void) {
    int *data = malloc(4);
    int *alias = data;
    int a = *data;
    int b = *alias;
    free(data);
    (void)a;
    (void)b;
}

/* A write followed by the release: the single mutable borrow does not
   overlap with any other access. */
void clean_write_then_free(void) {
    int *data = malloc(4);
    *data = 10;
    free(data);
}

/* Two distinct resources written through distinct pointers: no resource is
   borrowed twice. */
void clean_disjoint(void) {
    int *p = malloc(4);
    int *q = malloc(4);
    *p = 1;
    *q = 2;
    free(p);
    free(q);
}