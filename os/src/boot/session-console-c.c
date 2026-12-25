#include <stdio.h>
#include <init_power.h>
#include <syscall_defs.h>
#include "../lib/libuser/syscall.h"
#include <signal.h>
#include <string.h>
#include <fcntl.h>
#include <file_info.h>
#include <dns_client.h>
#include <errno.h>
#include <pkg_system_store.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <file_output.h>

extern int console_claim(void);
extern int console_foreground(int pid);
#define LINE 256
#define ARGS 16

/* Command recall lives in this shell process, never on disk or in the TTY
 * shared with login and applications. The OPERTUR ioctl ABI uses a single
 * local flags word; preserve all unrelated bits and the control table. */
#define EDIT_ECHO    0x001U
#define EDIT_ICANON  0x002U
#define EDIT_ISIG    0x004U
#define HISTORY_CAP  16U
static char history[HISTORY_CAP][LINE];
static unsigned history_first, history_count;

static const char *history_at(unsigned index) {
    return history[(history_first + index) % HISTORY_CAP];
}

static void history_add(const char *raw, const char *command) {
    /* Only shell file/navigation and informational builtins. Don't recall
     * arbitrary programs, echo payloads, resolver input or shutdown. */
    /* Inline names: this starter ELF cannot require pointer relocations. */
    static const char commands[][8] = {
        "help", "version", "id", "pwd", "cd", "ls", "mkdir", "touch",
        "rm", "rmdir", "cp", "mv", "cat", "logread", "net",
    };
    unsigned i;
    for (i = 0; i < sizeof commands / sizeof commands[0]; i++)
        if (!strcmp(command, commands[i])) break;
    if (i == sizeof commands / sizeof commands[0]) return;
    if (history_count && !strcmp(history_at(history_count-1), raw)) return;
    if (history_count == HISTORY_CAP) {
        history_first = (history_first+1) % HISTORY_CAP;
        history_count--;
    }
    char *slot = history[(history_first + history_count++) % HISTORY_CAP];
    memset(slot, 0, LINE);
    memcpy(slot, raw, strlen(raw)+1);
}

static int emit(const char *s, size_t len) {
    return !len || write(1, s, len) == (ssize_t)len ? 0 : -1;
}

/* The cursor is always at the end; erase only the input, not USER>. */
static int recall_line(char line[LINE], unsigned *length, const char *replacement) {
    char erase[3*(LINE-2)];
    for (unsigned i = 0; i < *length; i++) memcpy(erase+3*i, "\b \b", 3);
    if (emit(erase, 3*(*length))) return -1;
    *length = (unsigned)strlen(replacement);
    memcpy(line, replacement, *length+1);
    return emit(line, *length);
}

/* +length on Enter, zero for an empty/canceled line, LINE-1 for overflow,
 * -1 if input/output failed. Terminal escape sequences are not commands. */
