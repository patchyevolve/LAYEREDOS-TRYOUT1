/* Opt-in boot process. Console rescue shell remains kernel-owned. */
#include <fcntl.h>
#include <init_power.h>
#include <syscall_defs.h>
#include "../lib/libuser/syscall.h"
#include <service_event.h>
#include <file_info.h>
#include <signal.h>
#include <signalfd.h>
#include <sys/time.h>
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
        /* PID 1 consumes its own child status via signalfd. This mask
         * is supervision policy, not inherited application policy. */
        sigset_t chld;
        if (!sigemptyset(&chld) && !sigaddset(&chld,SIGCHLD))
            (void)sigprocmask(SIG_UNBLOCK,&chld,NULL);
        char *const args[] = {path, mode, NULL}, *const env[] = {NULL};
        execve(path, args, env);
        _exit(127);
    }
    return child;
}

static int close_on_exec(int fd) {
    if (fd>=0 && fcntl(fd,F_SETFD,FD_CLOEXEC)) {
        close(fd);
        return -1;
    }
    return fd;
}

static int child_events(void) {
    sigset_t chld,before;
    if (sigemptyset(&chld) || sigaddset(&chld,SIGCHLD) ||
        sigprocmask(SIG_BLOCK,&chld,&before)) return -1;
    int fd=close_on_exec(signalfd(-1,&chld,SFD_NONBLOCK));
    if (fd<0) (void)sigprocmask(SIG_SETMASK,&before,NULL);
    return fd;
}

static int watch_init_events(int child,int system,int activity) {
    if (child<0 || system<0) return -1;
    int ep=epoll_create1(EPOLL_CLOEXEC);
    const int sources[]={child,system,activity};
    if (ep<0) return -1;
    for (unsigned i=0;i<sizeof sources/sizeof sources[0];i++) {
        if (sources[i]<0) continue;
        struct epoll_event event={.events=EPOLLIN,.data=i+1};
        if (epoll_ctl(ep,EPOLL_CTL_ADD,sources[i],&event)) {
            close(ep);
            return -1;
        }
    }
    return ep;
}

static int64_t elapsed_ns(void) {
    struct timespec clock;
    if (clock_gettime(CLOCK_MONOTONIC,&clock)) return -1;
    return (int64_t)clock.tv_sec*1000000000+clock.tv_nsec;
}

