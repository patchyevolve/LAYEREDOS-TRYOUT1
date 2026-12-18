/* Disposable installed-VM probe: IPC and system views needed by init. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int views(void) {
    char path[64], status[512], want[32], sector[16];
    snprintf(path, sizeof path, "/proc/%d/status", (int)getpid());
    snprintf(want, sizeof want, "Pid:\t%d\n", (int)getpid());
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 1;
    int n = read(fd, status, sizeof status - 1);
    close(fd);
    if (n <= 0) return 2;
    status[n] = 0;
    if (!strstr(status, want)) return 3;
    fd = open("/sys/block/nvme0/sector_size", O_RDONLY);
    if (fd < 0) return 4;
    n = read(fd, sector, sizeof sector);
    close(fd);
    if (n != 4 || memcmp(sector, "512\n", 4)) return 5;
    fd = open("/sys/block/nvme0/sector_size", O_WRONLY);
    if (fd >= 0) {
        int wrote = write(fd, "0", 1);
        close(fd);
        if (wrote >= 0) return 6;
    }
    return 0;
}

static int epoll_pipe(void) {
    int fd[2];
    if (pipe(fd)) return 1;
    int ep = epoll_create1(0);
    struct epoll_event ev = {.events = EPOLLIN, .data = 123}, result;
    if (ep < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, fd[0], &ev)) return 2;
    if (epoll_wait(ep, &result, 1, 20) != 0) return 3;
    if (write(fd[1], "P", 1) != 1) return 4;
    if (epoll_wait(ep, &result, 1, 100) != 1 ||
        !(result.events & EPOLLIN) || result.data != 123) return 5;
    char byte = 0;
    if (read(fd[0], &byte, 1) != 1 || byte != 'P') return 6;
    if (epoll_ctl(ep, EPOLL_CTL_DEL, fd[0], &ev) ||
        epoll_wait(ep, &result, 1, 0) != 0) return 7;
    close(ep);
    close(fd[0]); close(fd[1]);
    return 0;
}

static int shared(void) {
    const char* name = "/stage8-shm";
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) return 1;
    if (ftruncate(fd, 4096) || write(fd, "A", 1) != 1) return 2;
    int child = fork();
    if (child < 0) return 3;
    if (child == 0) {
        char byte = 0;
        int other = shm_open(name, O_RDWR, 0);
        if (other < 0 || read(other, &byte, 1) != 1 || byte != 'A' ||
            write(other, "B", 1) != 1) _exit(1);
        close(other);
        _exit(0);
    }
    int status = -1;
    char value[2];
    if (waitpid(child, &status, 0) != child || status != 0) return 4;
    if (lseek(fd, 0, SEEK_SET) != 0 || read(fd, value, 2) != 2 ||
        memcmp(value, "AB", 2)) return 5;
    close(fd);
    if (shm_unlink(name)) return 6;
    fd = shm_open(name, O_RDONLY, 0);
    if (fd >= 0) { close(fd); return 7; }
    return 0;
}

static int verdict(const char* name, int status) {
    if (status) printf("SERVICE-PREREQ %s FAIL step %d\n", name, status);
    else printf("SERVICE-PREREQ %s PASS\n", name);
    return status;
}

int main(void) {
    int fails = verdict("views", views());
    fails |= verdict("epoll", epoll_pipe());
    fails |= verdict("shared-memory", shared());
    puts(fails ? "SERVICE-PREREQ FAIL" : "SERVICE-PREREQ PASS");
    return !!fails;
}
