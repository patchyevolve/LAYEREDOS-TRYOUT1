/* Opt-in service runner. A one-shot dependency must exit successfully.
 * No shell expansion: the trusted configuration supplies absolute ELF paths. */
#include <errno.h>
#include <fcntl.h>
#include <init_power.h>
#include <syscall_defs.h>
#include "../lib/libuser/syscall.h"
#include <file_info.h>
#include <service_group.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/time.h>

#define MAX_SERVICES 16
#define MAX_SERVICE_ENV 8
#define CONFIG_PATH "/services.conf"
#define LOG_PATH "/services.log"
#define LOG_ARCHIVE "/services.log.1"
#define LOG_LOCK "/tmp/serviced.log.lock"
#define LOG_LIMIT (256 * 1024)
#define LOG_CHUNK 4096
#define LOG_READ 512  /* Single SYS_READ transfer; a larger request can wait for more. */
#define STOP_PATH "/tmp/serviced.stop"
#define STOP_POLLS 25
#define START_POLLS 100
#define READY_POLLS 30
static const struct timespec interval = {0, 100000000};

struct service {
    char *name, *path, *after;
    unsigned deps, ancestors;
    int retries, state;
    int background, pid, group, attempt, failures;
    int exit_status, log_read;
    int notify, ready, ready_polls;
    char marker[64], heartbeat[64];
    unsigned health_ms;
    unsigned long long health_deadline;
    char *env[MAX_SERVICE_ENV + 1];
};

static char config[4097];
static int system_mode;
static struct service services[MAX_SERVICES];
static int count, order[MAX_SERVICES], ordered;
static int log_epoll = -1, log_fd = -1, log_error, log_owner;
static long log_size;
static char log_data[LOG_CHUNK], archive_data[LOG_CHUNK];

static int ident(const char *s) {
    if (!*s) return 0;
    for (; *s; ++s)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') ||
              *s == '-' || *s == '_')) return 0;
    return 1;
}

static char *next(char **p) {
    while (**p == ' ' || **p == '\t' || **p == '\r') ++*p;
    if (!**p) return NULL;
    char *s = *p;
    while (**p && **p != ' ' && **p != '\t' && **p != '\r') ++*p;
    if (**p) *(*p)++ = 0;
    return s;
}

/* Bounded literal KEY=VALUE tokens, never inherited from the launcher. */
static int service_env(struct service *s, char *token, unsigned index) {
    if (index >= MAX_SERVICE_ENV || strncmp(token, "env:", 4)) return -1;
    char *entry = token + 4, *equal = strchr(entry, '=');
    if (!equal || equal == entry || equal - entry > 31 || strlen(entry) > 127) return -1;
    for (const char *p = entry; p < equal; ++p) {
        if (!((*p >= 'A' && *p <= 'Z') || *p == '_' ||
              (p != entry && *p >= '0' && *p <= '9'))) return -1;
    }
    for (unsigned i = 0; i < index; ++i) {
        size_t key = equal - entry + 1; /* includes '=' to match only whole keys */
        if (!strncmp(s->env[i], entry, key)) return -1;
    }
    s->env[index] = entry;
    return 0;
}

/* An opt-in watchdog. Only a ready worker can declare real progress. */
static int configure_health(struct service *s, const char *value) {
    unsigned ms = 0;
    if (!s->notify || s->health_ms || !*value) return -1;
    for (; *value; ++value) {
        if (*value < '0' || *value > '9') return -1;
        ms = ms * 10 + (unsigned)(*value - '0');
        if (ms > 60000) return -1;
    }
    if (ms < 1000) return -1;
    s->health_ms = ms;
    return 0;
}

static int visit(int i) {
    struct service *s = &services[i];
    if (s->state == 1) return -1;
    if (s->state == 2) return 0;
    s->state = 1;
    for (int j = 0; j < count; ++j)
        if ((s->deps & (1U << j)) && visit(j)) return -1;
    s->state = 2;
    order[ordered++] = i;
    return 0;
}

static int trusted_file(const char *path) {
    vfs_stat_t st;
    return file_lstat(path, &st) == 0 && st.uid == 0 && !(st.mode & 022) &&
        !(st.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK));
}

