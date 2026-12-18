/* VM regression fixture. Not embedded or included in the production ISO. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <syscall_defs.h>
#include "../lib/libuser/syscall.h"

#define MIB (1024U * 1024)
#define FILES 34
#define FILE_BYTES (8U * MIB)
static uint32_t data[4096], wanted[4096];

static int exists(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

static void pattern(uint32_t file, uint32_t off) {
    for (uint32_t i = 0; i < sizeof(wanted) / sizeof(*wanted); i++)
        wanted[i] = (off / 4 + i) * 0x9e3779b9U ^ (file + 1) * 0x85ebca6bU;
}

static int transfer(int reading) {
    for (unsigned file = 0; file < FILES; file++) {
        char path[24];
        snprintf(path, sizeof(path), "/capacity-%u", file);
        int fd = open(path, reading ? O_RDONLY : O_CREAT | O_TRUNC | O_WRONLY);
        if (fd < 0) return 1;
        for (unsigned off = 0; off < FILE_BYTES; off += sizeof(wanted)) {
            pattern(file, off);
            if (reading) {
                if (read(fd, data, sizeof(data)) != sizeof(data) ||
                    memcmp(data, wanted, sizeof(data)) != 0) {
                    printf("CAPACITY FAIL: mismatch in %s at %u\n", path, off);
                    return 1;
                }
            } else if (write(fd, wanted, sizeof(wanted)) != sizeof(wanted)) {
                printf("CAPACITY FAIL: write in %s at %u (errno=%d)\n", path, off, errno);
                return 1;
            }
        }
        if (reading && read(fd, data, 1) != 0) return 1;
        close(fd);
        printf("CAPACITY %s %u MiB\n", reading ? "read" : "wrote", (file + 1) * 8);
    }
    return 0;
}

/* Fast path: 264 MiB was provisioned offline to force all allocations
 * in this file past the old filesystem ceiling. Retain the full bulk test
 * to exercise writing all 272 MiB inside the guest. */
static int seeded(int reading) {
    int fd = open("/capacity-high", reading ? O_RDONLY : O_CREAT | O_TRUNC | O_WRONLY);
    if (fd < 0) return 1;
    for (unsigned off = 0; off < 2 * MIB; off += sizeof(wanted)) {
        pattern(255, off);
        if (reading) {
            if (read(fd, data, sizeof(data)) != sizeof(data) ||
                memcmp(data, wanted, sizeof(data))) return 1;
        } else if (write(fd, wanted, sizeof(wanted)) != sizeof(wanted)) {
            return 1;
        }
    }
    if (reading && read(fd, data, 1) != 0) return 1;
    close(fd);
    fd = open("/seed-32", O_RDONLY);
    if (fd < 0 || lseek(fd, 8 * MIB - 1, SEEK_SET) != 8 * MIB - 1 ||
        read(fd, data, 1) != 1 || *(unsigned char*)data != 33) return 1;
    close(fd);
    return 0;
}

static int full(void) {
    int fd = open("/space-filler", O_CREAT | O_TRUNC | O_WRONLY);
    if (fd < 0) return 1;
    if (!exists("/space-guard")) return 1;
    pattern(128, 0);
    unsigned written = 0;
    while (written < FILE_BYTES) {
        ssize_t n = write(fd, wanted, sizeof(wanted));
        if (n < 0) break;
        if (n == 0 || n > (ssize_t)sizeof(wanted)) return 1;
        written += (unsigned)n;
    }
    if (errno != ENOSPC || written < 4 * MIB || written >= 7 * MIB) {
        printf("CAPACITY FAIL: near-full write returned %u bytes, errno=%d\n", written, errno);
        return 1;
    }
    if (write(fd, wanted, 1) != -1 || errno != ENOSPC) return 1;
    if (lseek(fd, 7 * MIB, SEEK_SET) != 7 * MIB ||
        write(fd, wanted, 1) != -1 || errno != ENOSPC ||
        lseek(fd, 0, SEEK_END) != written) return 1;
    close(fd);
    puts("CAPACITY ENOSPC preserved file length");
    return 0;
}

int main(void) {
    if (exists("/cap-small")) {
        if (full()) { puts("CAPACITY FAIL: full filesystem"); return 1; }
    } else if (exists("/cap-seeded")) {
        int checking = exists("/cap-verify");
        if (seeded(checking) || __syscall0(SYS_SYNC) != 0) {
            puts("CAPACITY FAIL: high-block regression");
            return 1;
        }
        puts(checking ? "CAPACITY VERIFIED HIGH BLOCKS" : "CAPACITY WROTE HIGH BLOCKS");
    } else if (!exists("/cap-verify")) {
        if (transfer(0)) { puts("CAPACITY FAIL: bulk writes"); return 1; }
        puts("CAPACITY WROTE 272 MiB");
    } else {
        if (transfer(1)) { puts("CAPACITY FAIL: bulk reads"); return 1; }
        puts("CAPACITY VERIFIED 272 MiB");
    }
    if (__syscall0(SYS_SYNC) != 0) return 1;
    return 0;
}
