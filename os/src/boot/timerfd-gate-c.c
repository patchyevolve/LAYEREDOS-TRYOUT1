#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <timerfd.h>
#include <unistd.h>

static int check(void) {
    int fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK), ep = epoll_create1(0);
    if (fd < 0 || ep < 0) return 1;
    uint64_t count;
    struct epoll_event ev = {.events = EPOLLIN, .data = 91}, got;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev) ||
        read(fd, &count, 8) >= 0 || errno != EAGAIN || epoll_wait(ep, &got, 1, 20)) return 2;
    struct itimerspec timer = {.it_value = {0, 100000000}}, old;
    if (timerfd_settime(fd, 0, &timer, &old) || old.it_value.tv_sec || old.it_value.tv_nsec)
        return 3;
    if (epoll_wait(ep, &got, 1, 2000) != 1 || !(got.events & EPOLLIN) || got.data != 91 ||
        read(fd, &count, 8) != 8 || count != 1) return 4;
    if (timerfd_gettime(fd, &old) || old.it_value.tv_sec || old.it_value.tv_nsec ||
        read(fd, &count, 8) >= 0 || errno != EAGAIN) return 5;
    timer.it_value.tv_nsec = 30000000;
    timer.it_interval.tv_nsec = 30000000;
    if (timerfd_settime(fd, 0, &timer, NULL)) return 6;
    for (int i = 0; i < 2; ++i)
        if (epoll_wait(ep, &got, 1, 2000) != 1 || read(fd, &count, 8) != 8 || !count)
            return 7;
    const struct itimerspec disarmed = {0};
    if (timerfd_settime(fd, 0, &disarmed, &old) || old.it_interval.tv_nsec != 30000000 ||
        epoll_wait(ep, &got, 1, 50) || close(fd) || close(ep)) return 8;
    return 0;
}

int main(void) {
    int step = check();
    if (step) printf("TIMERFD-GATE FAIL %d\n", step);
    else puts("TIMERFD-GATE PASS");
    return step;
}
