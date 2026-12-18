#include <fcntl.h>
#include <errno.h>
#include <eventfd.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define IN  0x001
#define OUT 0x004
#define HUP 0x010
#define BAD 0x020
static struct pollfd many[64];

static unsigned long long ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return 0;
    return (unsigned long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int run(void) {
    int f[2], ef = eventfd(0, EFD_NONBLOCK), sock = socket(AF_INET, SOCK_DGRAM, 0);
    int other = socket(AF_INET, SOCK_DGRAM, 0);
    if (ef < 0 || sock <= 2 || other <= 2 || sock == other || pipe(f)) return 1;
    if (sock == ef || other == ef || sock == f[0] || sock == f[1] ||
        other == f[0] || other == f[1]) return 1;
    static const char message[] = "STDOUT READY WITH TWO SOCKETS\n";
    if (write(STDOUT_FILENO, message, sizeof message - 1) != sizeof message - 1 ||
        close(other)) return 1;
    struct pollfd list[] = {{-1, IN, -1}, {f[0], IN, -1}, {f[1], OUT, -1},
                            {ef, IN, -1}, {1000000, IN, -1}};
    if (poll(list, 5, 0) != 2 || list[0].revents || list[1].revents ||
        list[2].revents != OUT || list[3].revents || list[4].revents != BAD) return 2;

    /* The last slot must receive one short-sized result without touching
     * neighboring entries. A mix of socket and VFS descriptors tests both. */
    for (int i = 0; i < 64; ++i) many[i] = (struct pollfd){.fd=-1,.events=IN};
    many[62] = (struct pollfd){.fd=ef,.events=IN};
    many[63] = (struct pollfd){.fd=sock,.events=OUT};
    uint64_t one = 1, got;
    if (write(ef, &one, sizeof one) != sizeof one || poll(many, 64, 10) != 2 ||
        many[61].revents || many[62].revents != IN || many[63].revents != OUT ||
        read(ef, &got, sizeof got) != sizeof got || got != one) return 3;
    if (poll(many, 65, 0) >= 0 || errno != EINVAL) return 4;

    const struct timespec delay = {0, 100000000};
    int child = fork(), status = -1;
    if (!child) {
        close(f[0]);
        if (nanosleep(&delay, NULL) || write(f[1], "P", 1) != 1) _exit(3);
        close(f[1]);
        _exit(0);
    }
    if (child < 0 || close(f[1])) return 5;
    struct pollfd pipe_in = {.fd=f[0],.events=IN};
    char x;
    if (poll(&pipe_in, 1, 900) != 1 || !(pipe_in.revents & IN) ||
        read(f[0], &x, 1) != 1 || x != 'P' ||
        waitpid(child, &status, 0) != child || status) return 6;
    if (poll(&pipe_in, 1, 100) != 1 || pipe_in.revents != HUP) return 7;

    struct pollfd empty = {.fd=ef,.events=IN};
    unsigned long long before = ms();
    if (!before || poll(&empty, 1, 40) || empty.revents || ms() - before < 35) return 8;
    before = ms();
    if (poll(NULL, 0, 40) || ms() - before < 35) return 9;
    return close(f[0]) || close(ef) || close(sock) ? 10 : 0;
}

static int regular_file_ready(void) {
    int fd=open("/hello-c.elf",O_RDONLY),ep=epoll_create1(0);
    struct pollfd poller={.fd=fd,.events=IN|OUT};
    struct epoll_event interest={.events=EPOLLIN|EPOLLOUT|EPOLLET,.data=89},ready;
    unsigned char byte=0;
    if (fd<0 || ep<0 || poll(&poller,1,0)!=1 || poller.revents!=IN ||
        epoll_ctl(ep,EPOLL_CTL_ADD,fd,&interest) || epoll_wait(ep,&ready,1,80)!=1 ||
        ready.events!=EPOLLIN || ready.data!=89 || read(fd,&byte,1)!=1 || byte!=0x7f ||
        epoll_wait(ep,&ready,1,20)!=0 || close(fd) || close(ep)) return 31;
    return 0;
}

int main(void) {
    int step = run();
    if (!step) step=regular_file_ready();
    if (step) printf("POLL-GATE FAIL %d\n", step);
    else puts("POLL-GATE PASS");
    return step;
}