static int load_config(void) {
    const char *path = system_mode ? "/etc/init.conf" : CONFIG_PATH;
    if (system_mode) {
        vfs_stat_t st;
        if (file_lstat(path, &st) < 0 && errno == ENOENT) path = "/init.default";
    }
    if (!trusted_file(path)) return -1;
    int fd = open(path, O_RDONLY), len = 0;
    if (fd < 0) return -1;
    while (len < (int)sizeof config) {
        int n = read(fd, config + len, sizeof config - len);
        if (n < 0) { close(fd); return -1; }
        if (!n) break;
        len += n;
    }
    close(fd);
    if (len == sizeof config) return -1;
    for (int i = 0; i < len; ++i) if (!config[i]) return -1;
    config[len] = 0;
    for (char *line = config; *line;) {
        char *end = strchr(line, '\n');
        if (end) *end = 0;
        char *cursor = line;
        char *name = next(&cursor);
        if (name && *name != '#') {
            char *path = next(&cursor), *after = next(&cursor), *retry = next(&cursor);
            char *token = next(&cursor);
            char *mode = NULL;
            if (token && (!strcmp(token, "background") || !strcmp(token, "notify"))) {
                mode = token;
                token = next(&cursor);
            }
            if (count == MAX_SERVICES || !ident(name) || strlen(name) > 31 ||
                !path || path[0] != '/' || !path[1] || strlen(path) > 127 ||
                (system_mode && (strchr(path + 1, '/') || !trusted_file(path))) ||
                !after || !retry || retry[0] < '0' || retry[0] > '3' ||
                retry[1]) return -1;
            for (int j = 0; j < count; ++j)
                if (!strcmp(name, services[j].name)) return -1;
            struct service *s = &services[count++];
            *s = (struct service){.name=name, .path=path, .after=after,
                .retries=retry[0]-'0', .background=mode != NULL, .log_read=-1,
                .notify=mode && !strcmp(mode, "notify")};
            unsigned envc = 0;
            for (; token; token = next(&cursor)) {
                if (!strncmp(token, "health:", 7)) {
                    if (configure_health(s, token + 7)) return -1;
                } else if (service_env(s, token, envc++)) return -1;
            }
        }
        if (!end) break;
        line = end + 1;
    }
    for (int i = 0; i < count; ++i) {
        struct service *s = &services[i];
        if (!strcmp(s->after, "-")) continue;
        for (char *dep = s->after; dep;) {
            char *comma = strchr(dep, ',');
            if (comma) *comma = 0;
            int j;
            for (j = 0; j < count; ++j)
                if (!strcmp(dep, services[j].name)) break;
            if (j == count || (s->deps & (1U << j))) return -1;
            if (services[j].background && (!services[j].notify || !s->background)) return -1;
            s->deps |= 1U << j;
            dep = comma ? comma + 1 : NULL;
        }
    }
    for (int i = 0; i < count; ++i)
        if (visit(i)) return -1;
    for (int i = 0; i < ordered; ++i) {
        struct service *s = &services[order[i]];
        s->ancestors = s->deps;
        for (int j = 0; j < count; ++j)
            if (s->deps & (1U << j)) s->ancestors |= services[j].ancestors;
    }
    return 0;
}

/* 1: trusted regular log; 0: absent; -1: invalid or unreadable. */
static int log_stat(const char *path, vfs_stat_t *st) {
    if (file_lstat(path, st) < 0) return errno == ENOENT ? 0 : -1;
    if (st->uid != geteuid() || (st->mode & 022) ||
        (st->flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK))) return -1;
    return 1;
}

/* Recovery-shell launches can have no open standard descriptors. Keep
 * internal handles away from 0/1/2, which retain their console meaning. */
static int private_fd(int fd) {
    if (fd < 0 || fd >= 3) return fd;
    int copy = fcntl(fd, F_DUPFD, 3);
    close(fd);
    return copy;
}

static int log_open(const char *path) {
    vfs_stat_t st;
    int state = log_stat(path, &st);
    return state < 0 ? -1 : private_fd(open(path, O_RDWR | (state ? 0 : O_CREAT | O_EXCL), 0600));
}

static void log_lost(void) {
    if (!log_error) puts("SERVICED: log storage unavailable; discarding service output");
    log_error = 1;
}

static int reopen_active(void) {
    if (log_fd >= 0 && close(log_fd)) { log_fd = -1; return -1; }
    log_fd = -1;
    if (unlink(LOG_PATH)) return -1;
    log_fd = log_open(LOG_PATH);
    if (log_fd < 0) return -1;
    log_size = 0;
    return 0;
}

/* Publish the old active inode as the archive, then remove its active name.
 * No data copy on the monitoring path. If a cut leaves both names, the
 * next supervisor can finish that transition without truncating the archive. */
