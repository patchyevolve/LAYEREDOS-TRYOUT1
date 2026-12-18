#include <eventfd.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(void) {
    int ep=epoll_create1(0),fd=eventfd(0,EFD_NONBLOCK);
    if (ep<0 || fd<0) return 1;
    struct epoll_event interest={.events=EPOLLIN|EPOLLONESHOT,.data=123},out;
    uint64_t value=1;
    if (epoll_ctl(ep,EPOLL_CTL_ADD,fd,NULL)>=0 || errno!=EFAULT) return 2;
    if (epoll_ctl(ep,EPOLL_CTL_ADD,fd,&interest) || write(fd,&value,sizeof value)!=sizeof value) return 3;
    if (epoll_wait(ep,NULL,1,0)>=0 || errno!=EFAULT) return 4;
    void* pad=mmap(NULL,4096,PROT_READ,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if (pad==MAP_FAILED || epoll_wait(ep,pad,1,0)>=0 || errno!=EFAULT) return 5;
    if (epoll_wait(ep,&out,1,0)!=1 || out.events!=EPOLLIN || out.data!=123) return 6;
    const unsigned char* bytes=(const unsigned char*)&out;
    for (unsigned i=sizeof out.events;i<__builtin_offsetof(struct epoll_event,data);i++)
        if (bytes[i]) return 7;
    if (epoll_wait(ep,&out,1,0)!=0 || munmap(pad,4096) || close(fd) || close(ep)) return 8;
    puts("EPOLL BUFFER PASS: checked user copies and preserved one-shot readiness");
    return 0;
}
