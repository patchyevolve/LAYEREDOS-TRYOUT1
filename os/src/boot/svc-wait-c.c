#include <stdio.h>
#include <errno.h>
#include <unistd.h>

static int check(void) {
    int fds[2], status = -1;
    if (pipe(fds)) return 1;
    int pid = fork();
    if (pid < 0) return 2;
    if (!pid) {
        char byte = 0;
        /* The parent must release this child after probing WNOHANG. */
        int ok = read(fds[0], &byte, 1) == 1 && byte == 'X';
        close(fds[0]); close(fds[1]);
        _exit(ok ? 23 : 24);
    }
    if (waitpid(pid, &status, WNOHANG) != 0 || status != -1) return 3;
    if (waitpid(-1, &status, WNOHANG) != 0 || status != -1) return 8;
    if (waitpid(getppid(), &status, WNOHANG) >= 0) return 4;
    if (write(fds[1], "X", 1) != 1) return 5;
    if (waitpid(pid, &status, 0) != pid || status != 23) return 6;
    close(fds[0]); close(fds[1]);
    if (waitpid(pid, &status, WNOHANG) >= 0) return 7;
    if (waitpid(-1, &status, WNOHANG) >= 0) return 9;
    /* Exceed the process-table slot count. */
    for (int i = 0; i < 270; ++i) {
        int child = fork();
        if (child < 0) { printf("WAIT-GATE fork errno %d at %d\n", errno, i); return 10; }
        if (!child) _exit(i % 29);
        status = -1;
        if (waitpid(-1, &status, 0) != child || status != i % 29) return 11;
    }
    if (waitpid(-1, NULL, WNOHANG) >= 0) return 12;
    return 0;
}

int main(void) {
    int step = check();
    if (step) printf("WAIT-GATE FAIL step %d\n", step);
    else puts("WAIT-GATE PASS");
    return step;
}
