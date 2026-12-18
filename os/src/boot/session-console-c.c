#include <stdio.h>
#include <init_power.h>
#include <syscall_defs.h>
#include "../lib/libuser/syscall.h"
#include <signal.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

extern int console_claim(void);
extern int console_foreground(int pid);
#define LINE 256
#define ARGS 16

/* Small foreground service console. The full kernel console remains rescue-only. */
static int split(char *text, char **args) {
    int argc = 0;
    for (char *p = text; *p;) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;
        if (argc == ARGS) return -1;
        args[argc++] = p;
        while (*p && *p != ' ' && *p != '\t') ++p;
        if (*p) *p++ = 0;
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

static void run(char **args) {
    if (args[0][0] != '/') { puts("run: use an absolute ELF path"); return; }
    int ready[2];
    if (pipe(ready)) { puts("run: readiness pipe failed"); return; }
    int pid = fork(), status = 0;
    if (!pid) {
        close(ready[1]);
        char ready_byte;
        if (signal(SIGINT, SIG_DFL) == SIG_ERR || setpgid(0, 0) || read(ready[0], &ready_byte, 1) != 1 || ready_byte != 'y') _exit(127);
        close(ready[0]);
        char *const env[] = {NULL};
        execve(args[0], args, env);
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

int main(void) {
    if (signal(SIGINT, SIG_IGN) == SIG_ERR || setpgid(0, 0) || console_claim()) return 1;
    puts("OPERtur native console (type recovery for the kernel shell)");
    char line[LINE], *args[ARGS + 1];
    for (;;) {
        if (write(1, "USER> ", 6) != 6) return 1;
        int n = read(0, line, sizeof line - 1);
        if (n < 0) return 1;
        if (!n) continue;
        if (n == sizeof line - 1) { puts("line too long"); continue; }
        line[n] = 0;
        int argc = split(line, args);
        if (argc < 0) { puts("too many arguments"); continue; }
        if (!argc) continue;
        if (argc == 1 && (!strcmp(args[0], "exit") || !strcmp(args[0], "recovery"))) return 0;
        if (argc == 1 && (!strcmp(args[0], "poweroff") || !strcmp(args[0], "reboot"))) {
            int op = !strcmp(args[0], "reboot") ? OP_POWER_CONSOLE_REBOOT : OP_POWER_CONSOLE_OFF;
            if (__syscall1(SYS_INIT_POWER, op) == 0) return 0; /* Release the TTY and let PID 1 reap us. */
            puts("power request refused; use recovery shell");
            continue;
        }
        if (!strcmp(args[0], "help")) puts("help version pwd cd echo cat logread run recovery exit poweroff reboot");
        else if (!strcmp(args[0], "version")) {
            puts("OPERtur userspace console");
            show("/proc/version");
        }
        else if (!strcmp(args[0], "pwd") && argc == 1) {
            char cwd[LINE];
            if (!getcwd(cwd, sizeof cwd)) puts("pwd: failed");
            else puts(cwd);
        }
        else if (!strcmp(args[0], "cd") && argc == 2) {
            if (chdir(args[1])) puts("cd: failed");
        }
        else if (!strcmp(args[0], "echo")) {
            for (int i = 1; i < argc; ++i) printf("%s%s", i == 1 ? "" : " ", args[i]);
            puts("");
        }
        else if (!strcmp(args[0], "cat") && argc == 2) show(args[1]);
        else if (!strcmp(args[0], "logread") && argc == 1) show("/services.log");
        else if (!strcmp(args[0], "logread") && argc == 2 && !strcmp(args[1], "previous"))
            show("/services.log.1");
        else if (!strcmp(args[0], "run") && argc >= 2) run(args + 1);
        else puts("unknown command or arguments (try help)");
    }
}
