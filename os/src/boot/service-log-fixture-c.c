/* A deterministic disposable log flood, and a reader for cold-boot checks. */
#include <errno.h>
#include <fcntl.h>
#include <file_info.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define LIMIT (256 * 1024)
#define CHUNK 4096
#define BLOCKS 140
static char block[CHUNK];
static const char complete[] = "SERVICE LOG FIXTURE END\n";
static const char done[] = "/log-fixture-done";

static int emit(void) {
    vfs_stat_t st;
    if (!file_lstat(done, &st)) return 0;
    if (errno != ENOENT) return 1;
    for (int b = 0; b < BLOCKS; ++b) {
        memset(block, 'A' + b % 26, sizeof block);
        if (write(b & 1 ? 1 : 2, block, sizeof block) != sizeof block) return 2;
    }
    if (write(1, complete, sizeof complete - 1) != sizeof complete - 1) return 3;
    int fd = open(done, O_WRONLY | O_CREAT | O_EXCL, 0600);
    return fd < 0 || close(fd) ? 4 : 0;
}

static int check(const char *file, int first, int count, int tail) {
    vfs_stat_t st;
    if (file_lstat(file, &st) || st.size != (unsigned)(count * CHUNK +
                        (tail ? sizeof complete - 1 : 0)) || st.size > LIMIT) return 1;
    int fd = open(file, O_RDONLY);
    if (fd < 0) return 2;
    for (int b = first; b < first + count; ++b) {
        if (read(fd, block, sizeof block) != sizeof block) { close(fd); return 3; }
        for (int i = 0; i < CHUNK; ++i)
            if (block[i] != 'A' + b % 26) { close(fd); return 4; }
    }
    int failed = tail && (read(fd, block, sizeof complete - 1) != sizeof complete - 1 ||
                 memcmp(block, complete, sizeof complete - 1));
    if (read(fd, block, 1) != 0) failed = 1;
    return close(fd) || failed ? 5 : 0;
}

int main(int argc, char **argv, char **env) {
    if (argc != 1) return 1;
    for (int i = 0; env && env[i]; ++i)
        if (!strcmp(env[i], "WRITE_LOG=1")) return emit();
    int a = check("/services.log.1", 64, 64, 0);
    int b = check("/services.log", 128, 12, 1);
    if (a || b) { printf("LOG FIXTURE FAIL archive=%d active=%d\n", a, b); return 1; }
    puts("LOG FIXTURE PASS: two rotations, bounded files and exact bytes");
    return 0;
}
