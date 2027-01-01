/*
 * Escape regression fixture: the thread-spawn side. An owned resource is
 * passed as the context argument of a thread-spawn call at an unmodeled
 * callee; the thread escape unlinks the function's exit leak, so the
 * memory-safety scan with the summaries linked finds nothing — while the
 * plain scan reports the unescaped leak the summaries suppress.
 */

#include <stdlib.h>

static void *worker(void *context) {
    (void)context;
    return 0;
}

int pthread_create(void **thread, void *attr, void *(*start)(void *), void *context);

void use_thread(void) {
    void *context = malloc(8);
    void *handle = 0;
    pthread_create(&handle, 0, worker, context);
    if (context != 0) {
        context = 0;
    }
}