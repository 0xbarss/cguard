#ifndef EVAL_HDR_H
#define EVAL_HDR_H

#ifndef EVAL_MACRO_VAL
#define EVAL_MACRO_VAL 1
#endif

typedef struct eval_item {
    int id;
    const char *label;
} eval_item_t;

int eval_worker_score(const eval_item_t *item);

#endif
