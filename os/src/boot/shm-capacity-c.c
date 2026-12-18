#include <sys/shm.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

enum { PAGE=4096 };
static int shared_anon(void) {
    volatile unsigned char* view=mmap(NULL,3*PAGE,PROT_READ|PROT_WRITE,
                                      MAP_SHARED|MAP_ANONYMOUS,-1,0);
    if (view==MAP_FAILED) return 1;
    view[12]='P'; /* one page present before fork, another faults in later */
    int child=fork(),code=-1;
    if (child<0) return 2;
    if (!child) {
        if (view[12]!='P') _exit(3);
        view[12]='Q'; view[PAGE+31]='Z';
        _exit(0);
    }
    if (waitpid(child,&code,0)!=child || code || view[12]!='Q' || view[PAGE+31]!='Z' ||
        munmap((void*)view,3*PAGE)) return 4;
    return 0;
}

static int capacity(void) {
    struct shmid_ds meta;
    unsigned length=OP_SYSV_SHM_LIMIT;
    if (length!=64U*1024U*1024U ||
        shmget(IPC_PRIVATE,(size_t)length+1,0600)>=0 || errno!=EINVAL) return 11;
    int id=shmget(IPC_PRIVATE,length,0600);
    if (id<0 || shmctl(id,IPC_STAT,&meta) || meta.shm_segsz!=length) return 12;
    volatile unsigned char* large=shmat(id,NULL,0);
    volatile unsigned char* fixed=shmat(id,(void*)0x6c000000UL,0);
    if (large==MAP_FAILED || fixed!=(void*)0x6c000000UL ||
        shmat(id,(const void*)fixed,0)!=MAP_FAILED || large[length-1]) return 13;
    large[length-1]='A';
    if (fixed[length-1]!='A') return 14;
    int child=fork(),code=-1;
    if (child<0) return 15;
    if (!child) {
        if (fixed[length-1]!='A') _exit(16);
        fixed[length-3]='B';
        if (shmdt((const void*)fixed)) _exit(17);
        _exit(0);
    }
    if (waitpid(child,&code,0)!=child || code || large[length-3]!='B' ||
        shmctl(id,IPC_RMID,NULL) || shmat(id,NULL,0)!=MAP_FAILED ||
        fixed[length-1]!='A' || shmdt((const void*)fixed) || shmdt((const void*)large)) return 18;
    return 0;
}

int main(void) {
    int rc=shared_anon();
    if (!rc) rc=capacity();
    if (rc) printf("SHM CAPACITY FAIL %d errno=%d\n",rc,errno);
    else puts("SHM CAPACITY PASS: 64 MiB, fixed attach, anonymous fork and deferred removal");
    return rc;
}
