/* Compatibility regression fixture: common C17 and GNU-extension idioms,
 * memory-safe throughout. The suite requires zero findings here (the
 * false-positive gate for compatibility code). Prototypes keep the file
 * self-contained; the underscored typeof spelling is available in strict
 * C17 mode. */
void *malloc(unsigned long size);
void free(void *ptr);
void *realloc(void *ptr, unsigned long size);

struct point {
    int x;
    int y;
};

struct node {
    struct node *next;
    int value;
};

struct buf {
    unsigned long n;
    unsigned char data[];
};

struct flags {
    unsigned int a : 1;
    unsigned int b : 3;
};

#define DOUBLE(x) ((x) * 2)
#define CONCAT(a, b) a##b

_Static_assert(sizeof(int) >= 2, "int is at least 16 bit");

/* Designated initializers and compound literals. */
void clean_designated(void) {
    struct point p = {.x = 1, .y = 2};
    int tmp = *(int[]){7};
    (void)(p.x + tmp);
}

/* Union type punning. */
void clean_union_pun(void) {
    union bits {
        unsigned int u;
        float f;
    };
    union bits b;
    b.u = 1065353216u;
    (void)b.f;
}

/* goto-based cleanup chain. */
void clean_goto_cleanup(void) {
    int *a = (int *)malloc(4);
    int *b = 0;
    if (a == 0) {
        return;
    }
    b = (int *)malloc(4);
    if (b == 0) {
        goto fail_a;
    }
    *a = 1;
    *b = 2;
    free(b);
    free(a);
    return;
fail_a:
    free(a);
}

/* Ternary without allocation. */
void clean_ternary(int c) {
    int x = c ? 1 : 2;
    (void)x;
}

/* GNU statement expression. */
int clean_stmt_expr(void) {
    int r = ({
        int t = 5;
        t * 2;
    });
    return r;
}

/* GNU case ranges. */
int clean_case_ranges(int x) {
    switch (x) {
    case 1 ... 3:
        return 1;
    default:
        return 0;
    }
}

/* GNU typeof (underscored spelling: available in strict C17 mode). */
void clean_typeof(int x) {
    __typeof__(x) y = x;
    (void)y;
}

/* Switch fallthrough. */
int clean_fallthrough(int x) {
    int r = 0;
    switch (x) {
    case 1:
        r = 1;
        /* fallthrough */
    case 2:
        r = r + 1;
        break;
    default:
        break;
    }
    return r;
}

/* Flexible array member. */
void clean_flex(void) {
    struct buf *b = (struct buf *)malloc(sizeof(*b) + 4);
    if (b == 0) {
        return;
    }
    b->n = 4;
    b->data[0] = 1;
    free(b);
}

/* Bitfields. */
void clean_bitfields(struct flags *f) {
    f->a = 1;
    f->b = f->b + 1;
}

/* Member chains on a local. */
void clean_member_chain(void) {
    struct node n;
    struct node *p = &n;
    n.next = 0;
    n.value = 5;
    p->value = p->value + 1;
}

/* VLA. */
void clean_vla(int n) {
    int arr[n];
    arr[0] = 1;
    (void)arr[0];
}

/* Macro battery: function-like and token pasting. */
int CONCAT(clean_, value)(void) {
    return DOUBLE(21);
}

/* Ternary selecting between an allocation and NULL. */
void clean_ternary_alloc(int c) {
    int *p = c ? (int *)malloc(4) : 0;
    if (p != 0) {
        *p = 1;
        free(p);
    }
}

/* Allocation wrapped in a GNU statement expression. */
void clean_stmtexpr_alloc(void) {
    int *p = ({
        int *t = (int *)malloc(4);
        t;
    });
    if (p != 0) {
        *p = 1;
        free(p);
    }
}

/* Conditional replacement, then the replacement's own pointer is released:
 * on the paths without the replacement the pointer holds the original
 * allocation, on the replacement path it holds the successor — both valid
 * (the freed-pointer-adopts-the-successor discrimination). */
void clean_conditional_realloc_self(int c) {
    int *p = (int *)malloc(4);
    if (p == 0) {
        return;
    }
    if (c) {
        p = (int *)realloc(p, 8);
    }
    *p = 1;
    free(p);
}

/* Unconditional replacement, then the successor is released. */
void clean_unconditional_realloc_self(void) {
    int *p = (int *)malloc(4);
    if (p == 0) {
        return;
    }
    p = (int *)realloc(p, 8);
    *p = 1;
    free(p);
}