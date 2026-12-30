/* Core correctness fixture: every function is correct under the modeled
   semantics; the regression suite requires zero findings here. */
void *malloc(unsigned long size);
void free(void *ptr);
void *realloc(void *ptr, unsigned long size);

void clean_basic(void) {
    void *p = malloc(4);
    *(int *)p = 1;
    free(p);
}

void clean_conditional(int c) {
    void *p = malloc(4);
    if (c) {
        free(p);
    } else {
        free(p);
    }
}

void clean_loop(int n) {
    void *p = 0;
    for (int i = 0; i < n; i = i + 1) {
        p = malloc(4);
        *(int *)p = i;
        free(p);
    }
}

void clean_realloc(void) {
    void *p = malloc(4);
    p = realloc(p, 8);
    *(int *)p = 1;
    free(p);
}

void clean_wrapper(void *q) {
    free(q);
}

void clean_null_free(void) {
    void *p = malloc(4);
    free(p);
    free(0);
}

void clean_reassign_after_free(void) {
    void *p = malloc(4);
    void *q = malloc(4);
    free(p);
    p = q;
    *(int *)p = 1;
    free(q);
}