#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#define PREFIX 65536U
#define TOTAL (4U * 1024U * 1024U)
static const char guard[] = "previously synced SFS data\n";
static unsigned char buf[4096];

static unsigned char byte_at(unsigned off) {
    return (unsigned char)((off ^ (off >> 12)) * 73U);
}

static int start(void) {
    int fd = open("/cut-guard", O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0 || write(fd, guard, sizeof guard) != sizeof guard || close(fd))
        return 1;
    sync();
    fd = open("/cut-stream", O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return 2;
    for (unsigned off = 0; off < TOTAL; off += sizeof buf) {
        for (unsigned i = 0; i < sizeof buf; ++i) buf[i] = byte_at(off + i);
        if (write(fd, buf, sizeof buf) != sizeof buf) return 3;
        if (off + sizeof buf == PREFIX) {
            sync();
            puts("CUT-GATE PREFIX SYNCED");
        }
    }
    close(fd);
    puts("CUT-GATE UNINTERRUPTED");
    return 4;
}

static int readback(void) {
    int fd = open("/cut-guard", O_RDONLY);
    if (fd < 0 || read(fd, buf, sizeof buf) != sizeof guard ||
        memcmp(buf, guard, sizeof guard)) return 5;
    close(fd);
    fd = open("/cut-stream", O_RDONLY);
    if (fd < 0) return 6;
    unsigned off = 0;
    for (;;) {
        int n = read(fd, buf, sizeof buf);
        if (!n) break;
        if (n < 0 || (unsigned)n > TOTAL - off) return 7;
        for (int i = 0; i < n; ++i)
            if (buf[i] != byte_at(off + (unsigned)i)) {
                printf("CUT-GATE stream mismatch at %u; prefix verified=%u\n",
                       off + (unsigned)i, off >= PREFIX);
                return 8;
            }
        off += (unsigned)n;
    }
    close(fd);
    if (off < PREFIX || off >= TOTAL) return 9;
    printf("CUT-GATE PASS guard, sync prefix, surviving tail (%u bytes)\n", off);
    return 0;
}

int main(int argc, char** argv) {
    int r = argc == 2 && !strcmp(argv[1], "check") ? readback() : start();
    if (r) printf("CUT-GATE FAIL %d\n", r);
    return r;
}
