/* Opt-in, benign VM regression fixture; never included in a shipping ISO. */
#include <errno.h>
#include <fcntl.h>
#include <init_power.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syscall_defs.h>
#include <unistd.h>
#include "../lib/libuser/syscall.h"

static volatile int stopping;
static void stop(int sig) { if (sig == SIGTERM) stopping = 1; }

static int record(const char *kind, const char *name) {
    int fd = open("/shutdown.trace", O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) return -1;
    char line[40];
    int n = snprintf(line, sizeof line, "%s %s\n", kind, name);
    int rc = n > 0 && n < (int)sizeof line && write(fd, line, n) == n ? 0 : -1;
    if (close(fd)) return -1;
    return rc;
}

int main(int argc, char **argv, char **env) {
    const char *role = NULL;
    for (int i = 0; env && env[i]; ++i)
        if (!strncmp(env[i], "ROLE=", 5)) role = env[i] + 5;
    if (!role) {
        if (__syscall1(SYS_INIT_POWER, OP_POWER_FINISH) != -EPERM ||
            __syscall1(SYS_INIT_POWER, OP_POWER_CANCEL) != -EPERM ||
            __syscall1(SYS_INIT_POWER, OP_POWER_CONSOLE_OFF) != -EPERM ||
            __syscall1(SYS_INIT_POWER, OP_POWER_CONSOLE_REBOOT) != -EPERM ||
            __syscall1(SYS_INIT_POWER, OP_INIT_BOOT_READY) != -EPERM)
            return 1;
        puts("POWER AUTH PASS: non-PID1 cannot finish or cancel");
        return 0;
    }
    if (argc != 2 || (strcmp(role, "alpha") && strcmp(role, "beta") && strcmp(role, "gamma")))
        return 2;
    if (signal(SIGTERM, stop) == SIG_ERR || record("start", role)) return 3;
    int fail_after_ready = 0;
    if (!strcmp(role, "beta")) {
        int fd = open("/tmp/init-power-beta-first", O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            if (close(fd)) return 4;
            fail_after_ready = 1;
        } else if (errno != EEXIST) return 5;
    }
    int ready = open(argv[1], O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (ready < 0 || close(ready)) return 6;
    const struct timespec delay = {0, 25000000};
    if (!strcmp(role, "gamma")) {
        int fd = open("/tmp/init-power-gamma-started", O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0 ? errno != EEXIST : close(fd)) return 9;
    }
    if (fail_after_ready) {
        int fd = -1;
        for (int i = 0; i < 240 && !stopping && fd < 0; ++i) {
            fd = open("/tmp/init-power-gamma-started", O_RDONLY);
            if (fd < 0) nanosleep(&delay, NULL);
        }
        if (fd < 0 || close(fd)) return 10;
        /* Let the supervisor observe gamma's readiness before beta fails. */
        for (int i = 0; i < 20 && !stopping; ++i) nanosleep(&delay, NULL);
        if (!stopping) return record("fail", role) ? 4 : 42;
    }
    while (!stopping) if (nanosleep(&delay, NULL) && errno != EINTR) return 7;
    return record("stop", role) ? 8 : 0;
}