static int read_edited(char line[LINE], const struct termios *saved) {
    unsigned length = 0, nav = history_count, escape = 0, sequence = 0;
    int excess = 0;
    char draft[LINE] = {0};
    line[0] = 0;
    if (emit("USER> ", 6)) return -1;
    for (;;) {
        unsigned char c;
        ssize_t n = read(0, &c, 1);
        if (n != 1) return n < 0 ? -1 : 0;
        if (c == (unsigned char)saved->c_cc[0] || c == 3) {
            line[0] = 0;
            return emit("^C\n", 3) ? -1 : 0;
        }
        if (c == '\r' || c == '\n' || c == 4) {
            if (emit("\n", 1)) return -1;
            return excess ? LINE-1 : (int)length;
        }
        if (c == 27) {
            escape = 1;
            sequence = 0;
            continue;
        }
        if (escape == 1) {
            escape = c == '[' || c == 'O' ? 2 : 0;
            continue;
        }
        if (escape == 2) {
            if (c >= 0x40 && c <= 0x7e) {
                escape = 0;
                if (excess || sequence || (c != 'A' && c != 'B') || !history_count) continue;
                unsigned next = nav;
                if (c == 'A' && next) next--;
                if (c == 'B' && next < history_count) next++;
                if (next == nav) continue;
                if (nav == history_count) memcpy(draft, line, length+1);
                nav = next;
                excess = 0;
                if (recall_line(line, &length, nav < history_count ? history_at(nav) : draft))
                    return -1;
            } else if (++sequence > 12 || c < 0x20 || c > 0x3f) {
                escape = 0;
            }
            continue;
        }
        if (c == '\b' || c == 127) {
            if (!excess && length) {
                line[--length] = 0;
                if (emit("\b \b", 3)) return -1;
            }
        } else if (c >= ' ' || c == '\t') {
            if (c == '\t') c = ' ';
            if (length == LINE-2) {
                excess = 1;
                continue;
            }
            line[length++] = (char)c;
            line[length] = 0;
            if (emit((const char *)&c, 1)) return -1;
        }
    }
}

static int read_command(char line[LINE]) {
    struct termios saved;
    if (!ioctl(0, TCGETATTR, &saved)) {
        struct termios edit = saved;
        edit.c_lflag &= ~(EDIT_ECHO | EDIT_ICANON | EDIT_ISIG);
        if (!ioctl(0, TCSETATTR, &edit)) {
            int result = read_edited(line, &saved);
            /* All exits and every synchronous child dispatch use the
             * original line discipline, including ISIG for Ctrl+C. */
            if (ioctl(0, TCSETATTR, &saved)) return -1;
            return result;
        }
    }
    /* A non-TTY input path retains the original whole-line behavior. */
    if (emit("USER> ", 6)) return -1;
    return (int)read(0, line, LINE-1);
}

/* Small foreground service console. The full kernel console remains rescue-only. */
static int split(char *text, char **args) {
    int argc = 0;
    char *src = text, *dst = text;
    while (*src == ' ' || *src == '\t') ++src;
    while (*src) {
        if (argc == ARGS) return -1;
        args[argc++] = dst;
        char quote = 0;
        while (*src && (quote || (*src != ' ' && *src != '\t'))) {
            char c = *src++;
            if (quote && c == quote) {
                quote = 0;
                continue;
            }
            if (!quote && (c == '\'' || c == '"')) {
                quote = c;
                continue;
            }
            if (c == '\\' && quote != '\'') {
                if (!*src) return -2;
                c = *src++;
            }
            *dst++ = c;
        }
        if (quote) return -2;
        /* Consume the delimiter before overwriting it when dst == src. */
        while (*src == ' ' || *src == '\t') ++src;
        *dst++ = 0;
    }
    args[argc] = NULL;
    return argc;
}

static void show(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) { puts("cat: open failed"); return; }
    char buffer[256];
    int n;
    while ((n = read(fd, buffer, sizeof buffer)) > 0) {
        size_t offset = 0;
        while (offset < (size_t)n) {
            int wrote = write(1, buffer + offset, n - offset);
            if (wrote <= 0) { close(fd); return; }
            offset += wrote;
        }
    }
    if (n < 0) puts("cat: read failed");
    close(fd);
    puts("");
}

/* An entry name can contain control bytes; never emit terminal escapes. */
static void print_name(const char *name) {
    /* Submit each filename as a single console record, not one syscall
     * per character. Service logs may appear between lines, not inside one. */
    char output[LINE + 1];
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)name;
    for (; *p && n < sizeof output - 1; ++p)
        output[n++] = *p >= 32 && *p < 127 ? (char)*p : '?';
    output[n++] = '\n';
    (void)write(1, output, n);
}