static int rotate_log(void) {
    vfs_stat_t active, archive;
    int prior = log_stat(LOG_ARCHIVE, &archive);
    if (log_stat(LOG_PATH, &active) != 1 || prior < 0 ||
        (prior && active.inode == archive.inode)) return -1;
    if (fsync(log_fd) || (prior && unlink(LOG_ARCHIVE)) ||
        link(LOG_PATH, LOG_ARCHIVE) || fsync(log_fd)) return -1;
    return reopen_active();
}

/* One-time migration before any workers start. An old unbounded log
 * remains unchanged if copying or syncing its bounded tail fails. */
static int migrate_log(void) {
    vfs_stat_t active, archive;
    int prior = log_stat(LOG_ARCHIVE, &archive);
    if (log_stat(LOG_PATH, &active) != 1 || prior < 0 ||
        (prior && active.inode == archive.inode)) return -1;
    int old = log_open(LOG_ARCHIVE);
    if (old < 0) return -1;
    long keep = LOG_LIMIT;
    int ok = !ftruncate(old, 0) &&
        lseek(log_fd, log_size - keep, SEEK_SET) == log_size - keep;
    while (ok && keep) {
        int want = keep > LOG_CHUNK ? LOG_CHUNK : (int)keep;
        int got = read(log_fd, archive_data, want);
        if (got <= 0 || write(old, archive_data, got) != got) ok = 0;
        else keep -= got;
    }
    if (ok && fsync(old)) ok = 0;
    if (close(old)) ok = 0;
    if (!ok || ftruncate(log_fd, 0) || lseek(log_fd, 0, SEEK_SET) != 0) return -1;
    log_size = 0;
    return 0;
}

