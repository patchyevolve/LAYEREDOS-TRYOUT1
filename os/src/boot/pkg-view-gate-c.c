#include <fcntl.h>
#include <file_info.h>
#include <pkg_system_store.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "../lib/libuser/syscall.h"

static char record[PKG_SEL_BLOCK];

static int put(const char* path, const char* data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) return -1;
    int bad = write(fd, data, len) != (int)len || fsync(fd);
    return close(fd) || bad;
}

static int contents(int fd, const char* text) {
    char tmp[32];
    int n = read(fd, tmp, sizeof tmp);
    return n != (int)strlen(text) || memcmp(tmp, text, (size_t)n);
}

static int read_is(const char* path, const char* text) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int result = contents(fd, text);
    return close(fd) || result;
}

static int stage(unsigned n, const char* one, const char* two) {
    char gen[sizeof PKG_SYS_ROOT + 10], path[96];
    pkg_sys_generation(n, gen);
    if (mkdir(gen)) return -1;
    snprintf(path, sizeof path, "%s/tree", gen); if (mkdir(path)) return -1;
    snprintf(path, sizeof path, "%s/tree/bin", gen); if (mkdir(path)) return -1;
    snprintf(path, sizeof path, "%s/tree/share", gen); if (mkdir(path)) return -1;
    snprintf(path, sizeof path, "%s/tree/bin/item", gen);
    if (put(path, one, strlen(one))) return -1;
    snprintf(path, sizeof path, "%s/tree/share/note", gen);
    if (put(path, two, strlen(two))) return -1;
    snprintf(path, sizeof path, "%s/ready", gen);
    return put(path, PKG_SYS_COMPLETE, sizeof(PKG_SYS_COMPLETE) - 1);
}

static int select_generation(unsigned seq, unsigned gen, unsigned prev, unsigned partial) {
    int fd = open(pkg_sys_slot(seq), O_WRONLY | O_CREAT, 0600);
    if (fd < 0) return -1;
    long start = 0;
    unsigned len = partial ? PKG_SEL_BLOCK / 2 : PKG_SEL_BLOCK;
    pkg_sys_encode(record, (struct pkg_selection){seq,gen,prev});
    int bad = lseek(fd,start,SEEK_SET) != start || write(fd,record,len) != (int)len || fsync(fd);
    return close(fd) || bad;
}

static int wrong(const char* a, const char* b) {
    return read_is("/usr/bin/item", a) || read_is("/usr/share/note", b);
}

static int writer_test(void) {
    if (__syscall2(SYS_PKG_WRITER, PKG_WRITER_ACQUIRE, 0x100000000ULL)) return -1;
    int child = fork(), status;
    if (child < 0) return -1;
    if (!child) {
        int rejected = __syscall1(SYS_PKG_WRITER, PKG_WRITER_RELEASE) < 0 &&
                       __syscall1(SYS_PKG_WRITER, PKG_WRITER_ACQUIRE) < 0;
        _exit(rejected ? 0 : 11);
    }
    if (waitpid(child, &status, 0) != child || status ||
        __syscall1(SYS_PKG_WRITER, PKG_WRITER_RELEASE)) return -1;
    child = fork();
    if (child < 0) return -1;
    if (!child) _exit(__syscall1(SYS_PKG_WRITER, PKG_WRITER_ACQUIRE) ? 12 : 0);
    if (waitpid(child, &status, 0) != child || status ||
        __syscall1(SYS_PKG_WRITER, PKG_WRITER_ACQUIRE)) return -1;
    return (int)__syscall1(SYS_PKG_WRITER, PKG_WRITER_RELEASE);
}

static int check(int step) {
    switch (step) {
    case 1: {
        if (writer_test()) return 11;
        if (mkdir("/var") || mkdir("/var/pkg") || mkdir(PKG_SYS_ROOT) ||
            stage(0,"zero","zero-data") || symlink(PKG_SYS_ACTIVE, "/usr") ||
            wrong("zero","zero-data")) return 1;
        if (stage(1,"first","first-data") || wrong("zero","zero-data")) return 2;
        int old = open("/usr/bin/item", O_RDONLY);
        if (old < 0 || select_generation(1,1,0,0) || wrong("first","first-data") ||
            contents(old,"zero") || close(old)) return 3;
        if (stage(2,"second","second-data") || wrong("first","first-data") ||
            select_generation(2,2,1,1) || wrong("first","first-data")) return 4;
        puts("VIEW PASS phase 1: first view durable; second record partial");
        break;
    }
    case 2: {
        if (wrong("first","first-data")) return 5;
        int held = open("/usr/share/note", O_RDONLY);
        if (held < 0 || select_generation(2,2,1,0) || wrong("second","second-data") ||
            contents(held,"first-data") || close(held)) return 6;
        /* Overwrite the first half of an already complete old bank. The
         * old footer must not authenticate the new header. */
        if (select_generation(3,1,2,1) || wrong("second","second-data")) return 12;
        puts("VIEW PASS phase 2: crash recovery, full publication, stable open FD and torn overwrite");
        break;
    }
    case 3:
        if (wrong("second","second-data") || __syscall2(SYS_PKG_WRITER,PKG_WRITER_BOOT_SEQ,0)!=2)
            return 7;
        if (select_generation(3,1,2,0) || wrong("first","first-data")) return 8;
        puts("VIEW PASS phase 3: second view survived abrupt stop and rollback is atomic");
        break;
    default: return 9;
    }
    return 0;
}

int main(int argc, char** argv) {
    int r = argc == 2 ? check(argv[1][0] - '0') : 10;
    if (r) printf("VIEW FAIL %d\n", r);
    return r;
}
