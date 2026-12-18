#include <errno.h>
#include <fcntl.h>
#include <service_event.h>
#include <stdio.h>
#include <unistd.h>

#define PATH "/tmp/ev-fs-gate"

static unsigned long long fingerprint(const char *s) {
    unsigned long long hash = 14695981039346656037ULL;
    while (*s) hash = (hash ^ (unsigned char)*s++) * 1099511628211ULL;
    return hash;
}

static int receive(int fd, struct service_event *event, int timeout) {
    struct epoll_event interest = {.events = EPOLLIN, .data = fd}, ready;
    int ep = epoll_create1(0);
    if (ep < 0) return -1;
    int armed = epoll_ctl(ep, EPOLL_CTL_ADD, fd, &interest);
    int count = armed ? -1 : epoll_wait(ep, &ready, 1, timeout);
    close(ep);
    if (count != 1 || !(ready.events & EPOLLIN) || ready.data != (unsigned)fd) return -1;
    return read(fd, event, sizeof *event) == sizeof *event ? 0 : -1;
}

static int create(void) {
    int fd = open(PATH, O_WRONLY | O_CREAT | O_EXCL, 0600);
    return fd < 0 ? -1 : close(fd);
}

static int record(int fd, unsigned expected) {
    struct service_event e;
    return receive(fd, &e, 4000) || e.type != OP_EVENT_FS_NAME ||
        e.data[0] != expected || e.data[1] != 1 || e.data[2] != fingerprint(PATH) ||
        e.data[3] != 0;
}

static int activity_gate(void) {
    if (getpid() != 1 || geteuid()) return 1;
    if (service_event_open(OP_EVENT_ACTIVITY | OP_EVENT_PROCESS_EXIT, OP_EVENT_SYSTEM) >= 0)
        return 2;
    int first = service_event_open(OP_EVENT_FS_NAME, OP_EVENT_SYSTEM);
    int second = service_event_open(OP_EVENT_FS_NAME, OP_EVENT_SYSTEM);
    int proc = service_event_open(OP_EVENT_PROCESS_EXIT, OP_EVENT_SYSTEM);
    if (first < 0 || second < 0 || proc < 0) return 3;
    if (create() || record(first, OP_FS_CREATE) || record(second, OP_FS_CREATE)) return 4;
    if (create() == 0) return 5;
    struct service_event empty;
    if (read(first, &empty, sizeof empty) >= 0 || errno != EAGAIN) return 6;
    if (unlink(PATH) || record(first, OP_FS_REMOVE) || record(second, OP_FS_REMOVE)) return 7;
    if (close(second)) return 8;
    pid_t child = fork();
    if (!child) {
        struct service_event e;
        if (service_event_open(OP_EVENT_ACTIVITY, OP_EVENT_SYSTEM) >= 0 ||
            service_event_open(OP_EVENT_ACTIVITY, 0) >= 0 ||
            read(first, &e, sizeof e) >= 0) _exit(43);
        _exit(42);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child || status != 42) return 9;
    for (int i = 0; i < 40; ++i) if (create() || unlink(PATH)) return 10;
    struct service_event e;
    if (receive(first, &e, 3000) || e.type || e.data[0] != 16) return 11;
    if (record(first, OP_FS_CREATE)) return 12;
    if (receive(proc, &e, 3000) || e.type != OP_EVENT_PROCESS_EXIT ||
        e.data[0] != (unsigned long long)child || e.data[1] != 1 || e.data[2] != 42)
        return 13;
    if (close(proc) || close(first)) return 14;
    puts("ACTIVITY PASS filesystem, independent readers, overrun and permissions");

    int link = service_event_open(OP_EVENT_DEVICE_LINK, OP_EVENT_SYSTEM);
    if (link < 0) return 15;
    puts("ACTIVITY LINK READY");
    for (int i = 0; i < 2; ++i) {
        if (receive(link, &e, 16000) || e.type != OP_EVENT_DEVICE_LINK ||
            e.data[0] != OP_DEVICE_ETH0 || e.data[1] != (unsigned)i) return 16+i;
        puts(i ? "ACTIVITY LINK UP" : "ACTIVITY LINK DOWN");
    }
    if (close(link)) return 18;
    return 0;
}

int main(void) {
    int status = activity_gate();
    if (status) printf("ACTIVITY FAIL %d\n", status);
    else puts("ACTIVITY ALL PASS");
    const struct timespec delay = {0, 100000000};
    for (;;) nanosleep(&delay, NULL);
}
