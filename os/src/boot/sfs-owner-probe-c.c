#include <fcntl.h>
#include <file_info.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const char *scratch = "/owner-fixture";
static const char *private_file = "/owner-fixture/private";
static const char *owned_dir = "/owner-fixture/dir";
static const char *owned_link = "/owner-fixture/link";
static const char *inner = "/owner-fixture/dir/public";
static const char *alias = "/owner-fixture/alias";

/* Test media supplies these two identical ELF files with distinct owners.
 * They lower the fixture's effective UID; neither grants root capability. */
static int actor(const char *action) {
    int other = !strcmp(action, "denied");
    if (capset(0) || geteuid() != (other ? 2001U : 1001U) || getegid()) return 10;
    if (!strcmp(action, "create")) {
        int fd = open(private_file, O_WRONLY | O_CREAT | O_EXCL);
        if (fd < 0 || write(fd, "C", 1) != 1 || close(fd) ||
            chmod(private_file, 0600) || mkdir(owned_dir) ||
            symlink("private", owned_link) || chmod(owned_dir, 0700)) return 12;
        fd = open(inner, O_WRONLY | O_CREAT | O_EXCL);
        if (fd < 0 || write(fd, "D", 1) != 1 || close(fd) ||
            chmod(inner, 0644) || symlink("dir/public", alias)) return 20;
    } else if (other) {
        const char* deny[] = {private_file, inner, alias, "/owner-fixture/dir/./public"};
        for (unsigned i = 0; i < sizeof deny / sizeof deny[0]; ++i) {
            int fd = open(deny[i], O_RDONLY);
            if (fd >= 0) { close(fd); return 13; }
        }
        if (!chdir(owned_dir) || !chdir("/owner-fixture/dir/..") ||
            !chdir("/home/alice")) return 21;
    } else if (!strcmp(action, "read")) {
        int fd = open(private_file, O_RDONLY);
        char c = 0;
        if (fd < 0 || read(fd, &c, 1) != 1 || c != 'C' || close(fd)) return 14;
        if (chdir("/home/alice")) return 22;
        fd = open("welcome.txt", O_RDONLY);
        char welcome[8];
        if (fd < 0 || read(fd, welcome, sizeof welcome) != sizeof welcome ||
            memcmp(welcome, "welcome\n", sizeof welcome) || close(fd) ||
            chdir(owned_dir)) return 24;
        fd = open("public", O_RDONLY);
        if (fd < 0 || read(fd, &c, 1) != 1 || c != 'D' || close(fd)) return 23;
    } else return 15;

    /* Check that a real fork inherits the reduced identity. */
    pid_t child = fork();
    if (child < 0) return 16;
    if (!child) _exit(geteuid() == (other ? 2001U : 1001U) ? 0 : 17);
    int status = 0;
    return waitpid(child, &status, 0) != child || status ? 18 : 0;
}

static int access_as(char *action, int other) {
    pid_t pid = fork();
    if (pid < 0) return 1;
    if (!pid) {
        char *path = other ? "/owner-b.elf" : "/owner-a.elf";
        char *const argv[] = {path, action, NULL}, *const env[] = {NULL};
        execve(path, argv, env);
        _exit(19);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || status) {
        printf("SFS creator action %s status %d\n", action, status);
        return 1;
    }
    return 0;
}

static int check_created(int old, int append) {
    if (old) return 0;
    vfs_stat_t home;
    if (file_lstat("/home/alice", &home) || !(home.flags & OP_FILE_DIRECTORY) ||
        home.uid != 1001 || home.gid != 1002 || (home.mode & 0777) != 0700) return 6;
    if (append && (mkdir(scratch) || chmod(scratch, 0777) ||
                   access_as("create", 0))) return 2;
    if (access_as("denied", 1) || access_as("read", 0)) return 3;
    const char *paths[] = {private_file, owned_dir, owned_link};
    const unsigned kinds[] = {0, OP_FILE_DIRECTORY, OP_FILE_SYMLINK};
    for (unsigned i = 0; i < 3; i++) {
        vfs_stat_t st;
        if (file_lstat(paths[i], &st) || st.uid != 1001 || st.gid != 0 ||
            (st.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK)) != kinds[i]) return 4;
        if (!i && (st.mode & 0777) != 0600) return 5;
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *path = "/ownership-check";
    if (argc != 2) return 1;
    if (!strcmp(argv[0], "/owner-a.elf") || !strcmp(argv[0], "/owner-b.elf"))
        return actor(argv[1]);
    int old = !strcmp(argv[1], "legacy");
    int append = !strcmp(argv[1], "append");
    if (!old && !append && strcmp(argv[1], "cold")) return 2;
    vfs_stat_t st;
    uint32_t uid = old ? 0 : 1001, gid = old ? 0 : 1002;
    if (file_lstat(path, &st) || st.uid != uid || st.gid != gid ||
        st.size != (old || append ? 1U : 2U)) return 3;
    if (append) {
        int fd = open(path, O_WRONLY | O_APPEND);
        if (fd < 0 || write(fd, "B", 1) != 1 || close(fd)) return 4;
        if (file_lstat(path, &st) || st.uid != uid || st.gid != gid || st.size != 2) return 5;
    }
    int fd = open(path, O_RDONLY);
    char content[2];
    int wanted = old ? 1 : 2;
    if (fd < 0 || read(fd, content, sizeof(content)) != wanted || close(fd) ||
        memcmp(content, "AB", wanted)) return 6;
    if (check_created(old, append)) return 7;
    puts("SFS OWNER PROBE PASS");
    return 0;
}
