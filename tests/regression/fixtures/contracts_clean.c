/*
 * User-contract regression fixture: the clean lifecycle.
 *
 * my_alloc and my_free are external APIs modeled by user contracts loaded
 * from the test's configuration document: my_alloc has an owned return (its
 * result is a newly allocated resource) and my_free consumes its parameter
 * (the call releases the argument's resource). The clean fixture proves the
 * user contracts model the calls end to end — the allocation is tracked as a
 * resource and the release consumes it — so the program produces no
 * findings. The functions are declared but not defined, exactly as external
 * library calls appear in real code.
 */

char *my_alloc(void);
void my_free(void *);

void clean_user_lifecycle(void) {
    char *buffer = my_alloc();
    my_free(buffer);
}