static void start_logging(void) {
    log_epoll = epoll_create1(0);
    if (log_epoll < 0) { log_lost(); return; }
    int fd = open(LOG_LOCK, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (fd < 0) { log_lost(); return; }
    log_owner = 1;
    close(fd);
    log_fd = log_open(LOG_PATH);
    if (log_fd < 0 || (log_size = lseek(log_fd, 0, SEEK_END)) < 0) {
        log_lost();
        return;
    }
    vfs_stat_t active, archive;
    if (log_stat(LOG_PATH, &active) == 1 && log_stat(LOG_ARCHIVE, &archive) == 1 &&
        active.inode == archive.inode) {
        if (log_size != LOG_LIMIT || fsync(log_fd) || reopen_active()) log_lost();
    } else if (log_size > LOG_LIMIT && migrate_log()) log_lost();
}

static void save_log(int len) {
    for (int offset = 0; !log_error && offset < len;) {
        if (log_size == LOG_LIMIT && rotate_log()) { log_lost(); return; }
        int want = len - offset;
        if (want > LOG_LIMIT - log_size) want = (int)(LOG_LIMIT - log_size);
        if (write(log_fd, log_data + offset, want) != want) { log_lost(); return; }
        log_size += want;
        offset += want;
    }
}

static void close_log_pipe(struct service *s) {
    if (s->log_read < 0) return;
    epoll_ctl(log_epoll, EPOLL_CTL_DEL, s->log_read, NULL);
    close(s->log_read);
    s->log_read = -1;
}

static void drain_logs(void) {
    if (log_epoll < 0) return;
    struct epoll_event events[MAX_SERVICES];
    /* SYS_READ uses 512-byte kernel transfers. Do not request more
     * from a ready pipe: it can fill the first transfer then block waiting
     * for the next. Recheck readability between each bounded read. */
    int buffered = 0;
    for (int pass = 0; pass < LOG_CHUNK / LOG_READ; ++pass) {
        int n = epoll_wait(log_epoll, events, MAX_SERVICES, 0);
        if (n <= 0) break;
        for (int i = 0; i < n; ++i) {
            if (events[i].data >= (unsigned)count) continue;
            struct service *s = &services[events[i].data];
            if (s->log_read < 0) continue;
            if (buffered > LOG_CHUNK - LOG_READ) { save_log(buffered); buffered = 0; }
            int got = read(s->log_read, log_data + buffered, LOG_READ);
            if (got > 0) buffered += got;
            else if (got == 0 || errno != EINTR) close_log_pipe(s);
        }
    }
    save_log(buffered);
}

static int spawn(struct service *s) {
    if (system_mode && !trusted_file(s->path)) return -1;
    if (s->notify) {
        unsigned char random[16];
        const char hex[] = "0123456789abcdef";
        const char prefix[] = "/tmp/serviced.ready.";
        if (getrandom(random, sizeof random, 0) != sizeof random) return -1;
        memcpy(s->marker, prefix, sizeof prefix);
        char *end = s->marker + sizeof prefix - 1;
        for (unsigned i = 0; i < sizeof random; ++i) {
            *end++ = hex[random[i] >> 4];
            *end++ = hex[random[i] & 15];
        }
        *end = 0;
        if (s->health_ms) {
            memcpy(s->heartbeat, s->marker, (size_t)(end - s->marker));
            memcpy(s->heartbeat + (end - s->marker), ".beat", sizeof ".beat");
        }
    }
    int io[2] = {-1, -1};
    if (log_epoll >= 0 && !pipe(io)) {
        io[0] = private_fd(io[0]);
        io[1] = private_fd(io[1]);
        struct epoll_event ev = {.events=EPOLLIN | EPOLLHUP, .data=(unsigned)(s - services)};
        if (io[0] >= 3 && io[1] >= 3 &&
            !epoll_ctl(log_epoll, EPOLL_CTL_ADD, io[0], &ev)) s->log_read = io[0];
        else {
            if (io[0] >= 0) close(io[0]);
            if (io[1] >= 0) close(io[1]);
            io[0] = io[1] = -1;
        }
    }
    if (io[1] < 0 && !log_error) puts("SERVICED: service output pipe unavailable");
    int child = service_fork();
    if (child < 0) {
        close_log_pipe(s);
        if (io[1] >= 0) close(io[1]);
        return -1;
    }
    if (!child) {
        for (int i = 0; i < count; ++i)
            if (services[i].log_read >= 3) close(services[i].log_read);
        if (log_epoll >= 3) close(log_epoll);
        if (log_fd >= 3) close(log_fd);
        int dest = io[1] >= 0 ? io[1] : open("/dev/null", O_WRONLY);
        if (dest < 0 || (dest != 1 && dup2(dest, 1) < 0) ||
            (dest != 2 && dup2(dest, 2) < 0)) _exit(125);
        if (dest != 1 && dest != 2) close(dest);
        char *const argv[] = {s->path, s->notify ? s->marker : NULL,
            s->health_ms ? s->heartbeat : NULL, NULL};
        execve(s->path, argv, s->env);
        _exit(127);
    }
    if (io[1] >= 0) close(io[1]);
    return child;
}

static int power_requested(void) {
    return system_mode && __syscall1(SYS_INIT_POWER, OP_POWER_QUERY) > 0;
}

static int legacy_stop_requested(void) {
    vfs_stat_t st;
    return file_lstat(STOP_PATH, &st) == 0 && st.uid == geteuid() &&
        !(st.flags & (OP_FILE_SYMLINK | OP_FILE_DIRECTORY));
}

static int stop_requested(void) {
    return power_requested() || legacy_stop_requested();
}

static int trusted_marker(const char *path) {
    vfs_stat_t st;
    return file_lstat(path, &st) == 0 && st.uid == geteuid() && !(st.mode & 022) &&
        !(st.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK));
}

static void remove_marker(const char *path) {
    if (trusted_marker(path)) unlink(path);
}

static void spawned(struct service *s) {
    s->exit_status = -1;
    int pid = spawn(s);
    s->pid = s->group = pid > 0 ? pid : 0;
}

static void collect_leader(struct service *s) {
    if (s->pid <= 0) return;
    int status = -1;
    int ret = waitpid(s->pid, &status, WNOHANG);
    if (ret) {
        s->exit_status = ret == s->pid ? status : -1;
        s->pid = 0;
    }
}

