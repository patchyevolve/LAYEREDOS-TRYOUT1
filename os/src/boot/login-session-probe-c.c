/* Disposable authentication integration fixture. */
#include <fcntl.h>
#include <errno.h>
#include <file_info.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Exercise access-mode authorization only on disposable fixture files. */
static int check_open_access(void) {
    static const char sink[] = "/open-check/write-only";
    static const char note[] = "/open-check/read-write";
    int fd = open(sink, O_WRONLY);
    if (fd < 0 || close(fd)) return -1;
    if (open(sink, O_RDWR) >= 0 || errno != EPERM) return -1;
    if (open(sink, O_RDONLY) >= 0 || errno != EPERM) return -1;
    if (open(note, O_WRONLY | O_RDWR) >= 0 || errno != EINVAL) return -1;
    if (open(note, O_RDONLY | O_TRUNC) >= 0 || errno != EPERM) return -1;
    if (open("trunc-must-not-create", O_RDONLY | O_CREAT | O_TRUNC) >= 0 || errno != EPERM)
        return -1;
    vfs_stat_t unexpected;
    if (!file_lstat("trunc-must-not-create", &unexpected)) return -1;
    fd = open(note, O_RDWR);
    char bytes[16] = {0};
    if (fd < 0 || read(fd, bytes, sizeof bytes) != 9 || memcmp(bytes, "unchanged", 9) || close(fd))
        return -1;
    return 0;
}

static int check_copy_content(void) {
    unsigned char buffer[512];
    int fd = open("copied data.bin", O_RDONLY);
    if (fd < 0) return -1;
    unsigned total = 0;
    int n;
    while ((n = read(fd, buffer, sizeof buffer)) > 0) {
        for (int i = 0; i < n; ++i, ++total)
            if (buffer[i] != (unsigned char)(total * 73U + 19U)) return -1;
    }
    if (n < 0 || total != 32771 || close(fd)) return -1;
    fd = open("empty-copy", O_RDONLY);
    if (fd < 0 || read(fd, buffer, sizeof buffer) != 0 || close(fd)) return -1;
    return 0;
}

int main(int argc, char **argv, char **env) {
    if ((argc != 2 && (argc != 3 || strcmp(argv[2], "linger"))) ||
        (strcmp(argv[1], "alice") && strcmp(argv[1], "bob"))) return 1;
    int alice = !strcmp(argv[1], "alice");
    uid_t uid = alice ? 1001 : 2001;
    gid_t gid = alice ? 1002 : 2002;
    char want[48], actual[48], home[32];
    snprintf(home, sizeof home, "/home/%s", argv[1]);
    if (getuid() != uid || geteuid() != uid || getgid() != gid || getegid() != gid ||
        !getcwd(actual, sizeof actual) || strcmp(home, actual)) return 2;
    snprintf(want, sizeof want, "HOME=%s", home);
    int have_home = 0, have_user = 0, have_path = 0;
    char user[40];
    snprintf(user, sizeof user, "USER=%s", argv[1]);
    for (; env && *env; ++env) {
        have_home |= !strcmp(*env, want);
        have_user |= !strcmp(*env, user);
        have_path |= !strcmp(*env, "PATH=/usr/bin:/bin");
    }
    if (!have_home || !have_user || !have_path) return 3;
    if (check_open_access()) { puts("OPEN ACCESS FAIL"); return 8; }
    puts("OPEN ACCESS PASS");
    int fd = open("/home/alice/saved", O_RDONLY);
    if (alice) {
        if (fd >= 0) close(fd);
        else {
            fd = open("saved", O_WRONLY | O_CREAT | O_EXCL);
            if (fd < 0 || write(fd, "alice-home-persisted", 20) != 20 || close(fd)) return 4;
        }
    } else if (fd >= 0) { close(fd); return 5; }
    if (argc == 3) {
        int fds[2];
        if (pipe(fds)) return 6;
        pid_t child = fork();
        if (child < 0) return 6;
        /* Keep the pipe writer in the fixture child so the read cannot
         * finish before the logout guard; no dependency on guest clocks. */
        if (!child) { char marker; (void)read(fds[0], &marker, 1); _exit(0); }
        close(fds[0]);
        close(fds[1]);
    }
    if (argc != 3 && symlink("/open-check", "rm-link")) return 9;
    if (argc != 3) {
        if (check_copy_content()) { puts("COPY CONTENT FAIL"); return 10; }
        puts("COPY CONTENT PASS");
    }
    printf("AUTH SESSION PASS %s\n", argv[1]);
    return 0;
}
