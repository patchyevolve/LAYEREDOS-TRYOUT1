#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

static int check(void) {
    const char* name = "/stage8-map";
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    int start[2];
    if (fd < 0 || ftruncate(fd, 4096) || pipe(start)) return 1;
    int child = fork(), status = -1;
    if (child < 0) return 2;
    if (!child) {
        char go = 0;
        int peer = shm_open(name, O_RDWR, 0);
        if (peer < 0 || read(start[0], &go, 1) != 1 || go != 'G') _exit(3);
        volatile char* p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, peer, 0);
        if (p == MAP_FAILED || p[0] != 'A') _exit(4);
        p[0] = 'B';
        if (munmap((void*)p, 4096) || close(peer)) _exit(5);
        close(start[0]); close(start[1]);
        _exit(0);
    }
    volatile char* p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) return 3;
    p[0] = 'A';
    if (write(start[1], "G", 1) != 1 || waitpid(child, &status, 0) != child || status) {
        printf("SHM-MAP child status %d\n", status);
        return 4;
    }
    close(start[0]); close(start[1]);
    if (p[0] != 'B' || munmap((void*)p, 4096) || close(fd) || shm_unlink(name))
        return 5;
    if (shm_open(name, O_RDWR, 0) >= 0) return 6;
    return 0;
}

int main(void) {
    int step = check();
    if (step) printf("SHM-MAP FAIL %d\n", step);
    else puts("SHM-MAP PASS");
    return step;
}
