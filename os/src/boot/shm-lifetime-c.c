#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

static int check(void) {
    const char *name = "/map-lifetime";
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 || ftruncate(fd, 4096)) return 1;
    volatile char *map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) return 2;
    map[0] = 'A';
    if (close(fd) || shm_unlink(name) || shm_open(name, O_RDONLY, 0) >= 0) return 3;
    int child = fork(), status = -1;
    if (child < 0) return 4;
    if (!child) {
        if (map[0] != 'A') _exit(7);
        map[0] = 'B';
        _exit(0);
    }
    if (waitpid(child, &status, 0) != child || status || map[0] != 'B') return 5;
    int fresh = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fresh < 0 || ftruncate(fresh, 4096)) return 6;
    char byte = 1;
    if (read(fresh, &byte, 1) != 1 || byte != 0 || map[0] != 'B') return 7;
    if (close(fresh) || shm_unlink(name) || munmap((void*)map, 4096)) return 8;
    return 0;
}
int main(void) {
    int step = check();
    if (step) printf("SHM-LIFETIME FAIL %d\n", step);
    else puts("SHM-LIFETIME PASS");
    return step;
}
