#include <stddef.h>

typedef int (*cg_cmp_fn)(const void *lhs, const void *rhs);

struct cg_node {
    struct cg_node *next;
    void *payload;
    union {
        int tag_int;
        const char *tag_str;
    } meta;
};

typedef struct cg_node cg_node_t;

struct cg_ops {
    cg_cmp_fn compare;
};

static inline cg_node_t *node_next(const cg_node_t *node) {
    return node != NULL ? node->next : NULL;
}

int eval_compare_nodes(const cg_node_t *first, const cg_node_t *second, cg_cmp_fn cmp,
                       int (*direct_cb)(int)) {
    if (first == NULL || second == NULL || cmp == NULL || direct_cb == NULL) {
        return -1;
    }
    const cg_node_t *nxt = node_next(first);
    if (nxt == second) {
        return direct_cb(1);
    }
    return cmp(first->payload, second->payload);
}