static void list_files(int argc, char **args) {
    int all = 0, options = 1;
    const char *path = NULL;
    for (int i = 1; i < argc; ++i) {
        if (options && !strcmp(args[i], "--")) options = 0;
        else if (options && !strcmp(args[i], "-a")) all = 1;
        else if (path || (options && args[i][0] == '-')) {
            puts("Usage: ls [-a] [--] [path]");
            return;
        } else path = args[i];
    }
    if (!path) path = ".";
    vfs_stat_t st;
    if (file_lstat(path, &st)) {
        puts("ls: cannot access path");
        return;
    }
    if (!(st.flags & OP_FILE_DIRECTORY) || (st.flags & OP_FILE_SYMLINK)) {
        print_name(path);
        return;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        puts("ls: cannot open directory");
        return;
    }
    for (unsigned index = 0;; ++index) {
        char name[OP_DIR_NAME_CAP];
        int rc = dir_name_at(fd, index, name);
        if (rc <= 0) {
            if (rc < 0) puts("ls: cannot read directory");
            break;
        }
        if (all || name[0] != '.') print_name(name);
        if (index == (unsigned)-1) {
            puts("ls: directory index exhausted");
            break;
        }
    }
    close(fd);
}

static const char *env_value(char **env, const char *key) {
    size_t length = strlen(key);
    for (; env && *env; ++env)
        if (!strncmp(*env, key, length) && (*env)[length] == '=') return *env + length + 1;
    return NULL;
}

static void change_dir(int argc, char **args, char **env) {
    const char *path = env_value(env, "HOME");
    if (argc == 2) path = args[1];
    else if (argc != 1) { puts("Usage: cd [directory]"); return; }
    if (!path || !*path) path = "/";
    if (chdir(path)) puts("cd: cannot enter directory");
}

/* Create an empty file only when absent. Never truncate existing data,
 * and use exclusive creation so a race cannot redirect the open. */
static int touch_new(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL);
    if (fd >= 0) return close(fd);
    vfs_stat_t entry;
    if (!file_lstat(path, &entry) && !(entry.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK)))
        return 0;
    return -1;
}

static void create_paths(int argc, char **args, int directory) {
    int first = 1;
    if (argc > 1 && !strcmp(args[1], "--")) first = 2;
    if (first == argc) {
        puts(directory ? "Usage: mkdir [--] directory..." : "Usage: touch [--] file...");
        return;
    }
    /* Reject unsupported options before any path is changed. */
    if (first == 1)
        for (int i = first; i < argc; ++i)
            if (args[i][0] == '-') {
                puts(directory ? "Usage: mkdir [--] directory..." : "Usage: touch [--] file...");
                return;
            }
    for (int i = first; i < argc; ++i) {
        int result = directory ? mkdir(args[i]) : touch_new(args[i]);
        if (result < 0) {
            printf("%s: cannot create ", args[0]);
            print_name(args[i]);
        }
    }
}

static void remove_paths(int argc, char **args, int directory) {
    const char *usage = directory ? "Usage: rmdir [--] directory..." : "Usage: rm [--] file...";
    int first = argc > 1 && !strcmp(args[1], "--") ? 2 : 1;
    if (first == argc) { puts(usage); return; }
    if (first == 1)
        for (int i = first; i < argc; ++i)
            if (args[i][0] == '-') { puts(usage); return; }
    for (int i = first; i < argc; ++i) {
        if ((directory ? rmdir(args[i]) : unlink(args[i])) < 0) {
            printf("%s: cannot remove ", args[0]);
            print_name(args[i]);
        }
    }
}

/* Use the kernel's read-only interface view. Report local configuration,
 * not an internet connectivity verdict. */
static const char *interface_value(const char *name, const char *field, char value[40]) {
    char path[80];
    int n = snprintf(path, sizeof path, "/sys/class/net/%s/%s", name, field);
    if (n < 0 || (size_t)n >= sizeof path) return "unavailable";
    int fd = open(path, O_RDONLY);
    if (fd < 0) return "unavailable";
    int got = read(fd, value, 40);
    close(fd);
    if (got < 2 || got >= 40 || value[got - 1] != '\n') return "unavailable";
    value[--got] = 0;
    for (int i = 0; i < got; ++i)
        if ((unsigned char)value[i] < 32 || (unsigned char)value[i] > 126)
            return "unavailable";
    return value;
}

