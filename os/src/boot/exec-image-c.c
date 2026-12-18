#include <stdio.h>
#include <unistd.h>

static int spawn(char* path) {
    int child = fork(), status = -1;
    if (child < 0) return 1;
    if (!child) {
        char* const argv[] = {path, "worker task", "", NULL};
        char* const envp[] = {"WORKER=ready", NULL};
        execve(path, argv, envp);
        _exit(41);
    }
    if (waitpid(child, &status, 0) != child || status != 23) {
        printf("exec child %s status %d\n", path, status);
        return 2;
    }
    return 0;
}
int main(void) {
    char* const args[] = {"/bad-native", NULL};
    if (execve(args[0], args, NULL) >= 0) return 1;
    if (spawn("/exec-child.elf") || spawn("/exec-dyn.elf")) return 2;
    puts("EXEC IMAGE PASS");
    return 0;
}
