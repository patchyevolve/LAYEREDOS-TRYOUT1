/* Installed VM test; never embedded in a release ISO. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <syscall_defs.h>
#include "../lib/libuser/syscall.h"

#define MIB 1048576U
#define LIMIT (64U * MIB)
#define TRUNCATE_TO ((12U + 128U + 128U * 128U) * 512U + 520U)
static uint32_t want[4096], got[4096];

static void pattern(uint32_t off) {
    for (unsigned i = 0; i < sizeof(want) / sizeof(*want); i++)
        want[i] = (off / 4 + i) * 0x9e3779b9U ^ 0xc4311a22U;
}

static int verify(int fd, unsigned total) {
    if (lseek(fd, 0, SEEK_SET) != 0) return 1;
    for (unsigned off = 0; off < total; off += sizeof want) {
        unsigned n = total - off < sizeof want ? total - off : sizeof want;
        pattern(off);
        if (read(fd, got, n) != (ssize_t)n || memcmp(got, want, n)) {
            printf("SFS-LARGE FAIL read %u\n", off);
            return 1;
        }
    }
    return read(fd, got, 1) != 0;
}

static int full(int fd) {
    /* Fill the small VM and prove failed writes do not grow EOF. */
    unsigned off = 0;
    const char guard[] = "do not overwrite";
    int g = open("/sfs-guard", O_CREAT | O_RDWR);
    if (g < 0 || write(g, guard, sizeof guard) != sizeof guard) return 1;
    while (off < LIMIT) {
        pattern(off);
        ssize_t written = write(fd, want, sizeof want);
        if (written < 0) break;
        if (!written) return 1;
        off += written;
    }
    if (off < MIB || off >= LIMIT || errno != ENOSPC) return 1;
    if (write(fd, want, 1) != -1 || errno != ENOSPC) return 1;
    if (lseek(fd, 63 * MIB, SEEK_SET) != 63 * MIB ||
        write(fd, want, 1) != -1 || errno != ENOSPC ||
        lseek(fd, 0, SEEK_END) != off) return 1;
    if (lseek(g, 0, SEEK_SET) != 0 ||
        read(g, got, sizeof guard) != sizeof guard || memcmp(got, guard, sizeof guard)) return 1;
    close(g);
    close(fd);
    puts("SFS-LARGE ENOSPC PASS");
    return 0;
}

int main(void) {
    int test_full = open("/sfs-full", O_RDONLY);
    if (test_full >= 0) close(test_full);
    int fd = open("/sfs-large", O_RDWR);
    if (fd >= 0) {
        if (verify(fd, LIMIT) || ftruncate(fd, TRUNCATE_TO) ||
            verify(fd, TRUNCATE_TO)) { puts("SFS-LARGE FAIL verify or truncate"); return 1; }
        close(fd);
        if (__syscall1(SYS_UNLINK, (uint64_t)"/sfs-large") || __syscall0(SYS_SYNC) != 0) return 1;
        puts("SFS-LARGE COLD REOPEN TRUNCATE UNLINK PASS");
        return 0;
    }

    fd = open("/sfs-large", O_CREAT | O_EXCL | O_RDWR);
    if (fd < 0) { printf("SFS-LARGE FAIL open %d\n", errno); return 1; }
    if (test_full >= 0) return full(fd);
    for (unsigned off = 0; off < LIMIT; off += sizeof want) {
        pattern(off);
        if (write(fd, want, sizeof want) != sizeof want) {
            printf("SFS-LARGE FAIL write %u (%d)\n", off, errno);
            return 1;
        }
        if ((off + sizeof want) % (4 * MIB) == 0)
            printf("SFS-LARGE wrote %u MiB\n", (unsigned)((off + sizeof want) / MIB));
    }
    if (verify(fd, LIMIT)) return 1;
    close(fd);
    if (__syscall0(SYS_SYNC) != 0) return 1;
    puts("SFS-LARGE WRITE PASS");
    return 0;
}
