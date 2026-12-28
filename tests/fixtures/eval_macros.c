#include <stddef.h>

#define DECLARE_PTR(name, type) type *name = NULL

#define SWAP_PTR(first, second)                                                                    \
    do {                                                                                           \
        void *tmp_swap = (first);                                                                  \
        (first) = (second);                                                                        \
        (second) = tmp_swap;                                                                       \
    } while (0)

#define MAKE_GETTER(prefix, type)                                                                  \
    static inline type prefix##_get(const type *ptr) {                                             \
        return ptr != NULL ? *ptr : (type)0;                                                       \
    }

MAKE_GETTER(int, int)

#ifdef ENABLE_EXTRA
int extra_fn(int val) {
    return val + 1;
}
#endif

int macro_user(void *lhs, void *rhs) {
    DECLARE_PTR(buf, char);
    SWAP_PTR(lhs, rhs);
    int sample = 7;
    int got = int_get(&sample);
    return (buf == NULL) ? got : 0;
}
