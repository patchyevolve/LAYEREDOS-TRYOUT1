#include <eventfd.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

static int reuse(void) {
    int pair[2];
    if (socketpair(AF_UNIX,SOCK_STREAM,0,pair)) return 1;
    int value_on=1,value_off=0;
    char unused;
    if (ioctl(pair[1],FIONBIO,NULL)>=0 || errno!=EFAULT ||
        ioctl(pair[1],FIONBIO,&value_on) || recv(pair[1],&unused,1,0)>=0 ||
        errno!=EAGAIN || ioctl(pair[1],FIONBIO,&value_off)) return 8;
    char path[80],target[80],value;
    snprintf(path,sizeof path,"/proc/self/fd/%d",pair[1]);
    int n=readlink(path,target,sizeof target);
    if (n<8 || memcmp(target,"socket:[",8)) return 2;
    int ep=epoll_create1(0);
    struct epoll_event watch={.events=EPOLLIN,.data=101},out;
    if (ep<0 || epoll_ctl(ep,EPOLL_CTL_ADD,pair[1],&watch) ||
        send(pair[0],"A",1,0)!=1 || epoll_wait(ep,&out,1,100)!=1 ||
        out.data!=101 || recv(pair[1],&value,1,0)!=1 || value!='A') return 3;
    int copy=dup2(pair[1],33);
    if (copy!=33 || close(pair[1]) || send(pair[0],"B",1,0)!=1) return 4;
    int replacement=eventfd(0,EFD_NONBLOCK);
    uint64_t one=1;
    if (replacement!=pair[1] || write(replacement,&one,sizeof one)!=sizeof one ||
        epoll_wait(ep,&out,1,15)!=0) return 5;
    watch.data=202;
    if (epoll_ctl(ep,EPOLL_CTL_ADD,replacement,&watch) ||
        epoll_wait(ep,&out,1,80)!=1 || out.data!=202 ||
        recv(copy,&value,1,0)!=1 || value!='B') return 6;
    if (close(copy) || recv(pair[0],&value,1,0)!=0 ||
        close(pair[0]) || close(replacement) || close(ep)) return 7;
    return 0;
}

static int inherit(void) {
    int pair[2];
    if (socketpair(AF_UNIX,SOCK_STREAM,0,pair)) return 11;
    int child=fork(),status=-1;
    if (child<0) return 12;
    if (!child) {
        if (close(pair[0]) || write(pair[1],"child",5)!=5) _exit(13);
        /* Only this process's exit drops this last peer descriptor. */
        _exit(0);
    }
    char buf[8];
    if (close(pair[1]) || read(pair[0],buf,5)!=5 || memcmp(buf,"child",5) ||
        waitpid(child,&status,0)!=child || status || read(pair[0],buf,1)!=0 ||
        close(pair[0])) return 14;
    return 0;
}

static int isolation(void) {
    int f[2];
    if (pipe(f)) return 21;
    int child=fork(),status=-1;
    if (child<0) return 22;
    if (!child) {
        int fd=-1;
        if (close(f[1]) || read(f[0],&fd,sizeof fd)!=sizeof fd || close(f[0])) _exit(23);
        if (send(fd,"X",1,0)>=0 || errno!=EBADF) _exit(24);
        _exit(0);
    }
    int pair[2];
    if (close(f[0]) || socketpair(AF_UNIX,SOCK_STREAM,0,pair) ||
        write(f[1],&pair[0],sizeof pair[0])!=sizeof pair[0] ||
        close(f[1]) || waitpid(child,&status,0)!=child || status ||
        close(pair[0]) || close(pair[1])) {
        printf("socket isolation child status=%d\n",status);
        return 25;
    }
    return 0;
}

static int named(void) {
    struct sockaddr_un address={.sun_family=AF_UNIX};
    strcpy(address.sun_path,"/stage8-disposable-socket");
    for (int i=0;i<8;i++) {
        int listener=socket(AF_UNIX,SOCK_STREAM,0),client=socket(AF_UNIX,SOCK_STREAM,0);
        if (listener<0 || client<0 || bind(listener,(struct sockaddr*)&address,sizeof address) ||
            listen(listener,2) || connect(client,(struct sockaddr*)&address,sizeof address)) return 31;
        int peer=accept(listener,NULL,NULL);
        unsigned char byte=(unsigned char)i,x=0xff;
        if (peer<0 || write(client,&byte,1)!=1 || read(peer,&x,1)!=1 || x!=byte ||
            close(client) || read(peer,&x,1)!=0 || close(peer) || close(listener)) return 32;
    }
    return 0;
}

