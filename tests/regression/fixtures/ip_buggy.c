/* Cross-function buggy fixture: the summaries link the cross-function
    release (a consuming callee frees what the caller allocated), so the
    scenarios below fire even though the release happens in another
    function. Prototypes keep the file self-contained. */
void *malloc(unsigned long size);
void free(void *ptr);

void destroy_buffer(void *p) {
    free(p);
}

void bug_interproc_leak(void) {
    void *p = malloc(4);
    destroy_buffer(p);
    void *q = malloc(4);
    *(int *)q = 1;
}

void bug_interproc_uaf(void) {
    void *p = malloc(4);
    if (p) {
        destroy_buffer(p);
    }
    *(int *)p = 2;
}

void bug_interproc_uaf_same_block(void) {
    void *p = malloc(4);
    destroy_buffer(p);
    *(int *)p = 3;
}