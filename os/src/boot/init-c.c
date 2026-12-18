/* Opt-in boot process. Console rescue shell remains kernel-owned. */
#include <fcntl.h>
#include <init_power.h>
#include <syscall_defs.h>
#include "../lib/libuser/syscall.h"
#include <service_event.h>
#include <file_info.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

static volatile int stopping;
static void on_term(int sig) { if (sig == SIGTERM) stopping = 1; }

static int trusted_file(const char *path) {
    vfs_stat_t st;
    return !file_lstat(path, &st) && st.uid == 0 && !(st.mode & 022) &&
        !(st.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK));
}

static int start_program(char *path, char *mode) {
    if (!trusted_file(path)) return -1;
    int child = fork();
    if (!child) {
        char *const args[] = {path, mode, NULL}, *const env[] = {NULL};
        execve(path, args, env);
        _exit(127);
    }
    return child;
}

int main(void) {
    if (getpid() != 1 || geteuid()) return 1;
    if (signal(SIGTERM, on_term) == SIG_ERR) {
        puts("INIT: cannot handle SIGTERM; supervisor not started");
        stopping = 1;
    }
    puts("INIT: ready as PID 1");
    vfs_stat_t st;
    int trace = file_lstat("/init.events", &st) == 0 && st.uid == 0 && !(st.mode & 022) &&
        !(st.flags & (OP_FILE_SYMLINK | OP_FILE_DIRECTORY));
    int event_fd = trace ? service_event_open(OP_EVENT_PROCESS_EXIT, OP_EVENT_SYSTEM) : -1;
    int activity = trusted_file("/init.activity");
    int activity_fd = activity ? service_event_open(OP_EVENT_ACTIVITY, OP_EVENT_SYSTEM) : -1;
    if (activity && activity_fd < 0) puts("INIT: cannot subscribe to activity");
    if (activity_fd >= 0) puts("INIT: activity feed ready");
    if (trace && event_fd < 0) puts("INIT: cannot subscribe to process exits");
    int supervised = stopping ? -1 : start_program("/serviced.elf", "--system");
    if (supervised < 0) puts("INIT: supervisor unavailable; remaining as reaper");
    int console_enabled = trusted_file("/init.console");
    int console = console_enabled && !stopping ? start_program("/session-console.elf", NULL) : -1;
    if (console_enabled && console < 0) puts("INIT: native console unavailable; use recovery shell");
    int requested = 0, power = 0;
    unsigned polls = 0;
    const struct timespec pause = {0, 25000000};
    for (;;) {
        for (int i = 0; i < 16; ++i) {
            int status = 0;
            int child = waitpid(-1, &status, WNOHANG);
            if (child <= 0) break;
            if (child == supervised) {
                supervised = -1;
                printf("INIT: supervisor exited %d; remaining as reaper\n", status);
            } else if (child == console) {
                console = -1;
                printf("INIT: console service exited %d; use recovery shell\n", status);
            } else {
                printf("INIT: reaped adopted child %d exit %d\n", child, status);
            }
        }
        for (int i = 0; event_fd >= 0 && i < 24; ++i) {
            struct service_event event;
            if (read(event_fd, &event, sizeof event) != sizeof event) break;
            if (!event.type) {
                puts("INIT: event history gap; resuming at oldest retained exit");
                continue;
            }
            printf("INIT: observed process %d exit %d\n", (int)event.data[0], (int)event.data[2]);
        }
        for (int i = 0; activity_fd >= 0 && i < 24; ++i) {
            struct service_event event;
            if (read(activity_fd, &event, sizeof event) != sizeof event) break;
            if (!event.type) {
                printf("INIT: activity gap %llu\n", (unsigned long long)event.data[0]);
            } else if (event.type == OP_EVENT_FS_NAME) {
                printf("INIT: fs %u actor=%u source=%llx dest=%llx\n",
                       (unsigned)event.data[0], (unsigned)event.data[1],
                       (unsigned long long)event.data[2], (unsigned long long)event.data[3]);
            } else if (event.type == OP_EVENT_DEVICE_LINK) {
                printf("INIT: link %u %s\n", (unsigned)event.data[0],
                       event.data[1] ? "up" : "down");
            }
        }
        if (!power && __syscall1(SYS_INIT_POWER, OP_POWER_QUERY) > 0) {
            puts("INIT: orderly power request received");
            power = 1;
            polls = 0;
        }
        if (power) {
            if (supervised <= 0 && console <= 0) {
                puts("INIT: supervisor and console reaped; syncing for power transition");
                long rc = __syscall1(SYS_INIT_POWER, OP_POWER_FINISH);
                if (rc < 0) {
                    puts("INIT: power transition refused; use recovery shell");
                    (void)__syscall1(SYS_INIT_POWER, OP_POWER_CANCEL);
                    power = 0;
                }
            } else if (++polls >= 4000) {
                puts("INIT: power transition timed out; recovery shell preserved");
                (void)__syscall1(SYS_INIT_POWER, OP_POWER_CANCEL);
                power = 0;
            }
        }
        if (stopping && !power && supervised > 0 && !requested) {
            const char *path = "/tmp/serviced.stop";
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
            if (fd >= 0) {
                close(fd);
                puts("INIT: requested cooperative service shutdown");
            } else {
                vfs_stat_t st;
                if (!file_lstat(path, &st) && st.uid == 0 &&
                    !(st.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK)) && !(st.mode & 022))
                    puts("INIT: cooperative shutdown already requested");
                else
                    puts("INIT: cannot request service shutdown; no process was forced");
            }
            requested = 1;
        }
        nanosleep(&pause, NULL);
    }
}
