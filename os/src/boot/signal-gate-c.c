#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

static volatile int handled;

static void term(int sig) {
    if (sig == SIGTERM) ++handled;
}

static int check(void) {
    if (signal(SIGTERM, term) == SIG_ERR || kill(getpid(), SIGTERM) || handled != 1)
        return 1;
    int child = fork(), status = -1;
    if (child < 0) return 2;
    if (!child) {
        char *const argv[] = {"/signal-worker.elf", NULL};
        execve(argv[0], argv, NULL);
        _exit(4);
    }
    const struct timespec delay = {0, 20000000};
    for (int i = 0; i < 100; ++i) {
        int fd = open("/tmp/signal-ready", O_RDONLY);
        if (fd >= 0) {
            close(fd);
            if (kill(child, SIGTERM)) {
                printf("signal child errno=%d\n", errno);
                return 3;
            }
            int waited = waitpid(child, &status, 0);
            if (waited != child || status != 23) {
                printf("signal child wait=%d status=%d errno=%d\n", waited, status, errno);
                return 3;
            }
            return unlink("/tmp/signal-ready") ? 4 : 0;
        }
        if (waitpid(child, &status, WNOHANG) != 0) return 5;
        nanosleep(&delay, NULL);
    }
    return 6;
}

int main(void) {
    int step = check();
    if (step) printf("SIGNAL-GATE FAIL %d\n", step);
    else puts("SIGNAL-GATE PASS");
    return step;
}
