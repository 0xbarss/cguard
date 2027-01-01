/* Lifetime regression fixture: each function carries one defect the
   reference-lifetime analysis reports: a returned pointer to local storage
   (a native C lifetime defect), plus non-lexical borrow scenarios —
   lexically conflicting patterns whose borrows end at their last use.
   Prototypes keep the file self-contained. */
void *malloc(unsigned long size);
void free(void *ptr);

/* The returned pointer references the local `value`: its lifetime ends at
   the function's exit (direct address-of resolution). The pragma silences
   the compiler's own warning so the fixture parses without diagnostics;
   the returned-address defect is exactly what CGuard must report. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-stack-address"
int *lif_bad_local(void) {
    int value = 10;
    return &value;
}
#pragma clang diagnostic pop

/* The returned pointer references the local `value` through the alias
   `view` (set-based resolution). */
int *lif_bad_via_alias(void) {
    int value = 20;
    int *view = &value;
    return view;
}

/* The view borrow ends at its last use (the read): the later write does
   not overlap it under the non-lexical model (the lexical model still
   records the pair). */
void lif_nll_terminated(void) {
    int *data = malloc(4);
    int *view = data;
    int value = *view;
    *data = value;
    free(data);
    (void)value;
}

/* A write in one branch and a write after the merge: `data` is still live
   at the tail write (the free that follows), so the may-overlap survives
   the non-lexical model; the terminated pair above is what it drops. */
void lif_nll_cross(int flag) {
    int *data = malloc(4);
    int *alias = data;
    if (flag) {
        *data = 10;
    }
    *alias = 20;
    free(data);
}