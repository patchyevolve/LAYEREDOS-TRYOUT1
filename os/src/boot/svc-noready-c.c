#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int main(void) {
    /* A stale PID-based marker must not satisfy the per-launch path. */
    char stale[64];
    snprintf(stale, sizeof stale, "/tmp/serviced.ready.%d", (int)getpid());
    int fd = open(stale, O_WRONLY | O_CREAT, 0600);
    if (fd < 0) return 1;
    close(fd);
    const struct timespec delay = {0, 100000000};
    for (int i = 0; i < 65; ++i)
        if (nanosleep(&delay, NULL)) return 3;
    return unlink(stale) ? 2 : 0;
}
