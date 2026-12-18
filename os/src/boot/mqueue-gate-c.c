#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <signal.h>
#include <signalfd.h>
#include <stdio.h>
#include <unistd.h>

static int test(void) {
    const char* name = "/stage8-queue";
    struct mq_attr attr = {.mq_maxmsg=3, .mq_msgsize=8};
    int fd = mq_open(name, O_CREAT | O_EXCL | O_RDWR | O_NONBLOCK, 0600U, &attr);
    if (fd < 0) return 1;
    if (mq_open(name, O_CREAT | O_EXCL | O_RDWR | O_NONBLOCK, 0600U, &attr) >= 0 ||
        errno != EEXIST) return 2;
    if (mq_send(fd, "a", 1, 5) || mq_send(fd, "b", 1, 9) || mq_send(fd, "c", 1, 9) ||
        mq_send(fd, "d", 1, 0) >= 0 || errno != EAGAIN) return 3;

    int child = fork(), status = -1;
    if (child < 0) return 4;
    if (!child) {
        int other = mq_open(name, O_RDWR | O_NONBLOCK);
        if (other < 0) _exit(6);
        char buf[8];
        unsigned p;
        char sequence[] = "bca";
        unsigned priority[] = {9, 9, 5};
        for (int i = 0; i < 3; ++i)
            if (mq_receive(other, buf, sizeof buf, &p) != 1 || buf[0] != sequence[i] ||
                p != priority[i]) _exit(7);
        if (mq_send(other, "r", 1, 11)) _exit(8);
        mq_close(other);
        mq_close(fd);
        _exit(0);
    }
    if (waitpid(child, &status, 0) != child || status) return 5;
    int ep = epoll_create1(0);
    struct epoll_event ev = {.events=EPOLLIN, .data=11}, result;
    if (ep < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev) ||
        epoll_wait(ep, &result, 1, 50) != 1 || result.data != 11) return 6;
    if (mq_unlink(name) || mq_open(name, O_RDWR | O_NONBLOCK) >= 0 || errno != ENOENT)
        return 7;
    unsigned p;
    char buf[8];
    if (mq_receive(fd, buf, sizeof buf, &p) != 1 || buf[0] != 'r' || p != 11 ||
        mq_receive(fd, buf, sizeof buf, NULL) >= 0 || errno != EAGAIN) return 8;
    if (epoll_wait(ep, &result, 1, 20) || epoll_ctl(ep, EPOLL_CTL_DEL, fd, NULL) ||
        mq_close(fd) || close(ep)) return 9;
    return 0;
}
static int test_wait(void) {
    const char* name = "/stage8-wait";
    struct mq_attr attr = {.mq_maxmsg=1, .mq_msgsize=8}, current, old;
    int fd = mq_open(name, O_CREAT | O_EXCL | O_RDWR, 0600U, &attr);
    if (fd < 0 || mq_getattr(fd, &current) || current.mq_flags || current.mq_curmsgs ||
        current.mq_maxmsg != 1 || current.mq_msgsize != 8) return 10;
    char buf[8];
    if (mq_receive_wait(fd, buf, sizeof buf, NULL, 25) >= 0 || errno != ETIMEDOUT) return 11;
    if (mq_send(fd, "a", 1, 3) || mq_getattr(fd, &current) || current.mq_curmsgs != 1) return 12;
    if (mq_send_wait(fd, "wrong", 5, 1, 25) >= 0 || errno != ETIMEDOUT) return 13;
    attr.mq_flags = O_NONBLOCK;
    if (mq_setattr(fd, &attr, &old) || old.mq_flags || old.mq_curmsgs != 1 ||
        mq_send(fd, "wrong", 5, 1) >= 0 || errno != EAGAIN) return 14;
    attr.mq_flags = 0;
    if (mq_setattr(fd, &attr, NULL)) return 15;
    int child = fork();
    if (child < 0) return 16;
    if (!child) {
        const struct timespec wait = {0, 90000000};
        if (nanosleep(&wait, NULL)) _exit(19);
        unsigned priority;
        if (mq_receive(fd, buf, sizeof buf, &priority) != 1 || buf[0] != 'a' ||
            priority != 3) _exit(20);
        if (mq_close(fd)) _exit(22);
        _exit(0);
    }
    if (mq_send_wait(fd, "b", 1, 9, 1500)) return 17;
    int status = -1;
    if (waitpid(child, &status, 0) != child || status) return 18;
    unsigned priority;
    if (mq_receive(fd, buf, sizeof buf, &priority) != 1 || buf[0] != 'b' ||
        priority != 9) return 23;
    child = fork();
    if (child < 0) return 24;
    if (!child) {
        const struct timespec wait = {0, 90000000};
        if (nanosleep(&wait, NULL) || mq_send(fd, "c", 1, 1) || mq_close(fd)) _exit(25);
        _exit(0);
    }
    if (mq_receive(fd, buf, sizeof buf, &priority) != 1 || buf[0] != 'c' || priority != 1 ||
        waitpid(child, &status, 0) != child || status) return 26;
    if (mq_unlink(name) || mq_close(fd)) return 27;
    return 0;
}

