/*
 * Escape regression fixture: the buggy side. The field-stored resource's
 * base is released inside the function and never escapes, so the field slot
 * dies with it and the stored resource keeps its leak finding. The global
 * store and the callback registration on the other hand record escapes and
 * unlink their leaks: the only finding is the field-stored leak (the plain
 * scan additionally reports the two suppressed leaks).
 */

#include <stdlib.h>

static char *scratch;

struct box {
    char *data;
    int used;
};

static void on_event(void) {
}

void register_handler(void (*handler)(void), void *context);

void leak_field_data(void) {
    struct box *box = malloc(sizeof(struct box));
    if (box == 0) {
        return;
    }
    box->data = malloc(8);
    box->used = 1;
    free(box);
}

void keep_globally(void) {
    scratch = malloc(16);
    if (scratch != 0) {
        scratch[0] = 0;
    }
}

void keep_callback(void) {
    void *context = malloc(8);
    register_handler(on_event, context);
}
