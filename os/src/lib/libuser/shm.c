#include <sys/shm.h>
#include <errno.h>
#include "syscall.h"
static long result(long ret) {
    if (ret >= 0) return ret;
    errno = (int)-ret;
    return -1;
}
int shmget(key_t key, size_t size, int flags) {
    return (int)result(__syscall3(SYS_SHMGET, key, size, flags));
}
void* shmat(int id, const void* address, int flags) {
    return (void*)result(__syscall3(SYS_SHMAT, id, (long)address, flags));
}
int shmdt(const void* address) { return (int)result(__syscall1(SYS_SHMDT, (long)address)); }
int shmctl(int id, int command, struct shmid_ds* info) {
    return (int)result(__syscall3(SYS_SHMCTL, id, command, (long)info));
}
