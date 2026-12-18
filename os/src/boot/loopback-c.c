#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/time.h>
#include <sys/ioctl.h>

typedef union {
    struct sockaddr sa;
    struct sockaddr_in v4;
    struct sockaddr_in6 v6;
} address_t;

static address_t endpoint(int af,unsigned port,unsigned host) {
    address_t a={0};
    if (af==AF_INET) {
        a.v4.sin_family=AF_INET;
        a.v4.sin_port=__builtin_bswap16(port);
        a.v4.sin_addr=__builtin_bswap32((127U<<24)|host);
    } else {
        a.v6.sin6_family=AF_INET6;
        a.v6.sin6_port=__builtin_bswap16(port);
        a.v6.sin6_addr[15]=1;
    }
    return a;
}

static socklen_t width(int af) { return af==AF_INET?sizeof(struct sockaddr_in):sizeof(struct sockaddr_in6); }
static int same_address(const address_t* a,const address_t* b,int af) {
    if (af==AF_INET) return a->v4.sin_family==AF_INET && a->v4.sin_addr==b->v4.sin_addr;
    return a->v6.sin6_family==AF_INET6 && !memcmp(a->v6.sin6_addr,b->v6.sin6_addr,16);
}
static int timeouts(int fd) {
    const struct timeval t={.tv_sec=2};
    return setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&t,sizeof t) ||
           setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&t,sizeof t);
}

static int udp_child(int af,address_t server) {
    int fd=socket(af,SOCK_DGRAM,0);
    if (fd<0 || timeouts(fd)) return 11;
    if (af==AF_INET) {
        address_t wrong=server;
        wrong.v4.sin_addr=__builtin_bswap32(0x7f000006);
        if (sendto(fd,"wrong",5,0,&wrong.sa,width(af))!=5) return 12;
    }
    unsigned char msg[1399],answer[sizeof msg];
    for (unsigned i=0;i<sizeof msg;i++) msg[i]=(unsigned char)(i*13u+7u);
    address_t from={0};
    socklen_t n=sizeof from;
    if (sendto(fd,msg,sizeof msg,0,&server.sa,width(af))!=sizeof msg ||
        recvfrom(fd,answer,sizeof answer,0,&from.sa,&n)!=sizeof answer ||
        n!=width(af) || !same_address(&from,&server,af) ||
        memcmp(msg,answer,sizeof msg)) return 13;
    return close(fd)?14:0;
}

static int udp_run(int af,unsigned port) {
    address_t server=endpoint(af,port,7);
    int fd=socket(af,SOCK_DGRAM,0);
    if (fd<0 || timeouts(fd) || bind(fd,&server.sa,width(af))) return 15;
    int ep=epoll_create1(0);
    struct epoll_event watch={.events=EPOLLIN|EPOLLET,.data=181},ready;
    if (ep<0 || epoll_ctl(ep,EPOLL_CTL_ADD,fd,&watch) ||
        epoll_wait(ep,&ready,1,15)) return 34;
    int child=fork(),status;
    if (child<0) return 16;
    if (!child) _exit(udp_child(af,server));
    unsigned char buf[1399];
    address_t from={0},want=endpoint(af,0,1);
    socklen_t n=sizeof from;
    if (epoll_wait(ep,&ready,1,1800)!=1 || ready.events!=EPOLLIN ||
        ready.data!=181 || epoll_wait(ep,&ready,1,15)!=0 || close(ep)) return 35;
    int got=recvfrom(fd,buf,sizeof buf,0,&from.sa,&n);
    if (got!=sizeof buf || n!=width(af) || !same_address(&from,&want,af)) {
        printf("loopback UDP receiver af=%d count=%d addrsize=%u\n",af,got,n);
        return 17;
    }
    if (sendto(fd,buf,sizeof buf,0,&from.sa,n)!=sizeof buf) return 18;
    if (close(fd) || waitpid(child,&status,0)!=child || status) {
        printf("loopback UDP child status=%d\n",status);
        return 19;
    }
    return 0;
}

static int tcp_read(int fd,unsigned char* buf,unsigned len) {
    unsigned done=0;
    while (done<len) {
        int n=recv(fd,buf+done,len-done,0);
        if (n<=0) return -1;
        done+=n;
    }
    return 0;
}

enum { TCP_GUEST_FIXTURE_BYTES=65536 };

