#include <sys/shm.h>
#include <sys/mman.h>
#include <errno.h>
#include <stdio.h>
#include <unistd.h>

static int verify(void) {
    int id=shmget(IPC_PRIVATE,4096,0600);
    if (id<0) return 1;
    unsigned char* page=shmat(id,NULL,0);
    if (page==MAP_FAILED) return 2;
    page[10]='G';
    if (shmdt(page)) return 3;
    struct shmid_ds stat;
    if (shmctl(id,IPC_STAT,&stat) || stat.shm_segsz!=4096 || stat.shm_mode!=0600) return 4;
    stat.shm_mode=0640;
    if (shmctl(id,IPC_SET,&stat) || shmctl(id,IPC_STAT,&stat) || stat.shm_mode!=0640) return 5;
    struct shm_permissions desired={.uid=1000,.gid=42,.mode=0640},seen;
    if (shmctl(id,IPC_SET_PERMS,&desired) || shmctl(id,IPC_GET_PERMS,&seen) ||
        seen.uid!=1000 || seen.gid!=42 || seen.mode!=0640 || seen.reserved) return 6;
    struct shm_limits limits;
    if (shmctl(0,IPC_INFO,&limits) || limits.max_segment_bytes!=OP_SYSV_SHM_LIMIT ||
        limits.max_objects!=32 || limits.used_objects<1 || limits.used_objects>32) return 7;
    /* The production console deliberately has no credential-changing
     * capability. The matching kernel test checks non-root group/owner DAC. */
    if (setgid(42)>=0 || errno!=EPERM || geteuid()!=0 ||
        shmctl(id,IPC_SET,(void*)1)>=0 || errno!=EFAULT) return 8;
    int split=shmget(IPC_PRIVATE,3*4096,0600);
    unsigned char* all=shmat(split,NULL,0);
    if (split<0 || all==MAP_FAILED) return 9;
    all[0]=11; all[4096]=22; all[8192]=33;
    if (mprotect(all+4096,4096,PROT_READ) || shmdt(all+4096)>=0 ||
        shmdt(all) || shmdt(all)>=0) return 10;
    all=shmat(split,all,0);
    if (all==MAP_FAILED || all[0]!=11 || all[4096]!=22 || all[8192]!=33 ||
        shmdt(all) || shmctl(split,IPC_RMID,NULL)) return 11;
    if (shmctl(id,IPC_RMID,NULL) || shmctl(id,IPC_STAT,&stat)>=0 || errno!=ENOENT) return 9;
    return 0;
}

int main(void) {
    int rc=verify();
    if (rc) printf("SHM CONTROL FAIL %d errno=%d\n",rc,errno);
    else puts("SHM CONTROL PASS: stable ABI, limits, owner metadata, capability denial, split detach");
    return rc;
}
