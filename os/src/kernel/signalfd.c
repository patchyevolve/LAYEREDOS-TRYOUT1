#include "kernel.h"
#include "signalfd.h"
#include "epoll.h"
#include "fcntl.h"
#include "kmalloc.h"
#include "net.h"
#include "process.h"
#include "security.h"
#include "sync.h"
#include "sched.h"
#include "hal.h"
#include "vfs.h"

#define SIGNAL_RECORD_SIZE 128
#define ABI_SIGTERM 15
#define ABI_SIGCHLD 4
#define ABI_SIGUSR1 17

struct sigfd { uint64_t mask; int nonblock; };

uint64_t service_signal_mask(uint64_t user) {
    return ((user & (1ULL << (ABI_SIGTERM - 1))) ? 1ULL << SIGTERM : 0) |
           ((user & (1ULL << (ABI_SIGCHLD - 1))) ? 1ULL << SIGCHLD : 0) |
           ((user & (1ULL << (ABI_SIGUSR1 - 1))) ? 1ULL << SIGUSR1 : 0);
}

uint64_t service_signal_user_mask(uint64_t kernel) {
    return ((kernel & (1ULL << SIGTERM)) ? 1ULL << (ABI_SIGTERM - 1) : 0) |
           ((kernel & (1ULL << SIGCHLD)) ? 1ULL << (ABI_SIGCHLD - 1) : 0) |
           ((kernel & (1ULL << SIGUSR1)) ? 1ULL << (ABI_SIGUSR1 - 1) : 0);
}

static uint64_t pending(process_t* p, vfs_node_t* node) {
    struct sigfd* file = node->private_data;
    return p->pending_signals & p->blocked_signals & __atomic_load_n(&file->mask,__ATOMIC_RELAXED);
}

static int64_t signal_read(vfs_node_t* node, void* buf, uint64_t count, uint64_t offset) {
    (void)offset;
    process_t* p = current_thread ? current_thread->proc : NULL;
    if (!p || count < SIGNAL_RECORD_SIZE) return ERR_INVAL;
    cpu_flags_t irq;
    struct sigfd* file=node->private_data;
    uint64_t queued;
    for (;;) {
        spinlock_acquire(&p->signal_lock,&irq);
        queued=pending(p,node);
        if (queued) break;
        if (file->nonblock || (p->pending_signals&~p->blocked_signals)) {
            int err=file->nonblock?ERR_AGAIN:ERR_INTR;
            spinlock_release(&p->signal_lock,irq);
            return err;
        }
        (void)sched_block_until_unlock(&p->signal_lock,hal_timer_get_ns()+20000000ULL,
                                       &p->signal_lock,irq);
    }
    unsigned signo;
    if (queued & (1ULL << SIGTERM)) {
        p->pending_signals &= ~(1ULL << SIGTERM);
        signo = ABI_SIGTERM;
    } else if (queued & (1ULL << SIGCHLD)) {
        p->pending_signals &= ~(1ULL << SIGCHLD);
        signo = ABI_SIGCHLD;
    } else {
        p->pending_signals &= ~(1ULL << SIGUSR1);
        signo = ABI_SIGUSR1;
    }
    spinlock_release(&p->signal_lock, irq);
    kmemset(buf, 0, SIGNAL_RECORD_SIZE);
    kmemcpy(buf, &signo, sizeof signo);
    return SIGNAL_RECORD_SIZE;
}

static int signal_poll(vfs_node_t* node, int events, int* revents) {
    process_t* p = current_thread ? current_thread->proc : NULL;
    if (!p) return ERR_INVAL;
    cpu_flags_t irq;
    spinlock_acquire(&p->signal_lock, &irq);
    *revents = pending(p, node) ? events & POLLIN : 0;
    spinlock_release(&p->signal_lock, irq);
    return 0;
}

static const void* signal_poll_key(vfs_node_t* node) {
    (void)node;
    process_t* p=current_thread?current_thread->proc:NULL;
    return p?&p->signal_lock:NULL;
}

static void destroy(void* data) { kfree(data); }
static vfs_file_ops_t ops = {.read=signal_read,.poll=signal_poll,.poll_identity=signal_poll_key};
static vfs_fs_t fs = {.name = "signalfd", .ops = &ops};

int kernel_signalfd(int fd,uint64_t mask,int flags) {
    uint64_t internal=service_signal_mask(mask);
    if (fd< -1 || (flags&~SFD_NONBLOCK) || !internal ||
        mask!=service_signal_user_mask(internal)) return ERR_INVAL;
    if (fd>=0) {
        if (fd>=VFS_MAX_FDS) return ERR_BADFD;
        cpu_flags_t irq;
        spinlock_acquire(&vfs_global_lock,&irq);
        const vfs_fd_t* f=&vfs_get_fd_table()[fd];
        vfs_node_t* node=f->used?f->node:NULL;
        if (!node || node->fs!=&fs) {
            spinlock_release(&vfs_global_lock,irq);
            return ERR_BADFD;
        }
        struct sigfd* file=node->private_data;
        __atomic_store_n(&file->mask,internal,__ATOMIC_RELEASE);
        spinlock_release(&vfs_global_lock,irq);
        process_t* self=current_thread?current_thread->proc:NULL;
        if (self) {
            epoll_signal_source(&self->signal_lock);
            sched_wake_timed(&self->signal_lock);
        }
        return fd;
    }
    struct sigfd* file = kmalloc(sizeof(*file));
    vfs_node_t* node = kmalloc(sizeof(*node));
    if (!node || !file) {
        if (node) kfree(node);
        if (file) kfree(file);
        return ERR_NOMEM;
    }
    file->mask=internal;
    file->nonblock=!!(flags&SFD_NONBLOCK);
    kmemset(node, 0, sizeof(*node));
    node->fs = &fs;
    node->private_data = file;
    node->dynamic = 1;
    node->refcount = 1;
    node->destructor = destroy;
    kstrncpy(node->name, "signalfd", VFS_MAX_NAME - 1);
    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock, &irq);
    vfs_fd_t* table = vfs_get_fd_table();
    for (int i = 3; i < VFS_MAX_FDS; ++i) {
        if (!table[i].used) {
            table[i] = (vfs_fd_t){.node=node, .flags=O_RDONLY | (flags&SFD_NONBLOCK?O_NONBLOCK:0), .used=1};
            spinlock_release(&vfs_global_lock, irq);
            return i;
        }
    }
    spinlock_release(&vfs_global_lock, irq);
    kfree(node);
    kfree(file);
    return ERR_NOMEM;
}
