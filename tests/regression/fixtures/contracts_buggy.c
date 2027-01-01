/*
 * User-contract regression fixture: the leak.
 *
 * my_alloc is modeled by a user contract with an owned return, so its result
 * is a tracked resource. The buggy function never releases that resource, so
 * the analysis reports a leak at the allocation call site. This fixture is
 * the proof that the user contract is actually applied by the analysis: with
 * the contract registry loaded, my_alloc() is an allocation primitive and its
 * unreleased result is a leak; without it, my_alloc would be an unknown
 * external call and no resource (and no finding) would exist.
 */

char *my_alloc(void);
void my_free(void *);

void bug_user_leak(void) {
    char *buffer = my_alloc();
    (void)buffer;
}
