#include "cguard/cli.h"

int main(int argc, char **argv) {
    return (int)cg_cli_run(argc, (const char *const *)argv, stdout, stderr);
}