static unsigned long long monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) return 0;
    return (unsigned long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Both elapsed time and the number of polls are bounded. An unreapable
 * kernel wait is reported, not turned into unsafe cross-CPU teardown. */
static int poll_group(struct service *s, int polls) {
    unsigned long long end = monotonic_ms() + 100ULL * polls;
    for (int i = 0; ; ++i) {
        drain_logs();
        collect_leader(s);
        int live = service_group(s->group, OP_SERVICE_QUERY);
        if (live < 0) return -1;
        if (!live && !s->pid) return 0;
        if (i == polls || monotonic_ms() >= end) return 1;
        nanosleep(&interval, NULL);
    }
}

static void clear_group(struct service *s) {
    /* The group has exited. Drain its final pipe contents before closing. */
    drain_logs();
    close_log_pipe(s);
    if (s->notify) remove_marker(s->marker);
    if (s->health_ms) remove_marker(s->heartbeat);
    s->group = 0;
}

static int stop_group(struct service *s) {
    if (!s->group) return 0;
    collect_leader(s);
    int live = service_group(s->group, OP_SERVICE_QUERY);
    if (live < 0) return 1;
    int forced = 0;
    if (live) {
        printf("SERVICED: requesting stop for %s\n", s->name);
        service_group(s->group, OP_SERVICE_TERM);
    }
    int waiting = poll_group(s, STOP_POLLS);
    if (waiting > 0) {
        forced = 1;
        printf("SERVICED: forcing service group %s after grace period\n", s->name);
        service_group(s->group, OP_SERVICE_FORCE);
        waiting = poll_group(s, STOP_POLLS);
    }
    if (waiting) {
        printf("SERVICED: %s not fully stopped; no restart\n", s->name);
        return 1;
    }
    printf("SERVICED: stop result %s exit %d\n", s->name, s->exit_status);
    clear_group(s);
    return forced || s->exit_status != 0;
}

static int stop_services(void) {
    int failed = 0;
    puts("SERVICED: stopping");
    for (int i = ordered - 1; i >= 0; --i)
        failed |= stop_group(&services[order[i]]);
    if (legacy_stop_requested() && unlink(STOP_PATH)) failed = 1;
    sync();
    puts(failed ? "SERVICED: stop completed with failures" : "SERVICED: stopped cleanly");
    return failed;
}

static int launch(struct service *s) {
    spawned(s);
    if (!s->group) return -1;
    unsigned long long end = monotonic_ms() + START_POLLS * 100ULL;
    for (int i = 0; ; ++i) {
        if (stop_requested()) return -2;
        drain_logs();
        collect_leader(s);
        if (!s->pid) break;
        if (i == START_POLLS || monotonic_ms() >= end) {
            printf("SERVICED: startup deadline exceeded for %s\n", s->name);
            stop_group(s);
            return -1;
        }
        nanosleep(&interval, NULL);
    }
    int live = service_group(s->group, OP_SERVICE_QUERY);
    if (live) return stop_group(s) ? -1 : s->exit_status;
    clear_group(s);
    return s->exit_status;
}

/* Readiness is per launch; a later failure spends one retry, but being
 * paused by a prerequisite does not. A successful exit is not restarted. */
static void worker_failed(struct service *s) {
    if (++s->failures > s->retries) {
        printf("SERVICED: retry budget exhausted for %s\n", s->name);
        s->state = 5;
    }
}

static int prerequisites(const struct service *s) {
    int pending = 0;
    for (int j = 0; j < count; ++j) {
        if (!(s->deps & (1U << j))) continue;
        const struct service *dep = &services[j];
        if (!dep->background) {
            if (dep->state != 3) return -1;
        } else {
            if (dep->state != 4) return -1;
            if (!dep->pid || !dep->ready) pending = 1;
        }
    }
    return pending;
}

static int monitor(void) {
    int failed = 0, pending;
    do {
        if (stop_requested()) return failed | stop_services();
        pending = 0;
        drain_logs();
        unsigned loss = 0, successful = 0, unknown = 0;
        /* Observe all exits and timeouts before launching anything. In
         * particular, do not let an old marker satisfy a descendant. */
        for (int i = 0; i < ordered; ++i) {
            int idx = order[i];
            struct service *s = &services[idx];
            if (!s->background || !s->group) continue;
            unsigned bit = 1U << idx;
            collect_leader(s);
            if (s->state != 4) {
                /* A previously undrainable group is never restarted, but
                 * keep ownership until it exits or shutdown is requested. */
                if (!s->pid && !service_group(s->group, OP_SERVICE_QUERY)) clear_group(s);
                else pending = 1;
                continue;
            }
            if (!s->pid) {
                printf("SERVICED: %s exit %d\n", s->name, s->exit_status);
                loss |= bit;
                if (s->exit_status == 0 && (!s->notify || s->ready)) successful |= bit;
                if (s->exit_status < 0) unknown |= bit;
            } else if (s->notify && !s->ready) {
                if (trusted_marker(s->marker)) {
                    s->ready = 1;
                    s->health_deadline = monotonic_ms() + s->health_ms;
                    printf("SERVICED: ready %s\n", s->name);
                } else if (++s->ready_polls >= READY_POLLS) {
                    printf("SERVICED: readiness timed out for %s\n", s->name);
                    loss |= bit;
                }
            } else if (s->health_ms) {
                unsigned long long now = monotonic_ms();
                if (trusted_marker(s->heartbeat) && !unlink(s->heartbeat))
                    s->health_deadline = now + s->health_ms;
                else if (now >= s->health_deadline) {
                    printf("SERVICED: health timed out for %s\n", s->name);
                    loss |= bit;
                }
            }
        }

        /* Drain the failed providers and their live transitive dependents
         * in reverse graph order before any provider can restart. */
        unsigned unsafe = 0;
        for (int i = ordered - 1; loss && i >= 0; --i) {
            int idx = order[i];
            struct service *s = &services[idx];
            unsigned bit = 1U << idx;
            if (!(loss & (bit | s->ancestors))) continue;
            if (stop_requested()) return failed | stop_services();
            s->ready = 0;
            if (!s->group) continue;
            if (!(loss & bit))
                printf("SERVICED: pausing %s (dependency lost)\n", s->name);
            stop_group(s);
            if (s->group) {
                unsafe |= bit | s->ancestors;
                s->state = 5;
                failed = pending = 1;
            }
        }
        for (int i = 0; i < ordered; ++i) {
            int idx = order[i];
            struct service *s = &services[idx];
            unsigned bit = 1U << idx;
            if (!(loss & bit)) continue;
            if (unsafe & bit) {
                printf("SERVICED: refusing restart of %s (group not drained)\n", s->name);
                s->state = 5;
            } else if (unknown & bit) s->state = 5;
            else if (successful & bit) s->state = 3;
            else worker_failed(s);
            if (s->state == 5) failed = 1;
        }

        for (int i = 0; i < ordered; ++i) {
            struct service *s = &services[order[i]];
            if (!s->background || s->state != 4) continue;
            if (s->pid > 0) { pending = 1; continue; }
            int deps = prerequisites(s);
            if (deps < 0) {
                printf("SERVICED: skipped %s (dependency unavailable)\n", s->name);
                s->state = 5;
                failed = 1;
                continue;
            }
            if (deps || (loss & (1U << order[i]))) { pending = 1; continue; }
            if (stop_requested()) return failed | stop_services();
            s->ready = s->ready_polls = 0;
            printf("SERVICED: starting %s attempt %d (background)\n", s->name, ++s->attempt);
            spawned(s);
            if (!s->pid) {
                printf("SERVICED: %s could not start\n", s->name);
                worker_failed(s);
                if (s->state == 5) failed = 1;
            }
            /* Give descendants a pass to observe exhaustion or readiness. */
            pending = 1;
        }
        if (pending) nanosleep(&interval, NULL);
    } while (pending);
    return failed;
}

static int supervise(void) {
    int failed = 0;
    for (int i = 0; i < ordered; ++i) {
        if (stop_requested()) return failed | stop_services();
        struct service *s = &services[order[i]];
        int broken = 0;
        for (int j = 0; j < count; ++j)
            if ((s->deps & (1U << j)) && !services[j].notify && services[j].state != 3) broken = 1;
        if (broken) {
            printf("SERVICED: skipped %s (dependency failed)\n", s->name);
            failed = 1;
            continue;
        }
        if (s->background) { s->state = 4; continue; }
        int ok = 0;
        for (int attempt = 1; attempt <= s->retries + 1; ++attempt) {
            printf("SERVICED: starting %s attempt %d\n", s->name, attempt);
            int status = launch(s);
            if (status == -2) return failed | stop_services();
            if (!status) { ok = 1; break; }
            printf("SERVICED: %s exit %d\n", s->name, status);
            if (s->group) break;
        }
        if (ok) s->state = 3;
        else failed = 1;
    }
    failed |= monitor();
    puts(failed ? "SERVICED: finished with failures" : "SERVICED: finished successfully");
    return failed;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--system") && getppid() == 1 && !geteuid())
        system_mode = 1;
    else if (argc != 1) return 2;
    if (power_requested()) return 0;  /* No services have been started. */
    if (legacy_stop_requested()) { puts("SERVICED: stale stop request"); return 1; }
    if (load_config()) { puts("SERVICED: invalid configuration"); return 1; }
    if (count) start_logging();
    int result = supervise();
    if (log_fd >= 0) {
        if (fsync(log_fd)) log_lost();
        close(log_fd);
    }
    if (log_epoll >= 0) close(log_epoll);
    if (log_owner && unlink(LOG_LOCK)) puts("SERVICED: could not clear log lock");
    return result;
}
