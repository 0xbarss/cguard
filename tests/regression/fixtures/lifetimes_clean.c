/* Lifetime clean fixture: every function is legal under the
   reference-lifetime analysis (and under C): no returned pointer references
   local storage, and every borrow pattern is legal under the borrowing
   policy and ends at its last use. Prototypes keep the file
   self-contained. */
void *malloc(unsigned long size);
void free(void *ptr);

/* Returning a value: no pointer escapes the function. */
int lif_clean_value(void) {
    int value = 10;
    return value;
}

/* Forwarding a parameter: no interprocedural flow facts, nothing dangling. */
int *lif_clean_forward(int *p) {
    return p;
}

/* Simultaneous immutable borrows through aliasing pointers: permitted, and
   each borrow ends at its last use. */
void lif_clean_reads(void) {
    int *data = malloc(4);
    int *view = data;
    int a = *data;
    int b = *view;
    free(data);
    (void)a;
    (void)b;
}

/* Sequential writes through one pointer: a reborrow, not a conflict. */
void lif_clean_reborrow(void) {
    int *data = malloc(4);
    *data = 10;
    *data = 20;
    free(data);
}