static int tcp_send_stream(int fd,const unsigned char* bytes,unsigned size,int ep,int witness) {
    unsigned used=0;
    int blocked=0;
    while (used<size) {
        int n=send(fd,bytes+used,size-used,0);
        if (n>0) { used+=(unsigned)n; continue; }
        if (n>=0 || errno!=EAGAIN || ep<0) return -1;
        if (!blocked && witness>=0 && write(witness,"B",1)!=1) return -1;
        blocked=1;
        struct epoll_event ready;
        if (epoll_wait(ep,&ready,1,1900)!=1 || !(ready.events&EPOLLOUT)) return -1;
    }
    return witness>=0 && !blocked?-1:0;
}

static int tcp_child(int af,address_t server,int witness) {
    if (af==AF_INET) {
        address_t wrong=server;
        wrong.v4.sin_addr=__builtin_bswap32(0x7f000006);
        int fd=socket(af,SOCK_STREAM,0);
        if (fd<0 || timeouts(fd) || connect(fd,&wrong.sa,width(af))==0 || close(fd)) return 21;
    }
    int fd=socket(af,SOCK_STREAM,0);
    if (fd<0 || timeouts(fd) || connect(fd,&server.sa,width(af))) return 22;
    address_t local={0},peer={0},want=endpoint(af,0,1);
    socklen_t n=sizeof local,m=sizeof peer;
    if (getsockname(fd,&local.sa,&n) || n!=width(af) || !same_address(&local,&want,af) ||
        getpeername(fd,&peer.sa,&m) || m!=width(af) || !same_address(&peer,&server,af)) return 23;
    static unsigned char msg[TCP_GUEST_FIXTURE_BYTES],answer[sizeof msg];
    for (unsigned i=0;i<sizeof msg;i++) msg[i]=(unsigned char)(i*17u+3u+(i>>7));
    int on=1,off=0,ep=epoll_create1(0);
    struct epoll_event out={.events=EPOLLOUT,.data=283};
    if (ep<0 || ioctl(fd,FIONBIO,&on) || recv(fd,answer,1,0)>=0 || errno!=EAGAIN ||
        epoll_ctl(ep,EPOLL_CTL_ADD,fd,&out) ||
        tcp_send_stream(fd,msg,sizeof msg,ep,witness) || close(witness) ||
        close(ep) || ioctl(fd,FIONBIO,&off) || tcp_read(fd,answer,sizeof answer) ||
        memcmp(msg,answer,sizeof msg)) return 24;
    return close(fd)?25:0;
}

static int tcp_run(int af,unsigned port) {
    address_t server=endpoint(af,port,7);
    int listener=socket(af,SOCK_STREAM,0);
    if (listener<0 || bind(listener,&server.sa,width(af)) || listen(listener,4)) return 26;
    int ep=epoll_create1(0),on=1;
    struct epoll_event watch={.events=EPOLLIN|EPOLLET,.data=271},ready;
    if (ep<0 || ioctl(listener,FIONBIO,&on) || epoll_ctl(ep,EPOLL_CTL_ADD,listener,&watch) ||
        epoll_wait(ep,&ready,1,15) || accept(listener,NULL,NULL)>=0 || errno!=EAGAIN)
        return 36;
    int sync[2];
    if (pipe(sync)) return 39;
    int child=fork(),status=-1;
    if (child<0) return 27;
    if (!child) {
        close(sync[0]);
        _exit(tcp_child(af,server,sync[1]));
    }
    if (close(sync[1])) return 40;
    address_t from={0},want=endpoint(af,0,1);
    socklen_t n=sizeof from;
    if (epoll_wait(ep,&ready,1,5000)!=1 || ready.data!=271 ||
        ready.events!=EPOLLIN || epoll_wait(ep,&ready,1,15)) return 37;
    int fd=accept(listener,&from.sa,&n);
    if (fd<0) {
        waitpid(child,&status,0);
        printf("loopback TCP accept af=%d child=%d\n",af,status);
        return 28;
    }
    if (n!=width(af) || !same_address(&from,&want,af) || timeouts(fd)) return 29;
    watch.data=272;
    if (epoll_ctl(ep,EPOLL_CTL_DEL,listener,NULL) ||
        epoll_ctl(ep,EPOLL_CTL_ADD,fd,&watch) ||
        epoll_wait(ep,&ready,1,5000)!=1 || ready.data!=272 ||
        !(ready.events&EPOLLIN) || close(ep)) return 38;
    char backpressure;
    if (read(sync[0],&backpressure,1)!=1 || backpressure!='B' || close(sync[0])) return 41;
    static unsigned char msg[TCP_GUEST_FIXTURE_BYTES];
    unsigned char extra;
    if (tcp_read(fd,msg,sizeof msg) || tcp_send_stream(fd,msg,sizeof msg,-1,-1) ||
        recv(fd,&extra,1,0)!=0) {
        waitpid(child,&status,0);
        printf("loopback TCP I/O af=%d child=%d\n",af,status);
        return 30;
    }
    if (close(fd) || close(listener) || waitpid(child,&status,0)!=child || status) {
        printf("loopback TCP child status=%d\n",status);
        return 31;
    }
    return 0;
}

