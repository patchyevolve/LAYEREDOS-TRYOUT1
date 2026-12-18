#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define FILES 3
#define FILE_SIZE (128U * 1024U)
#define CHUNK 4096U

static unsigned char data[CHUNK];
static unsigned char pattern(unsigned offset, unsigned salt) {
    /* Mix sector index and byte position so misplaced sectors are detectable. */
    unsigned x = (offset + (salt + 1) * 0x9e3779b9U) * 0x85ebca6bU;
    x ^= x >> 13;
    x *= 0xc2b2ae35U;
    return (unsigned char)(x ^ (x >> 16));
}

static int file(unsigned id, int write_mode) {
    char path[] = "/nvme-integrity-0";
    path[sizeof path - 2] = (char)('0' + id);
    int fd = write_mode ? open(path, O_CREAT | O_EXCL | O_WRONLY, 0600) : open(path, O_RDONLY);
    if (fd < 0) return 1;
    for (unsigned off = 0; off < FILE_SIZE; off += CHUNK) {
        if (write_mode) {
            for (unsigned i = 0; i < CHUNK; ++i) data[i] = pattern(off + i, id);
            if (write(fd, data, CHUNK) != CHUNK) return 2;
        } else {
            if (read(fd, data, CHUNK) != CHUNK) return 3;
            for (unsigned i = 0; i < CHUNK; ++i) {
                if (data[i] != pattern(off + i, id)) {
                    printf("NVME-INTEGRITY mismatch file %u offset %u\n", id, off + i);
                    return 4;
                }
            }
        }
    }
    if (!write_mode && read(fd, data, 1) != 0) return 5;
    return close(fd) != 0 ? 6 : 0;
}

static int run_set(int writing) {
    int children[FILES];
    for (unsigned i = 0; i < FILES; ++i) {
        int pid = fork();
        if (pid < 0) return 7;
        if (!pid) _exit(file(i, writing));
        children[i] = pid;
    }
    int failed = 0;
    for (unsigned i = 0; i < FILES; ++i) {
        int status = -1;
        if (waitpid(children[i], &status, 0) != children[i] || status) {
            printf("NVME-INTEGRITY child %u write %d status %d\n", i, writing, status);
            failed = 8;
        }
    }
    return failed;
}

int main(int argc, char** argv) {
    int verify = argc == 2 && !strcmp(argv[1], "check");
    if ((!verify && argc != 1) || (!verify && run_set(1))) return 1;
    if (!verify) sync();
    if (run_set(0)) return 2;
    puts(verify ? "NVME-INTEGRITY COLD PASS" : "NVME-INTEGRITY WRITE PASS");
    return 0;
}