static void net_status(int argc, char **args) {
    if (argc != 2 || strcmp(args[1], "status")) {
        puts("Usage: net status");
        return;
    }
    netconfig_req_t req = { .op = NETCONFIG_GET_IPV4 };
    if (netconfig(&req) || req.prefix_len < 0 || req.prefix_len > 32) {
        puts("IPv4: unavailable");
    } else {
        const uint8_t *ip = req.addr4.bytes;
        if (!(ip[0] | ip[1] | ip[2] | ip[3])) puts("IPv4: not configured");
        else printf("IPv4: %u.%u.%u.%u/%u\n", (unsigned)ip[0], (unsigned)ip[1],
                    (unsigned)ip[2], (unsigned)ip[3], (unsigned)req.prefix_len);
    }
    int fd = open("/sys/class/net", O_RDONLY);
    if (fd < 0) { puts("Interfaces: unavailable"); return; }
    unsigned found = 0;
    for (unsigned i = 0; i < 64; ++i) {
        char name[OP_DIR_NAME_CAP], state[40], mtu[40], address[40];
        int rc = dir_name_at(fd, i, name);
        if (rc < 0) { puts("Interfaces: unable to read complete list"); break; }
        if (!rc) {
            if (!found) puts("Interfaces: none");
            break;
        }
        size_t len = strlen(name);
        if (!len || len > 15 || name[0] == '.') continue;
        int safe = 1;
        for (size_t j = 0; j < len; ++j) {
            unsigned char c = (unsigned char)name[j];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-')) safe = 0;
        }
        if (!safe) continue;
        const char *st = interface_value(name, "operstate", state);
        const char *mt = interface_value(name, "mtu", mtu);
        const char *mac = interface_value(name, "address", address);
        printf("%s: %s mtu=%s mac=%s\n", name, st, mt, mac);
        ++found;
    }
    close(fd);
}

static void move_file(int argc, char **args) {
    int first = argc > 1 && !strcmp(args[1], "--") ? 2 : 1;
    if (argc != first+2 || (first == 1 && (args[1][0] == '-' || args[2][0] == '-'))) {
        puts("Usage: mv [--] old-name new-name (same directory, no overwrite)");
        return;
    }
    const char *old = args[first], *new = args[first+1];
    if (!file_rename_local(old, new)) return;
    switch (errno) {
    case EEXIST: puts("mv: destination already exists; refusing overwrite"); break;
    case EINVAL: case ENAMETOOLONG:
        puts("mv: use regular-file names in the current directory"); break;
    case ENOENT: puts("mv: no such file or directory"); break;
    case EPERM: puts("mv: requires a writable directory you own that others cannot modify"); break;
    case ENOSYS: puts("mv: unsupported filesystem"); break;
    default: puts("mv: rename did not complete; check both names"); break;
    }
}

