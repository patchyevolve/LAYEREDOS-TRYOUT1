#include <errno.h>
#include <fcntl.h>
#include <init_power.h>
#include <service_event.h>
#include <stdio.h>
#include <syscall_defs.h>
#include "../lib/libuser/syscall.h"
#include <unistd.h>

static unsigned long long hash(const char *s) {
    unsigned long long h = 14695981039346656037ULL;
    for (; *s; ++s) h = (h ^ (unsigned char)*s) * 1099511628211ULL;
    return h;
}

static int record(int fd, unsigned type, unsigned action, const char* path,
                  unsigned long amount) {
    struct service_event ev;
    return read(fd, &ev, sizeof ev) != sizeof ev || ev.type != type ||
        ev.data[0] != action || ev.data[1] != 1 || ev.data[2] != hash(path) || ev.data[3] != amount;
}

static int empty(int fd) {
    struct service_event ev;
    return read(fd, &ev, sizeof ev) < 0 && errno == EAGAIN;
}

static int check(const char *path) {
    int name = service_event_open(OP_EVENT_FS_NAME, OP_EVENT_SYSTEM);
    int content = service_event_open(OP_EVENT_FS_CONTENT, OP_EVENT_SYSTEM);
    if (name < 0 || content < 0) return 1;
    int file = open(path, O_WRONLY | O_EXCL | O_CREAT, 0600);
    if (file < 0 || record(name, OP_EVENT_FS_NAME, OP_FS_CREATE, path, 0) ||
        !empty(content)) return 2;
    int other = dup(file);
    if (other < 0 || close(file) || write(other, "abc", 3) != 3 ||
        record(content, OP_EVENT_FS_CONTENT, OP_FS_WRITE, path, 3) ||
        write(other, "", 0) != 0 || !empty(content) || !empty(name)) return 3;
    if (ftruncate(other, 2) || record(content, OP_EVENT_FS_CONTENT, OP_FS_TRUNCATE, path, 2) ||
        ftruncate(other, 2) || !empty(content) || close(other)) return 4;
    int ro = open(path, O_RDONLY);
    if (ro < 0 || write(ro, "x", 1) >= 0 || ftruncate(ro, 1) >= 0 ||
        !empty(content) || close(ro)) return 5;
    file = open(path, O_WRONLY | O_TRUNC);
    if (file < 0 || record(content, OP_EVENT_FS_CONTENT, OP_FS_TRUNCATE, path, 0) ||
        !empty(name) || !empty(content) || close(file)) return 6;
    int child = fork(), status;
    if (child < 0) return 7;
    if (!child) {
        struct service_event ev;
        if (service_event_open(OP_EVENT_FS_CONTENT, 0) >= 0 ||
            service_event_open(OP_EVENT_FS_CONTENT, OP_EVENT_SYSTEM) >= 0 ||
            read(content, &ev, sizeof ev) >= 0) _exit(23);
        _exit(0);
    }
    if (waitpid(child, &status, 0) != child || status) return 8;
    if (unlink(path) || record(name, OP_EVENT_FS_NAME, OP_FS_REMOVE, path, 0) ||
        !empty(content) || close(content) || close(name)) return 9;
    return 0;
}

int main(void) {
    int r = getpid() == 1 ? check("/stage8-content") : 10;
    if (!r) {
        r = check("/tmp/stage8-content");
        if (r) r += 20;
    }
    if (r) printf("CONTENT-EVENT FAIL %d\n", r);
    else puts("CONTENT-EVENT PASS: writes, truncation, quiet failures and permission checks");
    const struct timespec nap = {0, 25000000};
    for (;;) {
        if (__syscall1(SYS_INIT_POWER, OP_POWER_QUERY) > 0)
            (void)__syscall1(SYS_INIT_POWER, OP_POWER_FINISH);
        nanosleep(&nap, NULL);
    }
}
