#include <stdlib.h>

struct account {
    int id;
    double balance;
    char *owner;
};

int clamp_value(int value, int low, int high) {
    if (value < low) {
        return low;
    }
    if (value > high) {
        return high;
    }
    return value;
}

int sum_buffers(const int *values, int count) {
    int total = 0;
    for (int idx = 0; idx < count; ++idx) {
        total += values[idx];
    }
    return total;
}

struct account *make_account(int id, char *owner) {
    struct account *account = (struct account *)malloc(sizeof(struct account));
    if (account == NULL) {
        return NULL;
    }
    account->id = id;
    account->balance = 0.0;
    account->owner = owner;
    return account;
}

void release_account(struct account *account) {
    if (account != NULL) {
        free(account->owner);
        free(account);
    }
}

int switch_demo(int mode) {
    int result = 0;
    switch (mode) {
    case 1:
        result = 10;
        break;
    case 2:
    case 3:
        result = 20;
        break;
    default:
        result = 30;
        break;
    }
    return result;
}

int goto_demo(int flag) {
    int result = 0;
    if (flag < 0) {
        goto bail;
    }
    result = 1;
bail:
    return result;
}

int while_demo(const char *msg) {
    const char *tag = "ready";
    int count = 0;
    while (count < 3) {
        count += 1;
    }
    (void)tag;
    (void)msg;
    return count;
}

int unsupported_demo(int flag) {
    int total = 0;
    do {
        total += 1;
    } while (0);
    total = flag ? total : 0;
    return total;
}
