#include <errno.h>
#include <eventfd.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

static int test(void) {
    const uint64_t three = 3;
    uint64_t val;
    for (int i = 0; i < 48; ++i) {
        int ep = epoll_create1(0);
        if (ep < 0 || close(ep)) return 1;
    }
    int ep = epoll_create1(0), fds[10];
    if (ep < 0) return 2;
    struct epoll_event evs[10];
    for (int i = 0; i < 10; ++i) {
        fds[i] = eventfd(0, EFD_NONBLOCK);
        struct epoll_event ev = {.events=EPOLLIN, .data=(uint64_t)i};
        if (fds[i] < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, fds[i], &ev)) return 3;
        if (read(fds[i], &val, 8) >= 0 || errno != EAGAIN) return 4;
    }
    if (epoll_wait(ep, evs, 10, 20) != 0) return 5;
    for (int i = 0; i < 10; ++i)
        if (write(fds[i], &three, 8) != 8) return 6;
    if (epoll_wait(ep, evs, 10, 100) != 10) return 7;
    unsigned seen = 0;
    for (int i = 0; i < 10; ++i) {
        if (!(evs[i].events & EPOLLIN) || evs[i].data >= 10) return 8;
        seen |= 1U << evs[i].data;
        if (read(fds[i], &val, 8) != 8 || val != 3) return 9;
    }
    if (seen != 1023 || epoll_wait(ep, evs, 10, 20) != 0) return 10;
    for (int i = 0; i < 10; ++i) {
        if (epoll_ctl(ep, EPOLL_CTL_DEL, fds[i], NULL) || close(fds[i])) return 11;
    }
    close(ep);
    int sem = eventfd(2, EFD_NONBLOCK | EFD_SEMAPHORE);
    if (sem < 0 || read(sem, &val, 8) != 8 || val != 1 ||
        read(sem, &val, 8) != 8 || val != 1 || read(sem, &val, 8) >= 0 ||
        errno != EAGAIN || close(sem)) return 12;
    return 0;
}

int main(void) {
    int step = test();
    if (step) printf("EVENTFD-GATE FAIL %d\n", step);
    else puts("EVENTFD-GATE PASS");
    return step;
}