static int full_table_accept(unsigned port) {
    address_t server=endpoint(AF_INET,port,7);
    int listener=socket(AF_INET,SOCK_STREAM,0),client=socket(AF_INET,SOCK_STREAM,0);
    int fillers[96],filled=0;
    if (listener<0 || client<0 || bind(listener,&server.sa,width(AF_INET)) ||
        listen(listener,2) || timeouts(client)) return 51;
    while (filled<96) {
        int fd=socket(AF_INET,SOCK_STREAM,0);
        if (fd<0) break;
        fillers[filled++]=fd;
    }
    if (filled<2 || filled==96 || close(fillers[--filled])) return 52;
    /* Leave exactly one free transport entry for the SYN's accepted
     * child. The user-facing accept call must not need another. */
    int child=fork(),status=-1;
    if (child<0) return 53;
    if (!child) {
        char mark;
        if (connect(client,&server.sa,width(AF_INET)) ||
            recv(client,&mark,1,0)!=1 || mark!='T') _exit(54);
        _exit(0);
    }
    int accepted=accept(listener,NULL,NULL);
    if (accepted<0 || send(accepted,"T",1,0)!=1 ||
        waitpid(child,&status,0)!=child || status) return 55;
    if (close(accepted) || close(client) || close(listener)) return 56;
    for (int i=0;i<filled;i++) if (close(fillers[i])) return 57;
    return 0;
}

/* The unbound high-port loopback endpoint silently ignores SYN. Keep
 * this regression independent of host delays, DNS and packet routing. */
static int connect_deadline(void) {
    address_t sink=endpoint(AF_INET,64999,1);
    const struct timeval limit={.tv_usec=650000};
    struct timespec a,b;
    int fd=socket(AF_INET,SOCK_STREAM,0);
    if (fd<0 || setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&limit,sizeof limit) ||
        clock_gettime(CLOCK_MONOTONIC,&a)) return 61;
    if (!connect(fd,&sink.sa,width(AF_INET)) || clock_gettime(CLOCK_MONOTONIC,&b) || close(fd)) return 62;
    long ms=(b.tv_sec-a.tv_sec)*1000+(b.tv_nsec-a.tv_nsec)/1000000;
    if (ms<640 || ms>2500) { printf("TCP CONNECT DEADLINE FAIL %ld ms\n",ms); return 63; }
    fd=socket(AF_INET,SOCK_STREAM,0);
    int alias=fd>=0?dup(fd):-1, off=0;
    if (alias<0 || fcntl(alias,F_SETFL,O_NONBLOCK) || fcntl(fd,F_GETFL,0)!= (O_RDWR|O_NONBLOCK) ||
        ioctl(fd,FIONBIO,&off) || fcntl(alias,F_GETFL,0)!=O_RDWR ||
        fcntl(alias,F_SETFL,O_NONBLOCK) || close(alias) || clock_gettime(CLOCK_MONOTONIC,&a)) return 64;
    if (!connect(fd,&sink.sa,width(AF_INET)) || clock_gettime(CLOCK_MONOTONIC,&b) || close(fd)) return 65;
    long nonblocking=(b.tv_sec-a.tv_sec)*1000+(b.tv_nsec-a.tv_nsec)/1000000;
    if (nonblocking>=300) return 66;
    printf("TCP CONNECT DEADLINE PASS %ld ms; nonblocking %ld ms\n",ms,nonblocking);
    return 0;
}

int main(int argc,char** argv) {
    unsigned port=argc>1?atoi(argv[1]):18101;
    if (port<18100 || port>18300) return 2;
    int r=udp_run(AF_INET,port);
    if (!r) r=udp_run(AF_INET6,port+1);
    if (!r) r=tcp_run(AF_INET,port);
    if (!r) r=tcp_run(AF_INET6,port+1);
    if (!r && port==18101) r=full_table_accept(18299);
    if (!r && port==18101) r=connect_deadline();
    if (r) printf("LOOPBACK FAIL %d\n",r);
    else puts("LOOPBACK PASS: IPv4 and IPv6 UDP/TCP, two processes, loopback bindings; 64 KiB TCP each way with backpressure");
    return r;
}
