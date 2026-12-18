#include <fcntl.h>
#include <file_info.h>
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

static int pci_views(void) {
    int fd = open("/sys/devices/pci", O_RDONLY);
    if (fd < 0) return 1;
    char name[OP_DIR_NAME_CAP], path[310], text[60];
    unsigned n = 0;
    int intel = 0, nvme = 0, r;
    while ((r = dir_name_at(fd, n++, name)) > 0) {
        if (strlen(name) != 12 || name[4] != ':' || name[7] != ':' || name[10] != '.') {
            close(fd);
            return 2;
        }
        snprintf(path, sizeof path, "/sys/devices/pci/%s/vendor", name);
        if (read_text(path, text, sizeof text)) { close(fd); return 3; }
        if (!strcmp(text, "0x8086\n")) intel = 1;
        if (!strcmp(text, "0x1B36\n")) nvme = 1;
    }
    close(fd);
    return r < 0 || !intel || !nvme ? 4 : 0;
}

static int check(int want_nic) {
    char buf[256];
    if (atol("2147483648") != 2147483648L || atol("-2147483649") != -2147483649L)
        return 15;
    if (read_text("/proc/meminfo", buf, sizeof buf)) return 1;
    char *free_line = strstr(buf, "MemFree:"), *used = strstr(buf, "MemUsed:");
    if (strncmp(buf, "MemTotal:", 9) || !free_line || !used) return 2;
    long total_kb = atol(buf + 9), free_kb = atol(free_line + 8), used_kb = atol(used + 8);
    if (total_kb < 128 * 1024 || free_kb < 0 || used_kb <= 0 ||
        free_kb + used_kb != total_kb) return 3;
    if (read_text("/sys/kernel/ostype", buf, sizeof buf) || strcmp(buf, "OPERtur\n") ||
        read_text("/sys/kernel/osrelease", buf, sizeof buf) ||
        read_text("/sys/class/tty/ttyS0/name", buf, sizeof buf) || strcmp(buf, "ttyS0\n")) return 10;
    int empty = open("/sys/module", O_RDONLY);
    if (empty < 0 || dir_name_at(empty, 0, buf) != 0 || close(empty)) return 11;
    if (read_text("/sys/block/nvme0/size", buf, sizeof buf)) return 12;
    long blocks = atol(buf);
    if (read_text("/sys/class/block/nvme0/size_bytes", buf, sizeof buf)) return 13;
    if (blocks <= 0 || atol(buf) != blocks * 512L) return 14;
    int topology = pci_views();
    if (topology) return 20 + topology;
    if (read_text("/sys/class/net/lo/type",buf,sizeof buf) || strcmp(buf,"772\n") ||
        read_text("/sys/class/net/lo/ifindex",buf,sizeof buf) || strcmp(buf,"1\n") ||
        read_text("/sys/class/net/lo/operstate",buf,sizeof buf) || strcmp(buf,"up\n") ||
        read_text("/sys/class/net/lo/mtu",buf,sizeof buf) || strcmp(buf,"1500\n") ||
        read_text("/sys/class/net/lo/address",buf,sizeof buf) || strcmp(buf,"00:00:00:00:00:00\n") ||
        read_text("/sys/class/net/lo/flags",buf,sizeof buf) || strcmp(buf,"0x49\n")) return 16;
    if (!want_nic) {
        int fd = open("/sys/class/net/eth0/address", O_RDONLY);
        if (fd >= 0) { close(fd); return 4; }
        return 0;
    }
    const char *address = "/sys/class/net/eth0/address";
    if (read_text(address, buf, sizeof buf) || strcmp(buf, "52:54:00:12:34:56\n")) return 5;
    if (read_text("/sys/class/net/eth0/operstate", buf, sizeof buf) || strcmp(buf, "up\n")) return 6;
    if (read_text("/sys/class/net/eth0/type", buf, sizeof buf) || strcmp(buf, "1\n")) return 7;
    if (read_text("/sys/class/net/eth0/mtu", buf, sizeof buf) || strcmp(buf, "1500\n") ||
        read_text("/sys/class/net/eth0/ifindex", buf, sizeof buf) || strcmp(buf, "2\n") ||
        read_text("/sys/class/net/eth0/flags", buf, sizeof buf) || strcmp(buf, "0x1043\n")) return 9;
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
