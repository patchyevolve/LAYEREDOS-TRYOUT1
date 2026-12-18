#include <mqueue.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/time.h>
#include <unistd.h>

static unsigned char out[4096],in[4096];

static uint64_t nanos(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC,&t)) return 0;
    return (uint64_t)t.tv_sec*1000000000ULL+t.tv_nsec;
}

static unsigned char sample(unsigned id,unsigned index) {
    return (unsigned char)(id*23U+index*11U+(index>>8));
}

static int capacity(void) {
    const char* name="/stage8-max-mq";
    struct mq_attr config={.mq_maxmsg=128,.mq_msgsize=4096},observed;
    int fd=mq_open(name,O_RDWR|O_CREAT|O_EXCL|O_NONBLOCK,0600,&config);
    if (fd<0 || mq_getattr(fd,&observed) || observed.mq_maxmsg!=128 ||
        observed.mq_msgsize!=4096 || observed.mq_curmsgs) return 1;
    for (unsigned i=0;i<128;i++) {
        for (unsigned j=0;j<sizeof out;j++) out[j]=sample(i,j);
        if (mq_send(fd,(const char*)out,sizeof out,i%32)) return 2;
    }
    if (mq_send(fd,"X",1,0)>=0 || errno!=EAGAIN || mq_getattr(fd,&observed) ||
        observed.mq_curmsgs!=128) return 3;
    for (int p=31;p>=0;p--) {
        for (unsigned repeat=0;repeat<4;repeat++) {
            unsigned priority=99;
            unsigned id=(unsigned)p+repeat*32U;
            if (mq_receive(fd,(char*)in,sizeof in,&priority)!=sizeof in ||
                priority!=(unsigned)p) return 4;
            for (unsigned j=0;j<sizeof in;j++) if (in[j]!=sample(id,j)) return 5;
        }
    }
    if (mq_receive(fd,(char*)in,sizeof in,NULL)>=0 || errno!=EAGAIN ||
        mq_close(fd) || mq_unlink(name)) return 6;
    return 0;
}

static int waits(void) {
    const char* name="/stage8-wait-mq";
    struct mq_attr config={.mq_maxmsg=1,.mq_msgsize=4096};
    int fd=mq_open(name,O_RDWR|O_CREAT|O_EXCL,0600,&config);
    if (fd<0 || mq_send(fd,"A",1,3)) return 11;
    uint64_t start=nanos();
    if (mq_send_wait(fd,"X",1,4,35)>=0 || errno!=ETIMEDOUT ||
        nanos()-start<35000000ULL) return 12;
    int wake[2];
    if (pipe(wake)) return 13;
    int child=fork(),status=-1;
    if (child<0) return 14;
    if (!child) {
        uint64_t since=nanos();
        if (close(wake[0]) || write(wake[1],"R",1)!=1) _exit(21);
        if (mq_send_wait(fd,"B",1,7,1600) || nanos()-since<40000000ULL) _exit(22);
        _exit(0);
    }
    char ready;
    const struct timespec pause={.tv_nsec=90000000};
    if (close(wake[1]) || read(wake[0],&ready,1)!=1 || ready!='R' ||
        nanosleep(&pause,NULL)) return 15;
    unsigned priority=0;
    if (mq_receive_wait(fd,(char*)in,sizeof in,&priority,500)!=1 || in[0]!='A' ||
        priority!=3 || waitpid(child,&status,0)!=child || status ||
        mq_receive_wait(fd,(char*)in,sizeof in,&priority,500)!=1 || in[0]!='B' || priority!=7) {
        printf("MQ blocked child status=%d\n",status);
        return 16;
    }
    start=nanos();
    if (mq_receive_wait(fd,(char*)in,sizeof in,&priority,35)>=0 || errno!=ETIMEDOUT ||
        nanos()-start<35000000ULL) return 17;
    if (close(wake[0]) || mq_unlink(name) || mq_close(fd)) return 18;
    return 0;
}

static int readiness(void) {
    const char* name="/stage8-ready-mq";
    struct mq_attr cfg={.mq_maxmsg=1,.mq_msgsize=16};
    int wr=mq_open(name,O_WRONLY|O_NONBLOCK|O_CREAT|O_EXCL,0600,&cfg);
    int rd=mq_open(name,O_RDONLY|O_NONBLOCK);
    int ep=epoll_create1(0);
    struct epoll_event ev={.events=EPOLLIN|EPOLLOUT,.data=29},out;
    if (wr<0 || rd<0 || ep<0 || epoll_ctl(ep,EPOLL_CTL_ADD,rd,&ev) ||
        epoll_wait(ep,&out,1,15)!=0) return 21;
    int child=fork(),status=-1;
    if (child<0) return 22;
    if (!child) {
        const struct timespec delay={0,55000000};
        if (nanosleep(&delay,NULL) || mq_send(wr,"Q",1,1)) _exit(23);
        _exit(0);
    }
    if (epoll_wait(ep,&out,1,1600)!=1 || out.events!=EPOLLIN || out.data!=29 ||
        mq_receive(rd,(char*)in,16,NULL)!=1 || in[0]!='Q' ||
        waitpid(child,&status,0)!=child || status || epoll_wait(ep,&out,1,20)!=0 ||
        mq_close(rd) || mq_close(wr) || mq_unlink(name) || close(ep)) return 24;
    return 0;
}

int main(void) {
    int rc=capacity();
    if (!rc) rc=waits();
    if (!rc) rc=readiness();
    if (rc) printf("MQ CAPACITY FAIL %d errno=%d\n",rc,errno);
    else puts("MQ CAPACITY PASS: 128 messages, 4096 bytes, priority/FIFO, timeout and peer wake");
    return rc;
}