int main(void) {
    if (getpid() != 1 || geteuid()) return 1;
    if (signal(SIGTERM, on_term) == SIG_ERR) {
        puts("INIT: cannot handle SIGTERM; supervisor not started");
        stopping = 1;
    }
    puts("INIT: ready as PID 1");
    if (!stopping && __syscall1(SYS_INIT_POWER, OP_INIT_BOOT_READY) < 0)
        puts("INIT: trial not confirmed; old system remains the fallback");
    vfs_stat_t st;
    int trace = file_lstat("/init.events", &st) == 0 && st.uid == 0 && !(st.mode & 022) &&
        !(st.flags & (OP_FILE_SYMLINK | OP_FILE_DIRECTORY));
    int event_fd=close_on_exec(service_event_open(OP_EVENT_ALLOC_PRESSURE|OP_EVENT_POWER_REQUEST|
                                                  (trace?OP_EVENT_PROCESS_EXIT:0),OP_EVENT_SYSTEM));
    int activity = trusted_file("/init.activity");
    int activity_fd=activity?close_on_exec(service_event_open(OP_EVENT_ACTIVITY,OP_EVENT_SYSTEM)):-1;
    if (activity && activity_fd < 0) puts("INIT: cannot subscribe to activity");
    if (activity_fd >= 0) puts("INIT: activity feed ready");
    if (event_fd<0) puts("INIT: cannot subscribe to kernel system events");
    int child_fd=child_events();
    int watch=watch_init_events(child_fd,event_fd,activity_fd);
    if (watch>=0) puts("INIT: monitoring kernel events and child exits");
    int supervised = stopping ? -1 : start_program("/serviced.elf", "--system");
    if (supervised < 0) puts("INIT: supervisor unavailable; remaining as reaper");
    int login = trusted_file("/init.login");
    int console_enabled = login || trusted_file("/init.console");
    int admin = login && !stopping && trusted_file("/init.sudo")
                ? start_program("/sudo.elf", "--broker") : -1;
    const char *console_path = login ? "/login-console.elf" : "/session-console.elf";
    int console = console_enabled && !stopping ? start_program((char*)console_path, NULL) : -1;
    if (console_enabled && console < 0) puts("INIT: native console unavailable; use recovery shell");
    int requested = 0, power = 0, login_restart = 0;
    unsigned fallback_polls=0;
    int64_t power_deadline=-1;
    const struct timespec pause = {0, 25000000};
    for (;;) {
        struct signalfd_siginfo notice;
        int rescan=0;
        for (int i=0;child_fd>=0 && i<24;i++)
            if (read(child_fd,&notice,sizeof notice)!=sizeof notice) break;
        for (int i=0;i<16;i++) {
            int status = 0;
            int child = waitpid(-1, &status, WNOHANG);
            if (child<=0) break;
            if (i==15) rescan=1;
            if (child == supervised) {
                supervised = -1;
                printf("INIT: supervisor exited %d; remaining as reaper\n", status);
            } else if (child == admin) {
                admin = -1;
                puts("INIT: package admin service stopped");
            } else if (child == console) {
                console = -1;
                login_restart = login && status == 0;
                printf(login ? "INIT: login service exited %d\n" :
                               "INIT: console service exited %d; use recovery shell\n", status);
            } else {
                printf("INIT: reaped adopted child %d exit %d\n", child, status);
            }
        }
        if (!power && __syscall1(SYS_INIT_POWER, OP_POWER_QUERY) > 0) {
            puts("INIT: orderly power request received");
            if (admin > 0) (void)kill(admin, SIGTERM);
            power = 1;
            int64_t now=elapsed_ns();
            power_deadline=now<0?-1:now+100000000000LL;
            fallback_polls=0;
        }
        if (login_restart && !power && !stopping) {
            long restart = __syscall0(SYS_CONSOLE_RESTART);
            if (restart != 1) {
                login_restart = 0;
                if (restart == 0) console = start_program((char*)console_path, NULL);
            }
        }
        for (int i = 0; event_fd >= 0 && i < 24; ++i) {
            struct service_event event;
            if (read(event_fd, &event, sizeof event) != sizeof event) break;
            if (!event.type) {
                puts("INIT: event history gap; resuming at oldest retained system event");
                continue;
            }
            if (event.type==OP_EVENT_PROCESS_EXIT)
                printf("INIT: observed process %d exit %d\n",(int)event.data[0],(int)event.data[2]);
            else if (event.type==OP_EVENT_ALLOC_PRESSURE)
                printf("INIT: allocation pressure pid=%llu pages=%llu free=%llu\n",
                       (unsigned long long)event.data[0],(unsigned long long)event.data[1],
                       (unsigned long long)event.data[2]);
            else if (event.type==OP_EVENT_POWER_REQUEST) {
                printf("INIT: power event mode=%u requester=%llu\n",(unsigned)event.data[0],
                       (unsigned long long)event.data[1]);
                if (!power) rescan=1;
            }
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
            } else if (event.type == OP_EVENT_FS_CONTENT) {
                printf("INIT: content %u actor=%u source=%llx amount=%llu\n",
                       (unsigned)event.data[0], (unsigned)event.data[1],
                       (unsigned long long)event.data[2], (unsigned long long)event.data[3]);
            } else if (event.type == OP_EVENT_DEVICE_ATTACH || event.type == OP_EVENT_DEVICE_DETACH) {
                printf("INIT: device %s type=%u bdf=%x port=%u speed=%u\n",
                       event.type == OP_EVENT_DEVICE_ATTACH ? "attach" : "detach",
                       (unsigned)event.data[0], (unsigned)event.data[1],
                       (unsigned)event.data[2], (unsigned)event.data[3]);
            } else if (event.type == OP_EVENT_DEVICE_LINK) {
                printf("INIT: link %u %s\n", (unsigned)event.data[0],
                       event.data[1] ? "up" : "down");
            }
        }
        if (power) {
            if (supervised <= 0 && console <= 0 && admin <= 0) {
                puts("INIT: supervisor and console reaped; syncing for power transition");
                long rc = __syscall1(SYS_INIT_POWER, OP_POWER_FINISH);
                if (rc < 0) {
                    puts("INIT: power transition refused; use recovery shell");
                    (void)__syscall1(SYS_INIT_POWER, OP_POWER_CANCEL);
                    power = 0;
                }
            } else if ((power_deadline>=0 && elapsed_ns()>=power_deadline) ||
                       (power_deadline<0 && ++fallback_polls>=4000)) {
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
        if (rescan) continue;
        struct epoll_event ready[3];
        if (watch<0) nanosleep(&pause,NULL);
        else (void)epoll_wait(watch,ready,3,(power||stopping)?25:500);
    }
}
