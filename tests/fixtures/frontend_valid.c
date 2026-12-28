int global_count = 0;

int sum_ptr(const int *values, int count) {
    int total = 0;
    if (values == 0) {
        return 0;
    }
    for (int idx = 0; idx < count; ++idx) {
        total += values[idx];
    }
    return total;
}
