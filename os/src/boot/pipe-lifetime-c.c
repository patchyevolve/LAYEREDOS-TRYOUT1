#include <stdio.h>
#include <unistd.h>

static int wait_ok(int child) {
    int code = -1;
    return child > 0 && waitpid(child, &code, 0) == child && !code;
}

int main(void) {
    int p[2];
    char ch = 0;
    if (pipe(p) || dup2(p[1], 20) != 20 || close(p[1])) return 1;
    int child = fork();
    if (!child) {
        if (close(20) || read(p[0], &ch, 1) != 1 || ch != 'P' ||
            read(p[0], &ch, 1) != 0) _exit(2);
        _exit(0);
    }
    if (child < 0 || close(p[0]) || write(20, "P", 1) != 1 ||
        close(20) || !wait_ok(child)) return 3;

    if (pipe(p) || close(p[0]) || write(p[1], "X", 1) >= 0 || close(p[1]))
        return 4;

    if (pipe(p)) return 5;
    child = fork();
    if (!child) {
        if (close(p[1]) || read(p[0], &ch, 1) != 0) _exit(6);
        _exit(0);
    }
    if (child < 0 || close(p[0])) return 7;
    const struct timespec settle = {0, 25000000};
    if (nanosleep(&settle, NULL)) return 9;
    if (close(p[1]) || !wait_ok(child)) return 8;
    puts("PIPE LIFETIME PASS");
    return 0;
}
