#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>

static char text[768];

static int fetch(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    int n = read(fd, text, sizeof text - 1);
    close(fd);
    if (n < 0) return -1;
    text[n] = 0;
    return n;
}

static int check(void) {
    char pid[40], want[64], path[64];
    snprintf(pid, sizeof pid, "/proc/%d", (int)getpid());
    snprintf(want, sizeof want, "Pid:\t%d\n", (int)getpid());
    if (fetch("/proc/self/status") <= 0 || !strstr(text, want) ||
        fetch("/proc/version") <= 0 || !strstr(text, "Source revision: ") ||
        fetch("/proc/modules") != 0) return 1;
    if (fetch("/proc/meminfo") <= 0 || !strstr(text, "MemTotal:") ||
        !strstr(text, "MemFree:") || !strstr(text, "MemUsed:") ||
        !strstr(text, "SwapTotal:") || !strstr(text, "SwapFree:")) return 2;
    if (open("/proc/meminfo", O_WRONLY) >= 0 ||
        open("/sys/kernel/version", O_WRONLY) >= 0) return 3;
    if (chdir("/version.txt") == 0 || chdir("tmp") ||
        !getcwd(path, sizeof path) || strcmp(path, "/tmp") ||
        chdir("..") || !getcwd(path, sizeof path) || strcmp(path, "/") ||
        chdir("/tmp/./")) return 4;
    int n = readlink("/proc/self/cwd", path, sizeof path - 1);
    if (n != 4 || memcmp(path, "/tmp", 4)) return 5;
    n = readlink("/proc/self/root", path, sizeof path - 1);
    if (n != 1 || path[0] != '/') return 6;

    int p[2];
    if (pipe(p)) return 7;
    int child = fork(), status = -1;
    if (!child) {
        close(p[0]);
        if (!getcwd(path, sizeof path) || strcmp(path, "/tmp")) _exit(11);
        if (write(p[1], "M", 1) != 1) _exit(12);
        close(p[1]);
        for (int i = 0; i < 90; ++i) {
            volatile char* map = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (map == MAP_FAILED) _exit(13);
            *map = 1;
            if (munmap((void*)map, 4096)) _exit(14);
        }
        /* Normal reference images grant no CAP_SYS_SETUID. Verify denial
         * here; the kernel suite tests a genuinely non-root reader. */
        if (setuid(51)) _exit(errno == EPERM && geteuid() == 0 ? 0 : 15);
        if (geteuid() != 51) _exit(15);
        int fd = open("/proc/1/maps", O_RDONLY);
        if (fd >= 0 && read(fd, text, sizeof text) >= 0) _exit(16);
        if (errno != EPERM && errno != EACCES) _exit(17);
        if (fd >= 0) close(fd);
        _exit(0);
    }
    if (child < 0 || close(p[1]) || read(p[0], path, 1) != 1 || path[0] != 'M') return 8;
    close(p[0]);
    snprintf(path, sizeof path, "/proc/%d/maps", child);
    for (int i = 0; i < 120; ++i) fetch(path);
    if (waitpid(child, &status, 0) != child || status) {
        printf("PROC-VIEW child status %d\n", status);
        return 9;
    }
    if (mkdir("/proc-fixture") || mkdir("/proc-fixture/dir") ||
        symlink("dir", "/proc-fixture/link") || symlink("link", "/proc-fixture/chain")) return 18;
    int fd = open("/proc-fixture/dir/value", O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0 || write(fd, "Q", 1) != 1 || close(fd)) return 19;
    if (fetch("/proc-fixture/chain/value") != 1 || text[0] != 'Q') return 20;
    if (readlink("/proc-fixture/chain", path, 1) != 1 || path[0] != 'l') return 21;
    if (unlink("/proc-fixture/chain") || unlink("/proc-fixture/link") ||
        unlink("/proc-fixture/dir/value") || rmdir("/proc-fixture/dir") ||
        rmdir("/proc-fixture")) return 22;
    return 0;
}

static int state_is(const char* path,const char* expected) {
    const struct timespec pause={0,15000000};
    for (unsigned i=0;i<100;i++) {
        if (fetch(path)>0 && strstr(text,expected)) return 1;
        if (nanosleep(&pause,NULL) && errno!=EINTR) break;
    }
    return 0;
}

static int test_states(void) {
    if (!state_is("/proc/self/status","State:\tR (running)")) return 31;
    int barrier[2],status=-1;
    if (pipe(barrier)) return 32;
    int child=fork();
    if (child<0) return 33;
    if (!child) {
        char go;
        if (close(barrier[1]) || read(barrier[0],&go,1)!=1 || go!='Y') _exit(36);
        _exit(19);
    }
    char path[48];
    snprintf(path,sizeof path,"/proc/%d/status",child);
    if (close(barrier[0]) || !state_is(path,"State:\tS (sleeping)") ||
        write(barrier[1],"Y",1)!=1 || close(barrier[1])) return 34;
    if (!state_is(path,"State:\tZ (zombie)") ||
        waitpid(child,&status,0)!=child || status!=19 || fetch(path)>=0) return 35;
    return 0;
}

int main(void) {
    int step = check();
    if (!step) step=test_states();
    if (step) printf("PROC-VIEW FAIL %d\n", step);
    else puts("PROC-VIEW PASS");
    return step;
}
