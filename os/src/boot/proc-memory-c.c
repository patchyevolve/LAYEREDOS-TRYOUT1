#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { PAGE=4096 };
typedef struct { long size,rss,swap; } memory_t;

static int text(const char* path,char* buffer,unsigned capacity) {
    int fd=open(path,O_RDONLY);
    if (fd<0) return -1;
    int n=read(fd,buffer,capacity-1);
    close(fd);
    if (n<=0) return -1;
    buffer[n]=0;
    return n;
}

static int stats(memory_t* s) {
    char b[720];
    if (text("/proc/self/status",b,sizeof b)<0) return -1;
    char* mem=strstr(b,"VmSize:");
    char* rss=strstr(b,"VmRSS:");
    char* swap=strstr(b,"VmSwap:");
    if (!mem || !rss || !swap) return -1;
    *s=(memory_t){atol(mem+7),atol(rss+6),atol(swap+7)};
    return s->size<s->rss || s->rss<=0 || s->swap<0 ? -1 : 0;
}

static int same(memory_t a,memory_t b) { return a.size==b.size && a.rss==b.rss && a.swap==b.swap; }

static int verify(void) {
    static char maps[8192];
    memory_t baseline={0},file_before={0},file_after={0},anon_ready={0},unmapped={0};
    if (stats(&baseline) || baseline.size<20) return 1;
    if (text("/proc/self/maps",maps,sizeof maps)<0 || !strstr(maps,"/proc-memory.elf") ||
        !strstr(maps,"[stack]") || !strstr(maps,"[signal]")) return 2;

    int fd=open("/maps-source",O_RDONLY);
    if (fd<0) return 3;
    volatile unsigned char* file=mmap(NULL,3*PAGE,PROT_READ,MAP_PRIVATE,fd,0);
    if (file==MAP_FAILED || close(fd) || stats(&file_before) ||
        file_before.size!=baseline.size+12 || file_before.rss!=baseline.rss) {
        printf("baseline size=%ld rss=%ld; lazy size=%ld rss=%ld\n",
               baseline.size,baseline.rss,file_before.size,file_before.rss);
        return 4;
    }
    if (file[PAGE+13]!='B' || stats(&file_after) || file_after.size!=file_before.size ||
        file_after.rss!=file_before.rss+4) return 5;
    if (text("/proc/self/maps",maps,sizeof maps)<0 || !strstr(maps,"maps-source")) return 6;

    unsigned char* anon=mmap(NULL,2*PAGE,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if (anon==MAP_FAILED || stats(&anon_ready) ||
        anon_ready.size!=file_after.size+8 || anon_ready.rss!=file_after.rss+8) return 7;
    unsigned char want[]={0x81,0x00,0x7f,0xff,0x09}, got[sizeof want];
    memcpy(anon+PAGE-2,want,sizeof want);
    int mem=open("/proc/self/mem",O_RDONLY);
    long offset=(long)(anon+PAGE-2);
    if (mem<0 || lseek(mem,offset,SEEK_SET)!=offset || read(mem,got,sizeof got)!=sizeof got ||
        memcmp(want,got,sizeof want) || write(mem,want,sizeof want)>=0 ||
        dup2(mem,STDERR_FILENO)!=STDERR_FILENO ||
        write(STDERR_FILENO,want,sizeof want)>=0 || close(STDERR_FILENO)) return 8;
    if (lseek(mem,(long)(file+2*PAGE),SEEK_SET)!=(long)(file+2*PAGE) ||
        read(mem,got,sizeof got)>=0) return 9; /* do not trigger a demand fault */
    if (file[2*PAGE+7]!='C' || lseek(mem,(long)(file+2*PAGE+7),SEEK_SET)!=(long)(file+2*PAGE+7) ||
        read(mem,got,1)!=1 || got[0]!='C') return 10;
    if (lseek(mem,(long)(anon+PAGE*2-1),SEEK_SET)!=(long)(anon+PAGE*2-1) ||
        read(mem,got,2)!=1) return 11; /* a hole returns a short prefix */
    if (lseek(mem,offset,SEEK_SET)!=offset) return 12;
    long parent=getpid();
    char parent_mem[80];
    snprintf(parent_mem,sizeof parent_mem,"/proc/%ld/mem",parent);
    int child=fork(), status;
    if (child<0) return 13;
    if (!child) {
        if (read(mem,got,sizeof got)>=0 || open(parent_mem,O_RDONLY)>=0) _exit(21);
        int self=open("/proc/self/mem",O_RDONLY);
        if (self<0 || lseek(self,offset,SEEK_SET)!=offset || read(self,got,sizeof got)!=sizeof got ||
            memcmp(want,got,sizeof want) || close(self)) _exit(22);
        _exit(0);
    }
    if (waitpid(child,&status,0)!=child || status) {
        printf("proc memory child status %d\n",status);
        return 14;
    }
    if (close(mem) || munmap((void*)file,3*PAGE) || munmap(anon,2*PAGE) ||
        stats(&unmapped) || !same(unmapped,baseline)) return 15;
    puts("PROC MEMORY PASS: image/stack maps, lazy and resident accounting, self-only memory");
    return 0;
}

int main(void) {
    int r=verify();
    if (r) printf("PROC MEMORY FAIL %d\n",r);
    return r;
}
