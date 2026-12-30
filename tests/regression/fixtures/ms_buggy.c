/* Memory-safety regression fixture: each function carries one known
   defect scenario. Prototypes keep the file self-contained. */
void *malloc(unsigned long size);
void free(void *ptr);
void *realloc(void *ptr, unsigned long size);

void bug_use_after_free(void) {
    void *p = malloc(4);
    free(p);
    *(int *)p = 1;
}

void bug_use_after_free_conditional(int c) {
    void *p = malloc(4);
    if (c) {
        free(p);
    }
    *(int *)p = 2;
}

void bug_double_free(void) {
    void *p = malloc(4);
    free(p);
    free(p);
}

void bug_double_free_conditional(int c) {
    void *p = malloc(4);
    free(p);
    if (c) {
        free(p);
    }
}

void bug_invalid_free_stack(void) {
    int x = 0;
    free(&x);
}

void bug_invalid_free_literal(void) {
    free("static");
}

void bug_stale_after_realloc(void) {
    void *p = malloc(4);
    void *q = p;
    p = realloc(p, 8);
    *(int *)q = 1;
    free(p);
}

void bug_free_after_realloc(void) {
    void *p = malloc(4);
    void *q = p;
    p = realloc(p, 8);
    free(q);
    free(p);
}

void bug_leak(void) {
    void *p = malloc(4);
    *(int *)p = 1;
}