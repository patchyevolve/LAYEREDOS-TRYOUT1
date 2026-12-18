#ifndef EPOLL_H
#define EPOLL_H

#include "types.h"

#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_MOD 2
#define EPOLL_CTL_DEL 3

#define EPOLLIN    0x001
#define EPOLLOUT   0x004
#define EPOLLERR   0x008
#define EPOLLHUP   0x010
#define EPOLL_CLOEXEC 02000000
#define EPOLLONESHOT 0x40000000u
#define EPOLLET    0x80000000u

#define MAX_EPOLL_ITEMS 64
#define MAX_EPOLL_INSTANCES 32

typedef struct epoll_event {
    uint32_t events;
    uint64_t data;
} epoll_event_t;

void epoll_init(void);
/* Opaque identity shared by ready-state producers and their VFS facades. */
void epoll_signal_source(const void* key);

#ifdef KERNEL_SELF_TEST
uint64_t epoll_test_poll_count(int epfd);
#endif

/* Internal API (for kernel self-tests and other kernel modules) */
int do_epoll_create1(int flags);
int do_epoll_ctl(int epfd,int op,int fd,const epoll_event_t* event);
int do_epoll_wait(int epfd, epoll_event_t* events, int maxevents, int timeout);

#endif