static void copy_file(int argc, char **args) {
    int first = argc > 1 && !strcmp(args[1], "--") ? 2 : 1;
    if (argc != first+2 || (first == 1 && (args[1][0] == '-' || args[2][0] == '-'))) {
        puts("Usage: cp [--] source destination-name");
        return;
    }
    const char *source = args[first];
    char dir[256], destination[256];
    if (output_paths(args[first+1], dir, destination)) {
        puts("cp: use a destination filename in a directory you own that others cannot modify");
        return;
    }
    vfs_stat_t before, opened, present;
    if (!file_lstat(destination, &present)) {
        puts("cp: destination already exists; refusing overwrite");
        return;
    }
    if (file_lstat(source, &before) || !(before.flags & OP_FILE_REGULAR)) {
        puts("cp: source must be an accessible regular file");
        return;
    }
    int input = open(source, O_RDONLY | O_NONBLOCK);
    if (input < 0) { puts("cp: cannot open source"); return; }
    if (file_fstat(input, &opened) || !(opened.flags & OP_FILE_REGULAR) ||
        opened.inode != before.inode || opened.size != before.size ||
        opened.uid != before.uid || opened.ctime != before.ctime || opened.mtime != before.mtime) {
        close(input);
        puts("cp: source changed while opening");
        return;
    }
    struct file_output out;
    if (file_output_begin(&out, dir)) {
        close(input);
        puts("cp: cannot stage output");
        return;
    }

    uint64_t remaining = opened.size;
    int ok = 1;
    uint8_t buffer[4096];
    while (remaining) {
        size_t want = remaining < sizeof buffer ? (size_t)remaining : sizeof buffer;
        int n = read(input, buffer, want);
        if (n <= 0 || file_output_write(&out, buffer, (size_t)n)) { ok = 0; break; }
        remaining -= (size_t)n;
    }
    vfs_stat_t after;
    if (ok && (file_fstat(input, &after) || !(after.flags & OP_FILE_REGULAR) ||
               after.inode != opened.inode || after.size != opened.size ||
               after.ctime != opened.ctime || after.mtime != opened.mtime)) ok = 0;
    if (close(input)) ok = 0;
    int debris;
    int result = file_output_finish(&out, destination, ok, &debris);
    if (debris) puts("cp: could not remove hidden temporary file");
    if (result < 0) puts("cp: could not complete copy without overwriting");
    else if (result) puts("cp: complete file published; persistence not confirmed");
}

static int hostname_valid(const char *name) {
    size_t total = strlen(name), label = 0;
    if (!total || total > 253) return 0;
    for (size_t i = 0; i < total; ++i) {
        unsigned char c = (unsigned char)name[i];
        if (c == '.') {
            if (!label || name[i - 1] == '-') return 0;
            label = 0;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || (c == '-' && label))) return 0;
        if (++label > 63) return 0;
    }
    return name[total - 1] != '-';
}

/* Query only the DHCP-provided resolver. The DNS subsystem supplies one
 * address for the selected family and enforces the request deadline. */
static void resolve_host(int argc, char **args) {
    const char *name = NULL;
    int ipv6 = 0;
    if (argc == 2 && args[1][0] != '-') name = args[1];
    else if (argc == 3 && (!strcmp(args[1], "-4") || !strcmp(args[1], "-6"))) {
        ipv6 = args[1][1] == '6';
        name = args[2];
    }
    if (!name) { puts("Usage: resolve [-4|-6] hostname"); return; }
    if (!hostname_valid(name)) { puts("resolve: invalid hostname"); return; }
    uint8_t ip[16];
    int rc = ipv6 ? dns_lookup6(name, ip, 3000) : dns_lookup4(name, ip, 3000);
    if (rc) {
        if (errno == ETIMEDOUT) puts("resolve: DNS query timed out");
        else if (errno == ENOENT) puts("resolve: no address found or no DNS server configured");
        else puts("resolve: DNS query failed");
        return;
    }
    if (ipv6) {
        unsigned word[8];
        for (unsigned i = 0; i < 8; ++i) word[i] = ((unsigned)ip[2*i] << 8) | ip[2*i+1];
        printf("%s AAAA %x:%x:%x:%x:%x:%x:%x:%x\n", name, word[0], word[1], word[2],
               word[3], word[4], word[5], word[6], word[7]);
    } else {
        printf("%s A %u.%u.%u.%u\n", name, (unsigned)ip[0], (unsigned)ip[1],
               (unsigned)ip[2], (unsigned)ip[3]);
    }
}

/* Implicit lookup is only for system commands. A literal run /path stays
 * available and uses the caller's existing credentials unchanged. */
