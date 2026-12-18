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

static uint64_t now_ns(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC,&now)) return 0;
    return (uint64_t)now.tv_sec*1000000000ULL+now.tv_nsec;
}

static int blocking(void) {
    int fd=timerfd_create(CLOCK_MONOTONIC,0), other=timerfd_create(CLOCK_MONOTONIC,0);
    if (fd<0 || other<0) return 11;
    int sync[2];
    if (pipe(sync)) return 12;
    int child=fork(),status=-1;
    if (child<0) return 13;
    if (!child) {
        const struct timespec delay={0,75000000};
        const struct itimerspec arm={.it_value={0,40000000}};
        char go;
        if (close(sync[1]) || read(sync[0],&go,1)!=1 || go!='R' ||
            nanosleep(&delay,NULL) || timerfd_settime(fd,0,&arm,NULL)) _exit(21);
        _exit(0);
    }
    const struct itimerspec later={.it_value={5,0}};
    if (timerfd_settime(other,0,&later,NULL) || close(sync[0])) return 14;
    uint64_t count=0,start=now_ns();
    if (!start || write(sync[1],"R",1)!=1 || read(fd,&count,8)!=8 ||
        count!=1 || now_ns()-start<95000000ULL || now_ns()-start>3000000000ULL ||
        waitpid(child,&status,0)!=child || status) return 15;
    if (close(other) || close(sync[1])) return 16;
    int ep=epoll_create1(0);
    struct epoll_event ev={.events=EPOLLIN|EPOLLET,.data=42},ready;
    const struct itimerspec each={.it_value={0,20000000},.it_interval={0,20000000}};
    if (ep<0 || epoll_ctl(ep,EPOLL_CTL_ADD,fd,&ev) || timerfd_settime(fd,0,&each,NULL) ||
        epoll_wait(ep,&ready,1,1500)!=1 || ready.data!=42 ||
        epoll_wait(ep,&ready,1,60)!=0 || read(fd,&count,8)!=8 || count<2 ||
        epoll_wait(ep,&ready,1,1500)!=1 || read(fd,&count,8)!=8 || !count ||
        close(fd) || close(ep)) return 17;
    return 0;
}

int main(void) {
    int step = check();
    if (!step) step=blocking();
    if (step) printf("TIMERFD-GATE FAIL %d\n", step);
    else puts("TIMERFD-GATE PASS");
    return step;
}
