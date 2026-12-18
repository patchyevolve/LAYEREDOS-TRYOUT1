#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

static volatile int stopped;
static void term(int sig) { if (sig == SIGTERM) stopped = 1; }

int main(void) {
    if (signal(SIGTERM, term) == SIG_ERR) return 1;
    int fd = open("/tmp/signal-ready", O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return 2;
    close(fd);
    const struct timespec delay = {0, 20000000};
    for (int i = 0; i < 150; ++i) {
        if (stopped) return 23;
        nanosleep(&delay, NULL);
    }
    return 3;
}
