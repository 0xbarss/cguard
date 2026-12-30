/* Cross-function clean fixture: ownership transfers across call sites are
   inferred from the function bodies (a factory returning a new allocation, a
   consumer releasing its parameter, a forwarding wrapper), so every pattern
   here is correct under the modeled semantics and requires zero findings. */
void *malloc(unsigned long size);
void free(void *ptr);

void *create_buffer(void) {
    return malloc(64);
}

void destroy_buffer(void *p) {
    free(p);
}

void clean_user(void) {
    void *p = create_buffer();
    *(int *)p = 1;
    destroy_buffer(p);
}

void clean_owner(void) {
    void *p = malloc(64);
    *(int *)p = 1;
    destroy_buffer(p);
}

void clean_forward(void *p) {
    destroy_buffer(p);
}

void clean_forward_caller(void) {
    void *p = malloc(64);
    clean_forward(p);
}

void *dup_buffer(void) {
    return create_buffer();
}

void clean_dup_user(void) {
    void *p = dup_buffer();
    *(int *)p = 1;
    destroy_buffer(p);
}

/* A factory whose allocation flows out through a local copy: the resource
   escapes via the return, so the factory's own exit sees no leak. */
void *create_copy(void) {
    void *p = malloc(4);
    return p;
}

void clean_copy_user(void) {
    void *p = create_copy();
    *(int *)p = 1;
    destroy_buffer(p);
}