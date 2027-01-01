/*
 * Escape regression fixture: the clean side. Resources escape into global
 * storage, into the field slot of an object that leaves with the caller, and
 * into a callback registration at an unmodeled callee; every escape unlinks
 * the function's exit leak, so the memory-safety scan with the summaries
 * linked finds nothing — while the plain scan reports the three unescaped
 * leaks the summaries suppress.
 */

#include <stdlib.h>

static char *shared_buffer;

struct box {
    char *data;
    int used;
};

static void on_event(void) {
}

void register_handler(void (*handler)(void), void *context);

void store_globally(void) {
    shared_buffer = malloc(16);
    if (shared_buffer != 0) {
        shared_buffer[0] = 0;
    }
}

struct box *make_box(void) {
    struct box *box = malloc(sizeof(struct box));
    if (box == 0) {
        return 0;
    }
    box->data = malloc(8);
    box->used = 1;
    return box;
}

void use_callback(void) {
    void *context = malloc(8);
    register_handler(on_event, context);
}
