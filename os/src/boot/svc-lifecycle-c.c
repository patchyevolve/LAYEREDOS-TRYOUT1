#include <fcntl.h>
#include <service_group.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define PIDS "/tmp/lifecycle.pids"
#define STOP "/tmp/serviced.stop"

static const struct timespec interval = {0, 100000000};
struct identity { pid_t leader, child; };

static int read_ids(struct identity *ids) {
    int fd = open(PIDS, O_RDONLY);
    if (fd < 0) return -1;
    int count = read(fd, ids, sizeof *ids);
    close(fd);
    return count == sizeof *ids ? 0 : -1;
}

static int controller(int request) {
    struct identity ids = {0};
    for (int i = 0; i < 80 && read_ids(&ids); ++i) nanosleep(&interval, NULL);
    if (ids.leader <= 1 || ids.child <= 1) return 2;
    if (request) {
        if (getpgid(ids.leader) != ids.leader || getpgid(ids.child) != ids.leader ||
            service_group(ids.leader, OP_SERVICE_FORCE) != -1) return 3;
        int fd = open(STOP, O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (fd < 0) return 4;
        close(fd);
    }
    for (int i = 0; i < 80; ++i) {
        if (getpgid(ids.leader) < 0 && getpgid(ids.child) < 0) {
            if (service_group(ids.leader, OP_SERVICE_QUERY) != 0) return 6;
            puts("LIFECYCLE PASS leader and descendant gone; unrelated controller alive");
            return 0;
        }
        nanosleep(&interval, NULL);
    }
    return 5;
}

int main(int argc, char **argv, char **env) {
    if (argc == 2) return controller(!strcmp(argv[1], "request"));
    if (signal(SIGTERM, SIG_IGN) == SIG_ERR) return 6;
    pid_t child = fork();
    if (child < 0) return 7;
    if (!child) {
        if (signal(SIGTERM, SIG_IGN) == SIG_ERR || getpgid(0) == getpid()) return 8;
        /* Even a service in a long sleep must reach a safe exit boundary. */
        const struct timespec long_sleep = {30, 0};
        for (;;) nanosleep(&long_sleep, NULL);
    }
    struct identity ids = {getpid(), child};
    int fd = open(PIDS, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (fd < 0 || write(fd, &ids, sizeof ids) != sizeof ids) return 9;
    close(fd);
    const char *role = env ? env[0] : NULL;
    if (role && !strcmp(role, "ROLE=orphan")) return 0;
    /* Force the CPU-bound leader to retire on its own CPU. */
    for (;;) __asm__ volatile("pause");
}
