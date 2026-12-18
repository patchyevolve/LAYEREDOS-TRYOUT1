#ifndef OPERTUR_SYS_SHM_H
#define OPERTUR_SYS_SHM_H
#define IPC_PRIVATE 0
#define IPC_CREAT  01000
#define IPC_EXCL   02000
#define IPC_RMID 0
#define IPC_STAT 2
#define SHM_RDONLY 010000
#define OP_SYSV_SHM_LIMIT (1024U * 1024U)
#ifndef TYPES_H
#include <stddef.h>
#include <stdint.h>
#endif

/* Native ABI, intentionally without Linux-specific timestamps and attach count. */
struct shmid_ds {
    uint64_t shm_segsz;
    uint32_t shm_uid, shm_mode;
};

#ifdef TYPES_H
int kernel_shmget(int key, uint64_t size, int flags);
uint64_t kernel_shmat(int id, uint64_t requested, int flags);
int kernel_shmdt(uint64_t address);
int kernel_shmctl(int id, int command, struct shmid_ds* info);
#else
typedef int key_t;
int shmget(key_t key, size_t size, int flags);
void* shmat(int id, const void* address, int flags);
int shmdt(const void* address);
int shmctl(int id, int command, struct shmid_ds* info);
#endif
#endif
