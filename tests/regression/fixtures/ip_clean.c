/* Cross-function clean fixture: ownership transfers across call sites are
   inferred from the function bodies (a factory returning a new allocation, a
   consumer releasing its parameter, a forwarding wrapper), so every pattern
   here is correct under the modeled semantics and requires zero findings. */
void *malloc(unsigned long size);
void free(void *ptr);
char *strdup(const char *s);
void *memcpy(void *dst, const void *src, unsigned long n);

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

/* An out-parameter factory: the allocation is stored into the caller's
   object, so it escapes through the parameter and the factory's own exit
   sees no leak. */
void create_slot(void **slot) {
    *slot = malloc(64);
}

void clean_slot_user(void) {
    void *p = 0;
    create_slot(&p);
    free(p);
}

/* A dispatch through a function pointer bound within the body resolves to
   its target: the parameter releases through the call. */
void dispatch_clean(void *p) {
    void (*fp)(void *) = destroy_buffer;
    fp(p);
}

void clean_indirect_user(void) {
    void *p = malloc(4);
    dispatch_clean(p);
}

/* A recursive consumer: the self call forwards once the body-local frees are
   known (the component iteration reaches the fixed point). */
void release_pair(void *a, void *b, int again) {
    if (again) {
        release_pair(a, b, 0);
    }
    free(a);
    free(b);
}

void clean_recurse_user(void) {
    void *p = malloc(4);
    void *q = malloc(4);
    release_pair(p, q, 0);
}

/* An unbound function pointer stays unresolved: the call records its
   uncertainty and fabricates no consumption, so the caller's own release
   below is the only release (and no false finding follows). */
void take_unknown(void (*fp)(void *), void *p) {
    fp(p);
}

void clean_unresolved_user(void) {
    void *p = malloc(4);
    take_unknown(0, p);
    free(p);
}

/* A library model: the strdup result carries a resource identity (the
   contract's owned return), and the caller releases it. */
void clean_strdup_user(void) {
    char *p = strdup("buffer");
    *(int *)p = 1;
    free(p);
}

/* A borrow model: memcpy's pointer parameters are borrowed, so the caller's
   resources neither escape to nor are consumed by the call. */
void clean_memcpy_user(void) {
    void *a = malloc(8);
    void *b = strdup("xy");
    memcpy(a, b, 2);
    free(a);
    free(b);
}