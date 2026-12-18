#include <errno.h>
#include <eventfd.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/time.h>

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

static int check_modes(void) {
    uint64_t v = 1, readback;
    struct epoll_event out;
    int ep = epoll_create1(0), fd = eventfd(0, EFD_NONBLOCK);
    if (ep < 0 || fd < 0) return 20;
    struct epoll_event ev = {.events=EPOLLIN | EPOLLET, .data=20};
    if (epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev) || write(fd, &v, 8) != 8 ||
        epoll_wait(ep, &out, 1, 50) != 1 || out.events != EPOLLIN ||
        out.data != 20 || epoll_wait(ep, &out, 1, 15) != 0) return 21;
    /* Drain and refill between calls. Scan-only edge tracking misses this. */
    if (read(fd, &readback, 8) != 8 || write(fd, &v, 8) != 8 ||
        epoll_wait(ep, &out, 1, 50) != 1 || out.data != 20) return 22;
    ev.events = EPOLLIN | EPOLLONESHOT;
    ev.data = 23;
    if (epoll_ctl(ep, EPOLL_CTL_MOD, fd, &ev) ||
        epoll_wait(ep, &out, 1, 50) != 1 || out.data != 23 ||
        epoll_wait(ep, &out, 1, 15) != 0) return 23;
    if (read(fd, &readback, 8) != 8 || write(fd, &v, 8) != 8 ||
        epoll_wait(ep, &out, 1, 15) != 0 ||
        epoll_ctl(ep, EPOLL_CTL_MOD, fd, &ev) ||
        epoll_wait(ep, &out, 1, 50) != 1 || out.data != 23) return 24;
    if (epoll_ctl(ep, EPOLL_CTL_DEL, fd, NULL) || close(fd)) return 25;

    int p[2];
    static unsigned char buf[4096]; /* Keep one page off the initial stack. */
    if (pipe(p)) return 26;
    ev.events = EPOLLIN;
    ev.data = 26;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) ||
        write(p[1], buf, 1) != 1 ||
        epoll_wait(ep, &out, 1, 50) != 1 || out.events != EPOLLIN ||
        epoll_wait(ep, &out, 1, 50) != 1 || out.events != EPOLLIN) return 27;
    ev.events = EPOLLIN | EPOLLET;
    if (epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &ev) ||
        epoll_wait(ep, &out, 1, 50) != 1 || out.events != EPOLLIN ||
        epoll_wait(ep, &out, 1, 15) != 0 ||
        read(p[0], buf, 1) != 1 || write(p[1], buf, 1) != 1 ||
        epoll_wait(ep, &out, 1, 50) != 1 || out.events != EPOLLIN) return 28;
    if (close(p[1]) || epoll_wait(ep, &out, 1, 50) != 1 || out.events != EPOLLHUP ||
        read(p[0], buf, 1) != 1 || read(p[0], buf, 1) != 0 ||
        epoll_wait(ep, &out, 1, 15) != 0 ||
        epoll_ctl(ep, EPOLL_CTL_DEL, p[0], NULL) || close(p[0])) return 29;
    if (pipe(p)) return 30;
    ev.events = EPOLLOUT | EPOLLET;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, p[1], &ev) ||
        epoll_wait(ep, &out, 1, 50) != 1 || out.events != EPOLLOUT ||
        write(p[1], buf, sizeof buf) != sizeof buf ||
        epoll_wait(ep, &out, 1, 15) != 0 ||
        read(p[0], buf, 1) != 1 || epoll_wait(ep, &out, 1, 50) != 1 ||
        out.events != EPOLLOUT || close(p[0]) ||
        epoll_wait(ep, &out, 1, 50) != 1 || out.events != EPOLLERR ||
        epoll_ctl(ep, EPOLL_CTL_DEL, p[1], NULL) || close(p[1])) return 31;
    return close(ep) ? 32 : 0;
}

static int blocking(void) {
    int fd=eventfd(0,0),barrier[2],ack[2];
    if (fd<0 || pipe(barrier) || pipe(ack)) return 41;
    uint64_t saturation=~0ULL-1,one=1,value=0;
    if (write(fd,&saturation,8)!=8) return 42;
    int child=fork(),status=-1;
    if (child<0) return 43;
    if (!child) {
        const struct timespec delay={0,45000000};
        char seen;
        if (close(barrier[0]) || close(ack[1]) || write(barrier[1],"R",1)!=1 ||
            write(fd,&one,8)!=8 || read(ack[0],&seen,1)!=1 || seen!='Y' || nanosleep(&delay,NULL) ||
            write(fd,&one,8)!=8) _exit(91);
        _exit(0);
    }
    const struct timespec delay={0,45000000};
    char ready;
    if (close(barrier[1]) || close(ack[0]) || read(barrier[0],&ready,1)!=1 || ready!='R' ||
        nanosleep(&delay,NULL) || read(fd,&value,8)!=8 || value!=saturation ||
        read(fd,&value,8)!=8 || value!=1 || write(ack[1],"Y",1)!=1 ||
        read(fd,&value,8)!=8 || value!=1 ||
        waitpid(child,&status,0)!=child || status || close(fd) || close(barrier[0]) || close(ack[1]))
        return 44;
    return 0;
}

static int sleeping_epoll(void) {
    int queue=epoll_create1(0),fd[24],ack[2],status=-1;
    if (queue<0 || pipe(ack)) return 51;
    struct epoll_event ev={.events=EPOLLIN|EPOLLET},out[4];
    for (unsigned i=0;i<24;i++) {
        fd[i]=eventfd(0,EFD_NONBLOCK);
        ev.data=i;
        if (fd[i]<0 || epoll_ctl(queue,EPOLL_CTL_ADD,fd[i],&ev)) return 52;
    }
    if (epoll_wait(queue,out,4,12)) return 53;
    int child=fork();
    if (child<0) return 54;
    if (!child) {
        const struct timespec pause={0,65000000};
        uint64_t value=17;
        char yes=0;
        if (close(ack[1]) || nanosleep(&pause,NULL) ||
            write(fd[21],&value,8)!=8 || read(ack[0],&yes,1)!=1 || yes!='Y') _exit(93);
        _exit(0);
    }
    uint64_t value=0;
    if (close(ack[0]) || epoll_wait(queue,out,4,1500)!=1 ||
        out[0].events!=EPOLLIN || out[0].data!=21 || read(fd[21],&value,8)!=8 || value!=17 ||
        epoll_wait(queue,out,4,15)!=0 || write(ack[1],"Y",1)!=1 ||
        waitpid(child,&status,0)!=child || status || close(ack[1])) return 55;
    for (unsigned i=0;i<24;i++) if (close(fd[i])) return 56;
    return close(queue)?57:0;
}

int main(void) {
    int step = test();
    if (!step) step = check_modes();
    if (!step) step=blocking();
    if (!step) step=sleeping_epoll();
    if (step) printf("EVENTFD-GATE FAIL %d\n", step);
    else puts("EVENTFD-GATE PASS");
    return step;
}
