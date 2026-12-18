#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

static volatile int stopped;
static void term(int sig) { if (sig == SIGTERM) stopped = 1; }

int main(int argc, char **argv) {
    if (argc != 2) return 6;
    if (signal(SIGTERM, term) == SIG_ERR) return 1;
    const struct timespec start_delay = {0, 150000000}, wait = {0, 30000000};
    nanosleep(&start_delay, NULL);
    int fd = open("/tmp/svc-ready-probe", O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return 2;
    close(fd);
    fd = open(argv[1], O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return 3;
    close(fd);
    for (int i = 0; i < 300; ++i) {
        if (stopped) return unlink("/tmp/svc-ready-probe") ? 4 : 0;
        nanosleep(&wait, NULL);
    }
    return 5;
}
