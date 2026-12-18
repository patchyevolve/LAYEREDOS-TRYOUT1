#include <sys/shm.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

enum { PAGE=4096 };

static int per_page(void) {
    unsigned char* data=mmap(NULL,3*PAGE,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if (data==MAP_FAILED) return 1;
    data[PAGE-1]='A';
    data[PAGE]='B';
    data[2*PAGE]='C';
    /* Change only the middle page. Neighbor permissions and contents must
     * survive both VMA split and protection changes on the live PTE. */
    if (mprotect(data+PAGE,PAGE,PROT_NONE)) return 2;
    int mem=open("/proc/self/mem",O_RDONLY);
    unsigned char got[3];
    long offset=(long)(data+PAGE-1);
    if (mem<0 || lseek(mem,offset,SEEK_SET)!=offset ||
        read(mem,got,3)!=1 || got[0]!='A' || data[2*PAGE]!='C') return 3;
    if (mprotect(data+PAGE,PAGE,PROT_READ)) return 4;
    if (lseek(mem,offset,SEEK_SET)!=offset || read(mem,got,3)!=3 ||
        got[0]!='A' || got[1]!='B' || got[2]!=0) return 5;
    if (close(mem) || munmap(data,3*PAGE)) return 6;
    return 0;
}

static int stream_rejected(void) {
    int p[2],s[2];
    if (pipe(p) || socketpair(AF_UNIX,SOCK_STREAM,0,s)) return 7;
    if (mmap(NULL,PAGE,PROT_READ,MAP_PRIVATE,p[0],0)!=MAP_FAILED ||
        mmap(NULL,PAGE,PROT_READ,MAP_PRIVATE,s[0],0)!=MAP_FAILED) return 8;
    return close(p[0]) || close(p[1]) || close(s[0]) || close(s[1]) ? 9 : 0;
}

static int shared_lifetime(void) {
    int sh=shmget(IPC_PRIVATE,2*PAGE,0600);
    if (sh<0) return 11;
    unsigned char* data=shmat(sh,NULL,0);
    if (data==MAP_FAILED) return 12;
    data[PAGE]='S';
    int child=fork(),status=-1;
    if (child<0) return 13;
    if (!child) {
        if (mprotect(data+PAGE,PAGE,PROT_READ) || data[PAGE]!='S' ||
            munmap(data,2*PAGE)) _exit(20);
        _exit(0);
    }
    if (waitpid(child,&status,0)!=child || status || data[PAGE]!='S') return 14;
    data[PAGE]='T';
    unsigned char* ro=shmat(sh,NULL,SHM_RDONLY);
    if (ro==MAP_FAILED || ro[PAGE]!='T' || mprotect(ro,2*PAGE,PROT_READ|PROT_WRITE)>=0 ||
        shmdt(ro)) return 16;
    if (shmdt(data) || shmctl(sh,IPC_RMID,NULL)) return 15;
    return 0;
}

int main(void) {
    int r=per_page();
    if (!r) r=stream_rejected();
    if (!r) r=shared_lifetime();
    if (r) printf("PROTECTION FAIL %d\n",r);
    else puts("PROTECTION PASS: page-local permission changes and shared backing survives detach");
    return r;
}
