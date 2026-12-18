#include <errno.h>
#include <signalfd.h>
#include <stdio.h>
#include <unistd.h>

static volatile int was_delivered;
static void on_sigterm(int sig) { if (sig == SIGTERM) was_delivered = 1; }

static int check(void) {
    sigset_t blocked, old;
    if (sigemptyset(&blocked) || sigaddset(&blocked, SIGTERM) ||
        sigaddset(&blocked, SIGCHLD) || sigprocmask(SIG_BLOCK, &blocked, &old) ||
        signal(SIGTERM, on_sigterm) == SIG_ERR) return 1;
    int fd = signalfd(-1, &blocked, SFD_NONBLOCK), ep = epoll_create1(0);
    struct signalfd_siginfo info;
    struct epoll_event ev = {.events=EPOLLIN, .data=13}, result;
    if (fd < 0 || ep < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev) ||
        read(fd, &info, sizeof info) >= 0 || errno != EAGAIN) return 2;
    if (kill(getpid(), SIGTERM) || was_delivered ||
        epoll_wait(ep, &result, 1, 200) != 1 || result.data != 13 ||
        read(fd, &info, sizeof info) != sizeof info || info.ssi_signo != SIGTERM)
        return 3;
    int child = fork(), status = -1;
    if (child < 0) return 4;
    if (!child) { close(fd); close(ep); _exit(19); }
    if (epoll_wait(ep, &result, 1, 1000) != 1 ||
        read(fd, &info, sizeof info) != sizeof info || info.ssi_signo != SIGCHLD ||
        waitpid(child, &status, 0) != child || status != 19) return 5;
    if (epoll_wait(ep, &result, 1, 20) || sigprocmask(SIG_SETMASK, &old, NULL) ||
        was_delivered || epoll_ctl(ep, EPOLL_CTL_DEL, fd, NULL) || close(fd) || close(ep))
        return 6;
    return 0;
}

int main(void) {
    int step = check();
    if (step) printf("SIGNALFD-GATE FAIL %d\n", step);
    else puts("SIGNALFD-GATE PASS");
    return step;
}
