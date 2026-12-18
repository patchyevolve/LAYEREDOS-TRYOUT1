/* Disposable, ordinary service workers. Not packaged in release images. */
#include <errno.h>
#include <fcntl.h>
#include <file_info.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static volatile int stopping;
static void stop(int sig) { if (sig == SIGTERM) stopping = 1; }

static int append(const char *event, const char *role) {
    /* The recovery smoke test records worker ordering, not disk I/O. */
    int fd = open("/tmp/deps.trace", O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) return -1;
    char buf[48];
    int n = snprintf(buf, sizeof buf, "%s %s\n", event, role);
    int ok = n > 0 && n < (int)sizeof buf && write(fd, buf, n) == n;
    return close(fd) || !ok ? -1 : 0;
}

static int present(const char *path) {
    vfs_stat_t st;
    return !file_lstat(path, &st);
}

int main(int argc, char **argv, char **env) {
    const char *role = NULL;
    for (int i = 0; env && env[i]; ++i)
        if (!strncmp(env[i], "ROLE=", 5)) role = env[i] + 5;
    if (!role || (argc != 2 && argc != 3) ||
        (strcmp(role, "alpha") && strcmp(role, "beta") &&
         strcmp(role, "gamma") && strcmp(role, "independent"))) return 2;
    if (signal(SIGTERM, stop) == SIG_ERR || append("start", role)) return 3;
    int provider = !strcmp(role, "alpha");
    const struct timespec nap = {0, 25000000};
    if (provider && present("/tmp/deps.hold")) {
        /* The supervisor redirects worker stdout to its log. The test
         * control handshake goes to the guest serial console instead. */
        static const char held[] = "DEPS-FIXTURE: alpha is held before readiness\n";
        int tty = open("/dev/ttyS0", O_WRONLY);
        if (tty < 0) return 4;
        int sent = write(tty, held, sizeof held - 1) == sizeof held - 1;
        if (close(tty) || !sent) return 4;
        while (!stopping && present("/tmp/deps.hold"))
            if (nanosleep(&nap, NULL) && errno != EINTR) return 4;
    }
    if (!stopping) {
        int fd = open(argv[1], O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0 || close(fd) || append("ready", role)) return 5;
    }
    if (argc == 3) {
        static const unsigned char line[512] = "WATCHDOG FIXTURE: one full read then silence";
        if (!provider || write(1, line, sizeof line) != sizeof line) return 9;
    }
    while (!stopping) {
        if (argc == 3 && !present("/tmp/deps.hang")) {
            int fd = open(argv[2], O_WRONLY | O_CREAT | O_EXCL, 0600);
            if (fd >= 0 ? close(fd) : errno != EEXIST) return 10;
        }
        if (provider && present("/tmp/deps.fail")) {
            if (unlink("/tmp/deps.fail") || append("fail", role)) return 6;
            return 42;
        }
        if (nanosleep(&nap, NULL) && errno != EINTR) return 7;
    }
    return append("stop", role) ? 8 : 0;
}
