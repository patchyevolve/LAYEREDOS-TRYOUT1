#include <signalfd.h>
#include <signal.h>
#include <errno.h>
#include "syscall.h"

__sighandler_t signal(int sig, __sighandler_t handler) {
    struct sigaction new_act;
    struct sigaction old_act;
    new_act.sa_handler = handler;
    new_act.sa_flags = 0;
    new_act.sa_restorer = 0;
    long ret = __syscall3(SYS_SIGACTION, sig, (long)&new_act, (long)&old_act);
    if (ret < 0) { errno = (int)(-ret); return SIG_ERR; }
    return old_act.sa_handler;
}

int sigaction(int sig, const struct sigaction* act, struct sigaction* oldact) {
    long ret = __syscall3(SYS_SIGACTION, sig, (long)act, (long)oldact);
    if (ret < 0) { errno = (int)(-ret); return -1; }
    return 0;
}

int sigemptyset(sigset_t* mask) {
    if (!mask) { errno = EINVAL; return -1; }
    *mask = 0;
    return 0;
}

int sigaddset(sigset_t* mask, int sig) {
    if (!mask || sig < 1 || sig > 64) { errno = EINVAL; return -1; }
    *mask |= 1ULL << (sig - 1);
    return 0;
}

int sigprocmask(int how, const sigset_t* mask, sigset_t* old) {
    long ret = __syscall3(SYS_SERVICE_SIGMASK, how, (long)mask, (long)old);
    if (ret < 0) { errno = (int)-ret; return -1; }
    return (int)ret;
}

int signalfd(int fd, const sigset_t* mask, int flags) {
    long ret = __syscall3(SYS_SIGNALFD, fd, (long)mask, flags);
    if (ret < 0) { errno = (int)-ret; return -1; }
    return (int)ret;
}
