#include <stdio.h>
#include <string.h>
int main(int argc, char **argv, char **env) {
    if (argc != 4 || !argv || !env || *env || argv[4] ||
        (strcmp(argv[0], "/argv-gate.elf") && strcmp(argv[0], "/argv-dyn.elf")) || strcmp(argv[1], "install") ||
        strcmp(argv[2], "sample package") || strcmp(argv[3], "")) {
        printf("ARGV-GATE FAIL argc=%d\n", argc);
        return 1;
    }
    puts("ARGV-GATE PASS");
    return 0;
}
