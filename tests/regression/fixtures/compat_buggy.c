/* Compatibility regression fixture (negative cases): defects reachable
 * through compatibility-adjacent expression shapes — cast chains, struct
 * members, and the stale-alias shape of the conditional-replacement idiom
 * (the discrimination the cross-block replaced-release check makes:
 * releasing the stale alias still fires). Prototypes keep the file
 * self-contained. The intentional stack-free pattern draws the compiler's
 * -Wfree-nonheap-object, as the memory-safety buggy fixture's does. */
void *malloc(unsigned long size);
void free(void *ptr);
void *realloc(void *ptr, unsigned long size);

struct node {
    struct node *next;
    int value;
};

/* Invalid free of stack storage through a cast chain. */
void bug_invalid_free_cast(void) {
    int x = 0;
    free((void *)&x);
}

/* Stale alias after a conditional replacement: on the replacement path the
 * alias references the moved allocation, and the replacement's successor is
 * never released (the successor leaks on that path). */
void bug_stale_after_conditional_realloc(int c) {
    int *p = (int *)malloc(4);
    int *q = p;
    if (p == 0) {
        return;
    }
    if (c) {
        p = (int *)realloc(p, 8);
    }
    free(q);
}

/* Use-after-free through a struct member write. */
void bug_uaf_field(void) {
    struct node *n = (struct node *)malloc(sizeof(*n));
    if (n == 0) {
        return;
    }
    n->value = 1;
    free(n);
    n->value = 2;
}