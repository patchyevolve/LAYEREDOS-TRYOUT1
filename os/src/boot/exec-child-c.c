#include <stdio.h>
#include <string.h>
int main(int argc, char** argv, char** envp) {
    if (argc != 3 || !argv || !envp || argv[3] || envp[1] ||
        strcmp(argv[1], "worker task") || strcmp(argv[2], "") ||
        !envp[0] || strcmp(envp[0], "WORKER=ready")) return 31;
    puts("EXEC CHILD PASS");
    return 23;
}
