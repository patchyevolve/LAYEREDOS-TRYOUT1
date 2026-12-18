#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int check_child(char **args) {
    int ep = atoi(args[1]), keep = atoi(args[2]), pipe_end = atoi(args[3]);
    int replaced = atoi(args[4]), marked = atoi(args[5]), stable = atoi(args[6]);
    char byte;
    if (fcntl(ep, F_GETFD, 0) >= 0 || errno != EBADF) return 7;
    if (fcntl(marked, F_GETFD, 0) >= 0 || errno != EBADF) return 8;
    if (fcntl(stable, F_GETFD, 0) >= 0 || errno != EBADF) return 9;
    struct epoll_event out;
    if (fcntl(keep, F_GETFD, 0) || epoll_wait(keep, &out, 1, 0) ||
        fcntl(replaced, F_GETFD, 0) || epoll_wait(replaced, &out, 1, 0)) return 10;
    /* The writer was closed by exec, so the unmarked reader reaches EOF. */
    if (read(pipe_end, &byte, 1) != 0) return 11;
    return 0;
}

static int check_parent(void) {
    if (epoll_create1(16) >= 0 || errno != EINVAL) return 1;
    int ep = epoll_create1(EPOLL_CLOEXEC), stable = open("/version.txt", O_RDONLY | O_CLOEXEC);
    int p[2];
    if (ep < 0 || stable < 0 || pipe(p)) return 2;
    if (fcntl(ep, F_GETFD, 0) != FD_CLOEXEC || fcntl(stable, F_GETFD, 0) != FD_CLOEXEC ||
        fcntl(p[1], F_SETFD, FD_CLOEXEC) || dup2(ep, ep) != ep ||
        fcntl(ep, F_GETFD, 0) != FD_CLOEXEC) return 3;
    int keep = fcntl(ep, F_DUPFD, 12), replaced = dup(ep);
    if (keep < 0 || replaced < 0 || fcntl(replaced, F_SETFD, FD_CLOEXEC) ||
        dup2(ep, replaced) != replaced || fcntl(replaced, F_GETFD, 0) ||
        fcntl(keep, F_GETFD, 0)) return 4;
    if (execve("/nonexistent-cloexec-fixture.elf", NULL, NULL) >= 0 ||
        fcntl(ep, F_GETFD, 0) != FD_CLOEXEC || fcntl(p[1], F_GETFD, 0) != FD_CLOEXEC) return 5;

    char text[6][12];
    int ids[6] = {ep, keep, p[0], replaced, p[1], stable};
    char *args[8] = {"/cloexec-gate.elf"};
    for (int i = 0; i < 6; ++i) {
        snprintf(text[i], sizeof text[i], "%d", ids[i]);
        args[i+1] = text[i];
    }
    execve(args[0], args, NULL);
    return 6;
}

int main(int argc, char **args) {
    int step = argc == 7 ? check_child(args) : check_parent();
    if (step) printf("CLOEXEC-GATE FAIL %d\n", step);
    else puts("CLOEXEC-GATE PASS");
    return step;
}
