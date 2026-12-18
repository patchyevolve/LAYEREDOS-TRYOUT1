#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

static volatile int stop;
static void on_term(int sig) { if (sig == SIGTERM) stop = 1; }

int main(void) {
    if (signal(SIGTERM, on_term) == SIG_ERR) return 1;
    int fd = open(READY_FILE, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return 2;
    close(fd);
    const struct timespec delay = {0, 20000000};
    for (int i = 0; i < 750; ++i) {
        if (stop) {
            static const char line[] = WORKER_LINE "\n";
            return write(1, line, sizeof line - 1) == sizeof line - 1 ? 0 : 3;
        }
        nanosleep(&delay, NULL);
    }
    return 4;
}
