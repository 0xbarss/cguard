#include "eval_hdr.h"

int eval_run_main(void) {
    eval_item_t item = {
        .id = 8,
        .label = "demo",
    };
    return eval_worker_score(&item);
}