static volatile int interrupted;
static void on_term(int sig) { if (sig == SIGTERM) interrupted = 1; }

static int test_interrupt_and_exit(void) {
    struct mq_attr attr = {.mq_maxmsg=1, .mq_msgsize=8};
    int fd = mq_open("/stage8-interrupt", O_CREAT | O_EXCL | O_RDWR, 0600U, &attr);
    int ready = mq_open("/stage8-ready", O_CREAT | O_EXCL | O_RDWR, 0600U, &attr);
    if (fd < 0 || ready < 0) return 28;
    int child = fork();
    if (child < 0) return 29;
    if (!child) {
        if (signal(SIGTERM, on_term) == SIG_ERR || mq_send(ready, "r", 1, 0)) _exit(30);
        char buf[8];
        long ret = mq_receive_wait(fd, buf, sizeof buf, NULL, 2500);
        if (ret >= 0 || errno != EINTR || !interrupted) {
            printf("MQUEUE-GATE interrupted receive ret %d errno %d handled %d\n",
                   (int)ret, errno, interrupted);
            _exit(31);
        }
        /* Deliberately leave both inherited descriptors for normal exit. */
        _exit(0);
    }
    char buf[8];
    int status = -1;
    if (mq_receive_wait(ready, buf, sizeof buf, NULL, 1500) != 1 || buf[0] != 'r') return 32;
    /* Let the child enter receive after announcing handler readiness.
     * A signal delivered before receive can quite properly return first. */
    const struct timespec enter_wait = {0, 150000000};
    if (nanosleep(&enter_wait, NULL) || kill(child, SIGTERM)) return 33;
    if (waitpid(child, &status, 0) != child || status) {
        printf("MQUEUE-GATE interrupted child status %d\n", status);
        return 34;
    }
    if (mq_unlink("/stage8-interrupt") || mq_unlink("/stage8-ready") ||
        mq_close(fd) || mq_close(ready)) return 35;
    for (int i = 0; i < 20; ++i) {
        fd = mq_open("/stage8-gc", O_CREAT | O_EXCL | O_RDWR, 0600U, &attr);
        if (fd < 0) return 36;
        child = fork();
        if (child < 0) return 37;
        if (!child) _exit(0);
        if (waitpid(child, &status, 0) != child || status ||
            mq_unlink("/stage8-gc") || mq_close(fd)) return 38;
    }
    return 0;
}

static int test_notify(void) {
    struct mq_attr attr = {.mq_maxmsg=2, .mq_msgsize=8};
    struct sigevent event = {.sigev_notify=SIGEV_SIGNAL, .sigev_signo=SIGUSR1};
    int fd = mq_open("/stage8-notify", O_CREAT | O_EXCL | O_RDWR | O_NONBLOCK, 0600U, &attr);
    if (fd < 0 || mq_notify(fd, &event) >= 0 || errno != EINVAL) return 39;
    sigset_t mask;
    if (sigemptyset(&mask) || sigaddset(&mask, SIGUSR1) || sigprocmask(SIG_BLOCK, &mask, NULL))
        return 40;
    int sfd = signalfd(-1, &mask, SFD_NONBLOCK);
    if (sfd < 0 || mq_notify(fd, &event) ||
        mq_notify(fd, &event) >= 0 || errno != EBUSY) return 41;
    int child = fork(), status = -1;
    if (child < 0) return 42;
    if (!child) _exit(mq_send(fd, "a", 1, 0) || mq_send(fd, "b", 1, 0));
    if (waitpid(child, &status, 0) != child || status) return 43;
    struct signalfd_siginfo info;
    if (read(sfd, &info, sizeof info) != sizeof info || info.ssi_signo != SIGUSR1 ||
        read(sfd, &info, sizeof info) >= 0 || errno != EAGAIN) return 44;
    char buf[8];
    if (mq_receive(fd, buf, sizeof buf, NULL) != 1 || mq_receive(fd, buf, sizeof buf, NULL) != 1 ||
        mq_notify(fd, &event) || mq_notify(fd, NULL) ||
        mq_send(fd, "c", 1, 0) || read(sfd, &info, sizeof info) >= 0 || errno != EAGAIN)
        return 45;
    if (mq_unlink("/stage8-notify") || mq_close(fd) || close(sfd) ||
        sigprocmask(SIG_UNBLOCK, &mask, NULL)) return 46;
    return 0;
}

int main(void) {
    int step = test();
    if (!step) step = test_wait();
    if (!step) step = test_interrupt_and_exit();
    if (!step) step = test_notify();
    if (step) printf("MQUEUE-GATE FAIL %d\n", step);
    else puts("MQUEUE-GATE PASS");
    return step;
}
