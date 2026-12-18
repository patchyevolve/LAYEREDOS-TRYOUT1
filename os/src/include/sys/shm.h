#ifndef OPERTUR_SYS_SHM_H
#define OPERTUR_SYS_SHM_H
#define IPC_PRIVATE 0
#define IPC_CREAT  01000
#define IPC_EXCL   02000
#define IPC_RMID 0
#define IPC_SET  1
#define IPC_STAT 2
#define IPC_INFO 3
#define IPC_GET_PERMS 0x50
#define IPC_SET_PERMS 0x51
#define SHM_RDONLY 010000
#define OP_SYSV_SHM_LIMIT (64U * 1024U * 1024U)
#ifndef TYPES_H
#include <stddef.h>
#include <stdint.h>
#endif

/* Native ABI, intentionally without Linux-specific timestamps and attach count. */
struct shmid_ds {
    uint64_t shm_segsz;
    uint32_t shm_uid, shm_mode;
};
/* Extended commands do not change the original 16-byte IPC_STAT ABI. */
struct shm_limits {
    uint64_t max_segment_bytes;
    uint32_t max_objects,used_objects;
};
struct shm_permissions {
    uint32_t uid,gid,mode,reserved;
};

#ifdef TYPES_H
int kernel_shmget(int key, uint64_t size, int flags);
uint64_t kernel_shmat(int id, uint64_t requested, int flags);
int kernel_shmdt(uint64_t address);
int kernel_shmctl(int id,int command,void* info);
#else
typedef int key_t;
int shmget(key_t key, size_t size, int flags);
void* shmat(int id, const void* address, int flags);
int shmdt(const void* address);
int shmctl(int id,int command,void* info);
#endif
#endif
