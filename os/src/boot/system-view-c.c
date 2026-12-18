#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int read_text(const char *path, char *out, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int n = read(fd, out, cap - 1);
    close(fd);
    if (n <= 0) return -1;
    out[n] = 0;
    return 0;
}

static int check(int want_nic) {
    char buf[256];
    if (read_text("/proc/meminfo", buf, sizeof buf)) return 1;
    char *free_line = strstr(buf, "MemFree:"), *used = strstr(buf, "MemUsed:");
    if (strncmp(buf, "MemTotal:", 9) || !free_line || !used) return 2;
    long total_kb = atol(buf + 9), free_kb = atol(free_line + 8), used_kb = atol(used + 8);
    if (total_kb < 128 * 1024 || free_kb < 0 || used_kb <= 0 ||
        free_kb + used_kb != total_kb) return 3;
    if (!want_nic) {
        int fd = open("/sys/class/net/eth0/address", O_RDONLY);
        if (fd >= 0) { close(fd); return 4; }
        return 0;
    }
    const char *address = "/sys/class/net/eth0/address";
    if (read_text(address, buf, sizeof buf) || strcmp(buf, "52:54:00:12:34:56\n")) return 5;
    if (read_text("/sys/class/net/eth0/operstate", buf, sizeof buf) || strcmp(buf, "up\n")) return 6;
    if (read_text("/sys/class/net/eth0/type", buf, sizeof buf) || strcmp(buf, "1\n")) return 7;
    int fd = open(address, O_WRONLY);
    if (fd >= 0) {
        int n = write(fd, "0", 1);
        close(fd);
        if (n >= 0) return 8;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    int r = check(!strcmp(argv[1], "nic"));
    if (r) printf("SYSTEM-VIEW FAIL %d\n", r);
    else puts("SYSTEM-VIEW PASS");
    return r;
}
