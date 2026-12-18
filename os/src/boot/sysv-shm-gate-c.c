#include <errno.h>
#include <stdio.h>
#include <sys/shm.h>
#include <unistd.h>

static int check(void) {
    const key_t key = 2026;
    if (shmget(key, 0, 0) >= 0 || errno != ENOENT) return 1;
    int id = shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600);
    struct shmid_ds info;
    if (id < 0 || shmctl(id, IPC_STAT, &info) || info.shm_segsz != 4096 ||
        info.shm_uid != geteuid() || info.shm_mode != 0600) return 2;
    if (shmget(key, 0, 0) != id ||
        shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600) >= 0 || errno != EEXIST)
        return 3;
    volatile char* p = shmat(id, NULL, 0);
    if (p == MAP_FAILED) return 4;
    p[0] = 'A';
    int child = fork(), status = -1;
    if (child < 0) return 5;
    if (!child) {
        int peer = shmget(key, 0, 0);
        volatile char* q = shmat(peer, NULL, 0);
        if (peer != id || q == MAP_FAILED || q[0] != 'A') _exit(12);
        q[0] = 'B';
        if (shmdt((const void*)q) || shmdt((const void*)p)) _exit(13);
        _exit(0);
    }
    if (waitpid(child, &status, 0) != child || status || p[0] != 'B') return 6;
    const volatile char* read_only = shmat(id, NULL, SHM_RDONLY);
    if (read_only == MAP_FAILED || read_only[0] != 'B') return 7;
    if (shmctl(id, IPC_RMID, NULL) || shmget(key, 0, 0) >= 0 || errno != ENOENT ||
        shmat(id, NULL, SHM_RDONLY) != MAP_FAILED) return 8;
    int replacement = shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600);
    volatile char* fresh = shmat(replacement, NULL, 0);
    if (replacement < 0 || replacement == id || fresh == MAP_FAILED || fresh[0] || p[0] != 'B')
        return 9;
    if (shmdt((const void*)p) || shmdt((const void*)read_only) ||
        shmdt((const void*)fresh) || shmctl(replacement, IPC_RMID, NULL))
        return 10;
    int anon = shmget(IPC_PRIVATE, 1, 0600);
    if (anon < 0 || shmctl(anon, IPC_RMID, NULL)) return 11;
    return 0;
}

int main(void) {
    int step = check();
    if (step) printf("SYSV-SHM FAIL %d\n", step);
    else puts("SYSV-SHM PASS");
    return step;
}