static int named_peer_ids(void) {
    struct sockaddr_un address={.sun_family=AF_UNIX};
    strcpy(address.sun_path,"/disposable-peer-identity");
    int listener=socket(AF_UNIX,SOCK_STREAM,0);
    if (listener<0 || bind(listener,(struct sockaddr*)&address,sizeof address) ||
        listen(listener,2)) return 61;
    pid_t server=getpid();
    uid_t uid=geteuid();
    gid_t gid=getegid();
    unsigned long caps=0;
    if (capget(server,&caps)) return 62;
    /* The installed diagnostic console has no CAP_SYS_SETUID, even at UID 0.
     * Test that policy rather than treating identity-change denial as an IPC failure.
     * An authorized owner-to-admin connection is separately exercised by sudo tests. */
    const int can_change=!uid && !gid && (caps & (1UL<<5));
    const uid_t child_uid=can_change?1001:uid;
    const gid_t child_gid=can_change?1002:gid;
    pid_t child=fork();
    if (child<0) return 62;
    if (!child) {
        if (close(listener)) _exit(63);
        if (can_change) {
            if (setgid(child_gid) || setuid(child_uid)) _exit(63);
        } else if (!uid && !gid) {
            if (!setgid(1002) || errno!=EPERM || !setuid(1001) || errno!=EPERM)
                _exit(63);
        }
        if (geteuid()!=child_uid || getegid()!=child_gid) _exit(63);
        int client=socket(AF_UNIX,SOCK_STREAM,0);
        struct ucred peer={0};
        socklen_t size=sizeof peer;
        if (client<0 || connect(client,(struct sockaddr*)&address,sizeof address) ||
            getsockopt(client,SOL_SOCKET,SO_PEERCRED,&peer,&size) || size!=sizeof peer ||
            peer.pid!=(uint64_t)server || peer.uid!=(uint32_t)uid || peer.gid!=(uint32_t)gid || close(client)) _exit(64);
        _exit(0);
    }
    int connection=accept(listener,NULL,NULL),status=-1;
    struct ucred peer={0};
    socklen_t size=sizeof peer;
    int valid=connection>=0 && !getsockopt(connection,SOL_SOCKET,SO_PEERCRED,&peer,&size) &&
              size==sizeof peer && peer.pid==(uint64_t)child && peer.uid==(uint32_t)child_uid &&
              peer.gid==(uint32_t)child_gid;
    if (connection>=0) (void)close(connection);
    (void)close(listener);
    if (waitpid(child,&status,0)!=child || status || !valid) {
        printf("named peer status=%d valid=%d uid=%u gid=%u pid=%llu\n",
               status,valid,peer.uid,peer.gid,(unsigned long long)peer.pid);
        return 65;
    }
    puts(can_change?"NAMED PEER PASS: distinct endpoint credentials":
                     "NAMED PEER PASS: both endpoint identities; unauthorized change refused when applicable");
    return 0;
}

static int ready_wrap(void) {
    static unsigned char want[4096],have[4096];
    int sockets[2],on=1;
    if (socketpair(AF_UNIX,SOCK_STREAM,0,sockets) || ioctl(sockets[0],FIONBIO,&on) ||
        ioctl(sockets[1],FIONBIO,&on)) return 41;
    int ep=epoll_create1(0);
    struct epoll_event interest={.events=EPOLLIN|EPOLLET,.data=41},event={0};
    if (ep<0 || epoll_ctl(ep,EPOLL_CTL_ADD,sockets[1],&interest) ||
        epoll_wait(ep,&event,1,15)!=0) return 42;
    for (unsigned round=0;round<12;round++) {
        for (unsigned i=0;i<sizeof want;i++) want[i]=(unsigned char)(round*37U+i*7U+(i>>8));
        /* Stream calls can return partial counts (the syscall bounce
         * buffer is 2 KiB). Fill the actual 4 KiB ring across calls. */
        for (unsigned sent=0;sent<sizeof want;) {
            int n=send(sockets[0],want+sent,sizeof want-sent,0);
            if (n<=0) return 43;
            sent+=(unsigned)n;
        }
        if (send(sockets[0],"X",1,0)>=0 || errno!=EAGAIN) return 47;
        int first=epoll_wait(ep,&event,1,100),first_errno=errno;
        if (first!=1 || event.data!=41 || event.events!=EPOLLIN) {
            printf("socket ring round=%u ready=%d errno=%d flags=%u data=%llu\n",
                   round,first,first_errno,event.events,(unsigned long long)event.data);
            return 48;
        }
        int again=epoll_wait(ep,&event,1,8);
        if (again!=0) {
            printf("socket ring round=%u additional readiness=%d errno=%d flags=%u\n",
                   round,again,errno,event.events);
            return 50;
        }
        for (unsigned read=0;read<sizeof have;) {
            unsigned want_bytes=sizeof have-read;
            if (want_bytes>1361) want_bytes=1361;
            int n=recv(sockets[1],have+read,want_bytes,0);
            if (n<=0) return 44;
            read+=(unsigned)n;
        }
        if (memcmp(want,have,sizeof want)) return 49;
        if (recv(sockets[1],have,1,0)>=0 || errno!=EAGAIN) return 45;
    }
    if (close(sockets[0]) || epoll_wait(ep,&event,1,100)!=1 ||
        !(event.events&EPOLLHUP) || recv(sockets[1],have,1,0)!=0 ||
        epoll_wait(ep,&event,1,8)!=0 || close(sockets[1]) || close(ep)) return 46;
    return 0;
}

int main(void) {
    int result=reuse();
    if (!result) result=inherit();
    if (!result) result=isolation();
    if (!result) result=named();
    if (!result) result=named_peer_ids();
    if (!result) result=ready_wrap();
    if (result) printf("SOCKET FD FAIL %d\n",result);
    else puts("SOCKET FD PASS: dup, inheritance, exit, isolation, proc and epoll identity");
    return result;
}
