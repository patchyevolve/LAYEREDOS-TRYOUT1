#include <child_event.h>
#include <errno.h>
#include <eventfd.h>
#include <service_event.h>
#include <stdio.h>
#include <unistd.h>

static int test(void) {
    struct child_event ev;
    int status = -1;
    if (child_event_next(0, &ev) != 0) return 1;
    int pid = fork();
    if (pid < 0) return 2;
    if (!pid) {
        int grand = fork();
        if (grand < 0) _exit(31);
        if (!grand) _exit(17);
        if (waitpid(grand, &status, 0) != grand || status != 17 ||
            child_event_next(0, &ev) != 1 || ev.pid != grand ||
            ev.exit_status != 17 || !ev.timestamp_ns) _exit(32);
        _exit(23);
    }
    if (waitpid(pid, &status, 0) != pid || status != 23) return 3;
    if (child_event_next(0, &ev) != 1 || ev.pid != pid ||
        ev.exit_status != 23 || !ev.timestamp_ns || !ev.sequence) return 4;
    uint64_t first = ev.sequence;
    if (child_event_next(first, &ev) != 0) return 5;
    pid = fork();
    if (pid < 0) return 6;
    if (!pid) _exit(29);
    if (waitpid(pid, &status, 0) != pid || status != 29 ||
        child_event_next(first, &ev) != 1 || ev.pid != pid ||
        ev.exit_status != 29 || ev.sequence <= first) return 7;
    if (child_event_next(ev.sequence, &ev) != 0) return 8;
    return 0;
}

static int subscriptions(void) {
    int status;
    struct service_event e;
    if (service_event_open(OP_EVENT_PROCESS_EXIT, OP_EVENT_SYSTEM) >= 0 || errno != EPERM)
        return 11;
    if (service_event_open(OP_EVENT_POWER_REQUEST,OP_EVENT_SYSTEM)>=0 || errno!=EPERM ||
        service_event_open(OP_EVENT_POWER_REQUEST,0)>=0 || errno!=EINVAL)
        return 23;
    if (service_event_open(OP_EVENT_ALLOC_PRESSURE, 0) >= 0 || errno != EINVAL)
        return 12;
    int fd = service_event_open(OP_EVENT_PROCESS_EXIT | OP_EVENT_PROCESS_FORK, 0);
    int exits = service_event_open(OP_EVENT_PROCESS_EXIT, 0);
    int ep = epoll_create1(0);
    struct epoll_event watch = {.events = EPOLLIN, .data = 123};
    if (fd < 0 || exits < 0 || ep < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, fd, &watch)) return 13;
    if (read(fd, &e, sizeof e) >= 0 || errno != EAGAIN || epoll_wait(ep, &watch, 1, 20) != 0)
        return 14;
    int pid = fork();
    if (pid < 0) return 15;
    if (!pid) {
        if (read(fd, &e, sizeof e) >= 0 || errno != EPERM) _exit(42);
        int grand = fork();
        if (grand < 0) _exit(43);
        if (!grand) _exit(44);
        if (waitpid(grand, &status, 0) != grand || status != 44) _exit(45);
        _exit(41);
    }
    if (epoll_wait(ep, &watch, 1, 500) != 1 || !(watch.events & EPOLLIN) || watch.data != 123 ||
        read(fd, &e, sizeof e) != sizeof e || e.type != OP_EVENT_PROCESS_FORK ||
        e.data[0] != (uint64_t)pid || e.data[1] != (uint64_t)getpid() || !e.timestamp_ns)
        return 16;
    if (waitpid(pid, &status, 0) != pid || status != 41 ||
        read(fd, &e, sizeof e) != sizeof e || e.type != OP_EVENT_PROCESS_EXIT ||
        e.data[0] != (uint64_t)pid || e.data[1] != (uint64_t)getpid() || e.data[2] != 41)
        return 17;
    if (read(fd, &e, sizeof e) >= 0 || errno != EAGAIN ||
        read(exits, &e, sizeof e) != sizeof e || e.type != OP_EVENT_PROCESS_EXIT ||
        e.data[0] != (uint64_t)pid || close(ep) || close(exits)) return 18;
    for (int i = 0; i < 34; ++i) {
        pid = fork();
        if (pid < 0) return 19;
        if (!pid) _exit(0);
        if (waitpid(pid, &status, 0) != pid || status != 0) return 20;
    }
    if (read(fd, &e, sizeof e) != sizeof e || e.type || e.data[0] ||
        read(fd, &e, sizeof e) != sizeof e || e.type != OP_EVENT_PROCESS_FORK)
        return 21;
    return close(fd) ? 22 : 0;
}

int main(void) {
    int step = test();
    if (!step) step = subscriptions();
    if (step) printf("CHILD-EVENT FAIL %d\n", step);
    else puts("CHILD-EVENT PASS");
    return step;
}