static int system_entry(const char *path, unsigned kind, vfs_stat_t *st) {
    return !file_lstat(path, st) && !st->uid &&
           (st->flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK)) == kind &&
           !(st->mode & 022);
}

static int system_usr(void) {
    vfs_stat_t st;
    if (system_entry("/usr", OP_FILE_DIRECTORY, &st)) return 1;
    /* Package publication deliberately exposes /usr via this exact,
     * kernel-backed read-only selector. Do not follow arbitrary aliases. */
    char target[sizeof PKG_SYS_ACTIVE];
    return !file_lstat("/usr", &st) && !st.uid &&
           (st.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK)) == OP_FILE_SYMLINK &&
           readlink("/usr", target, sizeof target) == sizeof target - 1 &&
           !memcmp(target, PKG_SYS_ACTIVE, sizeof target - 1) &&
           system_entry(PKG_SYS_VIEW, OP_FILE_DIRECTORY, &st);
}

static int system_command(const char *name, char path[LINE]) {
    size_t length = 0;
    for (; name[length]; ++length) {
        unsigned char c = (unsigned char)name[length];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
            return 0;
    }
    if (!length || name[0] == '.' || name[0] == '-' || length >= LINE - sizeof "/usr/bin/")
        return 0;
    vfs_stat_t st;
    if (!system_entry("/", OP_FILE_DIRECTORY, &st)) return 0;
    const char *directories[] = {"/usr/bin", "/bin"};
    for (unsigned i = 0; i < 2; ++i) {
        const char *dir = directories[i];
        if ((!i && !system_usr()) || !system_entry(dir, OP_FILE_DIRECTORY, &st)) continue;
        size_t prefix = strlen(dir);
        memcpy(path, dir, prefix);
        path[prefix++] = '/';
        memcpy(path + prefix, name, length + 1);
        if (system_entry(path, 0, &st) && (st.mode & 0001)) return 1;
    }
    return 0;
}

static void run(const char *path, char **args, char **env) {
    int ready[2];
    if (pipe(ready)) { puts("run: readiness pipe failed"); return; }
    int pid = fork(), status = 0;
    if (!pid) {
        close(ready[1]);
        char ready_byte;
        if (signal(SIGINT, SIG_DFL) == SIG_ERR || setpgid(0, 0) || read(ready[0], &ready_byte, 1) != 1 || ready_byte != 'y') _exit(127);
        close(ready[0]);
        execve(path, args, env);
        puts("run: exec failed");
        _exit(127);
    }
    close(ready[0]);
    int delegated = pid > 0 && !setpgid(pid, pid) && !console_foreground(pid);
    if (delegated && write(ready[1], "y", 1) != 1) puts("run: readiness write failed");
    close(ready[1]);
    if (pid < 0 || waitpid(pid, &status, 0) != pid) puts("run: launch or wait failed");
    else if (status) printf("run: exit %d\n", status);
    if (delegated && console_foreground(0)) {
        puts("run: cannot restore console ownership");
        _exit(1);
    }
}

