#include <mqueue.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <unistd.h>
#include "syscall.h"

static long result(long ret) {
    if (ret >= 0) return ret;
    errno = (int)-ret;
    return -1;
}

mqd_t mq_open(const char* name, int flags, ...) {
    unsigned mode = 0;
    const struct mq_attr* attr = NULL;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, unsigned int);
        attr = va_arg(ap, const struct mq_attr*);
        va_end(ap);
    }
    return (int)result(__syscall5(SYS_MQ_OPEN, (long)name, flags, mode, (long)attr, 0));
}
int mq_close(mqd_t fd) { return close(fd); }
int mq_unlink(const char* name) { return (int)result(__syscall1(SYS_MQ_UNLINK, (long)name)); }
int mq_send(mqd_t fd, const char* msg, size_t length, unsigned priority) {
    return (int)result(__syscall5(SYS_MQ_SEND, fd, (long)msg, length, priority, 0));
}
ssize_t mq_receive(mqd_t fd, char* msg, size_t length, unsigned* priority) {
    return (ssize_t)result(__syscall5(SYS_MQ_RECEIVE, fd, (long)msg, length, (long)priority, 0));
}

int mq_getattr(mqd_t fd, struct mq_attr* attr) {
    return (int)result(__syscall3(SYS_MQ_ATTR, fd, 0, (long)attr));
}
int mq_setattr(mqd_t fd, const struct mq_attr* attr, struct mq_attr* old) {
    return (int)result(__syscall3(SYS_MQ_ATTR, fd, (long)attr, (long)old));
}
int mq_send_wait(mqd_t fd, const char* msg, size_t length, unsigned priority, unsigned wait_ms) {
    return (int)result(__syscall5(SYS_MQ_SEND_WAIT, fd, (long)msg, length, priority, wait_ms));
}
ssize_t mq_receive_wait(mqd_t fd, char* msg, size_t length, unsigned* priority, unsigned wait_ms) {
    return (ssize_t)result(__syscall5(SYS_MQ_RECEIVE_WAIT, fd, (long)msg, length, (long)priority, wait_ms));
}

int mq_notify(mqd_t fd, const struct sigevent* event) {
    if (event && (event->sigev_notify != SIGEV_SIGNAL || event->sigev_signo != SIGUSR1)) {
        errno = EINVAL;
        return -1;
    }
    return (int)result(__syscall2(SYS_MQ_NOTIFY, fd, event ? event->sigev_signo : 0));
}
