#include <errno.h>
#include <signalfd.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/time.h>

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

static int blocking(void) {
    sigset_t both,child_only,original;
    struct signalfd_siginfo data;
    if (sigemptyset(&both) || sigemptyset(&child_only) || sigaddset(&both,SIGTERM) ||
        sigaddset(&both,SIGCHLD) || sigaddset(&child_only,SIGCHLD) ||
        sigprocmask(SIG_BLOCK,&both,&original)) return 21;
    int probe=signalfd(-1,&both,SFD_NONBLOCK);
    if (probe<0 || kill(getpid(),SIGTERM) || signalfd(probe,&child_only,0)!=probe ||
        read(probe,&data,sizeof data)>=0 || errno!=EAGAIN ||
        signalfd(probe,&both,0)!=probe || read(probe,&data,sizeof data)!=sizeof data ||
        data.ssi_signo!=SIGTERM || close(probe)) return 22;
    int fd=signalfd(-1,&child_only,0),status=-1;
    if (fd<0) return 23;
    int child=fork();
    if (child<0) return 24;
    if (!child) {
        const struct timespec pause={0,65000000};
        if (nanosleep(&pause,NULL)) _exit(90);
        _exit(23);
    }
    if (read(fd,&data,sizeof data)!=sizeof data || data.ssi_signo!=SIGCHLD ||
        waitpid(child,&status,0)!=child || status!=23 || close(fd) ||
        sigprocmask(SIG_SETMASK,&original,NULL) || was_delivered) return 25;
    return 0;
}

int main(void) {
    int step = check();
    if (!step) step=blocking();
    if (step) printf("SIGNALFD-GATE FAIL %d\n", step);
    else puts("SIGNALFD-GATE PASS");
    return step;
}
