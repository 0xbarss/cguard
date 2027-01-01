/*
 * Fixture for global-variable lowering: file-scope variables and in-function
 * references, including a local shadowing a global of the same name.
 */

static int shared_counter;
char *shared_buffer;

int bump_counter(int delta) {
    shared_counter = shared_counter + delta;
    return shared_counter;
}

int shadow_counter(void) {
    int shared_counter = 5;
    return shared_counter;
}

void store_buffer(char *buffer) {
    shared_buffer = buffer;
}
