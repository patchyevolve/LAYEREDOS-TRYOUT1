/* This program is shipped only in disposable test images, never as a login. */
#include <fcntl.h>
#include <file_info.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/ioctl.h>

extern int console_claim(void);

int main(void) {
    if (getppid() != 1 || setpgid(0, 0) || console_claim()) return 1;
    int elevated_fd = open("/root-fixture", O_RDONLY);
    if (elevated_fd < 3 || !console_enter_user(0, 1002)) return 2;
    if (console_enter_user(1001, 1002)) return 3;
    unsigned long caps = ~0UL;
    char c;
    if (getuid() != 1001 || geteuid() != 1001 || getgid() != 1002 || getegid() != 1002 ||
        capget(getpid(), &caps) || caps || prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1 ||
        read(elevated_fd, &c, 1) >= 0 || !setuid(0) ||
        !console_enter_user(2001, 2002) || console_claim()) return 4;
    if (chdir("/home/fixture")) return 5;
    int fd = open("saved", O_WRONLY | O_CREAT | O_EXCL);
    if (fd < 0 || write(fd, "ok", 2) != 2 || close(fd)) return 6;
    vfs_stat_t st;
    if (file_lstat("saved", &st) || st.uid != 1001 || st.gid != 1002) return 7;
    struct termios saved;
    if (ioctl(0, TCGETATTR, &saved) || ioctl(0, TCSETATTR, &saved)) return 8;
    pid_t child = fork();
    if (child < 0) return 9;
    if (!child) {
        pid_t own = getpid();
        if (setpgid(0, 0) || ioctl(0, TCSETATTR, &saved) >= 0 ||
            ioctl(0, TIOCSPGRP, &own) >= 0 || read(0, &c, 1) >= 0) _exit(10);
        _exit(0);
    }
    int status;
    if (waitpid(child, &status, 0) != child || status) return 11;
    puts("LOGIN TTY ISOLATION PASS");
    puts("CREDENTIAL HANDOFF PASS");
    return 42;
}
