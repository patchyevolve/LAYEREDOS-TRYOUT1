#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/time.h>
#include "../lib/libuser/syscall.h"

static char text[16384];
struct sample { long busy, idle, core_busy, ctxt, intr, live; };

static int read_view(const char* path) {
    int fd=open(path,O_RDONLY);
    if (fd<0) return -1;
    size_t n=0;
    while (n<sizeof text-1) {
        int got=read(fd,text+n,sizeof text-1-n);
        if (got<0) { close(fd); return -1; }
        if (!got) break;
        n+=(size_t)got;
    }
    text[n]=0;
    return close(fd) || !n || n==sizeof text-1 ? -1 : 0;
}

static unsigned occurrences(const char* needle) {
    unsigned n=0;
    const char* p=text;
    while ((p=strstr(p,needle))) { n++; p+=strlen(needle); }
    return n;
}

static int counters(const char* p,long* busy,long* idle) {
    if (!p || strncmp(p,"0 0 ",4)) return -1;
    p+=4;
    *busy=atol(p);
    while (*p>='0' && *p<='9') p++;
    if (*p++!=' ') return -1;
    *idle=atol(p);
    return *busy<0 || *idle<0 ? -1 : 0;
}

static int snapshot(struct sample* s,unsigned cpu,unsigned want_count) {
    char row[24];
    snprintf(row,sizeof row,"\ncpu%u ",cpu);
    if (read_view("/proc/stat") || strncmp(text,"cpu ",4) ||
        occurrences("\ncpu")!=want_count || counters(text+4,&s->busy,&s->idle)) return -1;
    const char* ctxt=strstr(text,"\nctxt "), *intr=strstr(text,"\nintr ");
    const char* live=strstr(text,"\nprocesses_live "), *line=strstr(text,row);
    long unused;
    if (!ctxt || !intr || !live || !line ||
        counters(line+strlen(row),&s->core_busy,&unused)) return -1;
    s->ctxt=atol(ctxt+6); s->intr=atol(intr+6); s->live=atol(live+16);
    return s->ctxt<=0 || s->intr<=0 || s->live<2 ? -1 : 0;
}

static unsigned long long now(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC,&t)) return 0;
    return (unsigned long long)t.tv_sec*1000000000ULL+(unsigned long long)t.tv_nsec;
}

static int test(unsigned count) {
    unsigned cpu=count-1;
    if (read_view("/proc/cpuinfo") || occurrences("processor\t:")!=count ||
        occurrences("vendor_id\t:")!=count || occurrences("model name\t:")!=count ||
        occurrences("flags\t\t:")!=count || !strstr(text," sse2") || !strstr(text," tsc"))
        return 1;
    unsigned x[4];
    char vendor[13];
    asm volatile("cpuid":"=a"(x[0]),"=b"(x[1]),"=c"(x[2]),"=d"(x[3]):"a"(0));
    memcpy(vendor,&x[1],4); memcpy(vendor+4,&x[3],4); memcpy(vendor+8,&x[2],4); vendor[12]=0;
    if (!strstr(text,vendor)) return 2;
    if (read_view("/proc/uptime") || !strstr(text," ") || !strstr(text,".")) return 3;
    unsigned long long mask=1ULL<<cpu;
    if (__syscall2(SYS_SCHED_SETAFFINITY,0,(long)&mask)<0) return 4;
    const struct timespec pause={0,330000000};
    struct sample a={0},b={0},c={0};
    if (snapshot(&a,cpu,count)) { printf("CPU snapshot before sleep failed:\n%s\n",text); return 5; }
    unsigned long long rested=now();
    if (!rested || nanosleep(&pause,NULL)) return 5;
    unsigned long long elapsed=now()-rested;
    if (elapsed<330000000ULL) {
        printf("CPU sleep returned before its monotonic deadline: %llu ns\n",elapsed);
        return 5;
    }
    if (snapshot(&b,cpu,count)) { printf("CPU snapshot after sleep failed:\n%s\n",text); return 5; }
    if (b.idle-a.idle<15 || b.busy<a.busy || b.ctxt<=a.ctxt || b.intr<=a.intr) {
        printf("CPU sleep: busy %ld->%ld idle %ld->%ld ctxt %ld->%ld intr %ld->%ld\n",
               a.busy,b.busy,a.idle,b.idle,a.ctxt,b.ctxt,a.intr,b.intr);
        return 6;
    }
    unsigned long long start=now();
    if (!start) return 7;
    while (now()-start<330000000ULL) asm volatile("pause");
    if (snapshot(&c,cpu,count) || c.core_busy-b.core_busy<20 ||
        c.busy-b.busy<20 || c.idle<b.idle) {
        printf("CPU busy on %u before=%ld after=%ld aggregate=%ld->%ld\n",
               cpu,b.core_busy,c.core_busy,b.busy,c.busy);
        return 8;
    }
    printf("CPU VIEW PASS: %u online; cpu%u busy +%ld cs, idle +%ld cs, context switches +%ld\n",
           count,cpu,c.core_busy-b.core_busy,b.idle-a.idle,c.ctxt-a.ctxt);
    return 0;
}

int main(int argc,char** argv) {
    int c=argc==2?atoi(argv[1]):0;
    if (c<1 || c>64) return 2;
    int r=test((unsigned)c);
    if (r) printf("CPU VIEW FAIL %d\n",r);
    return r;
}
