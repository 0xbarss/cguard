#include "eval_hdr.h"

#include <stddef.h>

int eval_worker_score(const eval_item_t *item) {
    if (item == NULL) {
        return 0;
    }
    return item->id + EVAL_MACRO_VAL;
}