int main(int ignored_argc, char **ignored_argv, char **env) {
    if (signal(SIGINT, SIG_IGN) == SIG_ERR || setpgid(0, 0) || console_claim()) return 1;
    int account = geteuid() != 0;
    puts(account ? "OPERtur user console (type exit to end this session)" :
         "OPERtur native console (type recovery for the kernel shell)");
    char line[LINE], raw[LINE], *args[ARGS + 1];
    for (;;) {
        int n = read_command(line);
        if (n < 0) return 1;
        if (!n) continue;
        if (n == sizeof line - 1) { puts("line too long"); continue; }
        line[n] = 0;
        memcpy(raw, line, (size_t)n+1);
        int argc = split(line, args);
        if (argc == -2) { puts("unterminated quote or escape"); continue; }
        if (argc < 0) { puts("too many arguments"); continue; }
        if (!argc) continue;
        history_add(raw, args[0]);
        if (argc == 1 && (!strcmp(args[0], "exit") || (!account && !strcmp(args[0], "recovery"))))
            return 0;
        if (argc == 1 && (!strcmp(args[0], "poweroff") || !strcmp(args[0], "reboot"))) {
            int op = !strcmp(args[0], "reboot") ? OP_POWER_CONSOLE_REBOOT : OP_POWER_CONSOLE_OFF;
            if (__syscall1(SYS_INIT_POWER, op) == 0) return 0; /* Release the TTY and let PID 1 reap us. */
            puts("power request refused; use recovery shell");
            continue;
        }
        if (!strcmp(args[0], "help")) puts(account ? "help version id pwd cd ls mkdir touch rm rmdir cp mv history echo cat logread net resolve run exit" :
            "help version id pwd cd ls mkdir touch rm rmdir cp mv history echo cat logread net resolve run recovery exit poweroff reboot");
        else if (!strcmp(args[0], "version")) {
            puts("OPERtur userspace console");
            show("/proc/version");
        }
        else if (!strcmp(args[0], "pwd") && argc == 1) {
            char cwd[LINE];
            if (!getcwd(cwd, sizeof cwd)) puts("pwd: failed");
            else puts(cwd);
        }
        else if (!strcmp(args[0], "cd")) change_dir(argc, args, env);
        else if (!strcmp(args[0], "id") && argc == 1)
            printf("uid=%u gid=%u euid=%u egid=%u\n", getuid(), getgid(), geteuid(), getegid());
        else if (!strcmp(args[0], "mkdir")) create_paths(argc, args, 1);
        else if (!strcmp(args[0], "touch")) create_paths(argc, args, 0);
        else if (!strcmp(args[0], "rm")) remove_paths(argc, args, 0);
        else if (!strcmp(args[0], "rmdir")) remove_paths(argc, args, 1);
        else if (!strcmp(args[0], "cp")) copy_file(argc, args);
        else if (!strcmp(args[0], "mv")) move_file(argc, args);
        else if (!strcmp(args[0], "history")) {
            if (argc == 1) {
                if (!history_count) puts("history: empty");
                for (unsigned i = 0; i < history_count; i++) puts(history_at(i));
            } else if (argc == 2 && !strcmp(args[1], "-c")) {
                memset(history, 0, sizeof history);
                history_count = history_first = 0;
            } else puts("Usage: history [-c]");
        }
        else if (!strcmp(args[0], "echo")) {
            for (int i = 1; i < argc; ++i) printf("%s%s", i == 1 ? "" : " ", args[i]);
            puts("");
        }
        else if (!strcmp(args[0], "ls")) list_files(argc, args);
        else if (!strcmp(args[0], "cat") && argc == 2) show(args[1]);
        else if (!strcmp(args[0], "logread") && argc == 1) show("/services.log");
        else if (!strcmp(args[0], "logread") && argc == 2 && !strcmp(args[1], "previous"))
            show("/services.log.1");
        else if (!strcmp(args[0], "net")) net_status(argc, args);
        else if (!strcmp(args[0], "resolve")) resolve_host(argc, args);
        else if (!strcmp(args[0], "sudo")) {
            vfs_stat_t marker, binary;
            if (!account || !system_entry("/init.sudo", 0, &marker) ||
                !system_entry("/sudo.elf", 0, &binary)) puts("sudo: not enabled for this profile");
            else run("/sudo.elf", args, env);
        }
        else if (!strcmp(args[0], "run")) {
            if (argc < 2 || args[1][0] != '/') puts("run: use an absolute ELF path");
            else run(args[1], args + 1, env);
        } else {
            char path[LINE];
            if (system_command(args[0], path)) run(path, args, env);
            else puts("unknown command or arguments (try help)");
        }
    }
}
