#include "kernel.h"
#include "eventfd.h"
#include "epoll.h"
#include "sched.h"
#include "hal.h"
#include "process.h"
#include "fcntl.h"
#include "kmalloc.h"
#include "net.h"
#include "sync.h"
#include "vfs.h"

#define EVENTFD_MAX (~0ULL - 1)

struct event_counter {
    spinlock_t lock;
    uint64_t value;
    uint64_t read_epoch, write_epoch;
    int semaphore,nonblock;
    unsigned read_key,write_key;
};

static int wait_counter(struct event_counter* c,const void* key,cpu_flags_t flags) {
    if (c->nonblock) {
        spinlock_release(&c->lock,flags);
        return ERR_AGAIN;
    }
    process_t* self=current_thread?current_thread->proc:NULL;
    if (self && (__atomic_load_n(&self->pending_signals,__ATOMIC_RELAXED)&
                 ~__atomic_load_n(&self->blocked_signals,__ATOMIC_RELAXED))) {
        spinlock_release(&c->lock,flags);
        return ERR_INTR;
    }
    (void)sched_block_until_unlock(key,hal_timer_get_ns()+20000000ULL,&c->lock,flags);
    return 0;
}

static int64_t event_read(vfs_node_t* node,void* buf,uint64_t count,uint64_t offset) {
    (void)offset;
    if (count<8) return ERR_INVAL;
    struct event_counter* c=node->private_data;
    for (;;) {
        cpu_flags_t flags;
        spinlock_acquire(&c->lock,&flags);
        if (!c->value) {
            int err=wait_counter(c,&c->read_key,flags);
            if (err) return err;
            continue;
        }
        uint64_t v=c->semaphore?1:c->value;
        int became_writable=c->value==EVENTFD_MAX;
        if (became_writable) ++c->write_epoch;
        c->value-=v;
        if (became_writable) epoll_signal_source(c);
        spinlock_release(&c->lock,flags);
        sched_wake_timed(&c->write_key);
        kmemcpy(buf,&v,8);
        return 8;
    }
}

static int64_t event_write(vfs_node_t* node,const void* buf,uint64_t count,uint64_t offset) {
    (void)offset;
    if (count!=8) return ERR_INVAL;
    uint64_t v;
    kmemcpy(&v,buf,8);
    if (v>EVENTFD_MAX) return ERR_INVAL;
    struct event_counter* c=node->private_data;
    for (;;) {
        cpu_flags_t flags;
        spinlock_acquire(&c->lock,&flags);
        if (v>EVENTFD_MAX-c->value) {
            int err=wait_counter(c,&c->write_key,flags);
            if (err) return err;
            continue;
        }
        int became_readable=v && !c->value;
        if (became_readable) ++c->read_epoch;
        c->value+=v;
        if (became_readable) epoll_signal_source(c);
        spinlock_release(&c->lock,flags);
        if (v) sched_wake_timed(&c->read_key);
        return 8;
    }
}

static int event_poll_state(vfs_node_t* node, int events, int* revents, uint64_t* epochs) {
    struct event_counter* c = node->private_data;
    cpu_flags_t flags;
    spinlock_acquire(&c->lock, &flags);
    if (epochs) {
        epochs[VFS_POLL_READ] = c->read_epoch;
        epochs[VFS_POLL_WRITE] = c->write_epoch;
        epochs[VFS_POLL_TERMINAL] = 0;
    }
    *revents = ((c->value ? POLLIN : 0) | (c->value < EVENTFD_MAX ? POLLOUT : 0)) & events;
    spinlock_release(&c->lock, flags);
    return 0;
}

static int event_poll(vfs_node_t* node, int events, int* revents) {
    return event_poll_state(node, events, revents, NULL);
}

static void event_destroy(void* counter) { kfree(counter); }

static vfs_file_ops_t event_ops = {
    .read = event_read, .write = event_write, .poll = event_poll, .poll_edge = event_poll_state, .poll_driven=1,
};
static vfs_fs_t event_fs = {.name = "eventfd", .ops = &event_ops};

int kernel_eventfd(unsigned int initial, int flags) {
    if (flags & ~(EFD_NONBLOCK | EFD_SEMAPHORE))
        return ERR_INVAL;
    struct event_counter* counter = kmalloc(sizeof(*counter));
    vfs_node_t* node = kmalloc(sizeof(*node));
    if (!node || !counter) {
        if (node) kfree(node);
        if (counter) kfree(counter);
        return ERR_NOMEM;
    }
    spinlock_init(&counter->lock, "eventfd");
    counter->value = initial;
    counter->read_epoch = counter->write_epoch = 1;
    counter->semaphore=!!(flags&EFD_SEMAPHORE);
    counter->nonblock=!!(flags&EFD_NONBLOCK);
    kmemset(node, 0, sizeof(*node));
    node->fs = &event_fs;
    node->private_data = counter;
    node->dynamic = 1;
    node->destructor = event_destroy;
    node->refcount = 1;
    kstrncpy(node->name, "eventfd", VFS_MAX_NAME - 1);

    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock, &irq);
    vfs_fd_t* table = vfs_get_fd_table();
    for (int i = 3; i < VFS_MAX_FDS; ++i) {
        if (!table[i].used) {
            table[i] = (vfs_fd_t){.node=node, .flags=O_RDWR | (flags&EFD_NONBLOCK?O_NONBLOCK:0), .used=1};
            spinlock_release(&vfs_global_lock, irq);
            return i;
        }
    }
    spinlock_release(&vfs_global_lock, irq);
    kfree(node);
    kfree(counter);
    return ERR_NOMEM;
}
