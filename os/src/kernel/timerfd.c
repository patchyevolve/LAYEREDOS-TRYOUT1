#include "kernel.h"
#include "timerfd.h"
#include "fcntl.h"
#include "hal.h"
#include "kmalloc.h"
#include "net.h"
#include "sync.h"
#include "vfs.h"

#define NSEC (1000000000ULL)
#define UMAX (~0ULL)
#define MONOTONIC_CLOCK 1

struct timer_counter {
    spinlock_t lock;
    uint64_t deadline, interval, pending;
};

static void update(struct timer_counter* t, uint64_t now) {
    if (!t->deadline || now < t->deadline) return;
    uint64_t n = t->interval ? 1 + (now - t->deadline) / t->interval : 1;
    t->pending = n > UMAX - t->pending ? UMAX : t->pending + n;
    if (!t->interval || n > (UMAX - t->deadline) / t->interval)
        t->deadline = 0;
    else
        t->deadline += n * t->interval;
}

static int64_t timer_read(vfs_node_t* node, void* buf, uint64_t count, uint64_t offset) {
    (void)offset;
    if (count < 8) return ERR_INVAL;
    struct timer_counter* t = node->private_data;
    cpu_flags_t flags;
    spinlock_acquire(&t->lock, &flags);
    update(t, hal_timer_get_ns());
    uint64_t v = t->pending;
    t->pending = 0;
    spinlock_release(&t->lock, flags);
    if (!v) return ERR_AGAIN;
    kmemcpy(buf, &v, 8);
    return 8;
}

static int timer_poll(vfs_node_t* node, int events, int* revents) {
    struct timer_counter* t = node->private_data;
    cpu_flags_t flags;
    spinlock_acquire(&t->lock, &flags);
    update(t, hal_timer_get_ns());
    *revents = t->pending ? events & POLLIN : 0;
    spinlock_release(&t->lock, flags);
    return 0;
}

static void timer_destroy(void* counter) { kfree(counter); }

static vfs_file_ops_t timer_ops = {.read = timer_read, .poll = timer_poll};
static vfs_fs_t timer_fs = {.name = "timerfd", .ops = &timer_ops};

int kernel_timerfd_create(int clockid, int flags) {
    if (clockid != MONOTONIC_CLOCK || flags != TFD_NONBLOCK) return ERR_INVAL;
    struct timer_counter* t = kmalloc(sizeof(*t));
    vfs_node_t* node = kmalloc(sizeof(*node));
    if (!t || !node) {
        if (t) kfree(t);
        if (node) kfree(node);
        return ERR_NOMEM;
    }
    kmemset(t, 0, sizeof(*t));
    spinlock_init(&t->lock, "timerfd");
    kmemset(node, 0, sizeof(*node));
    node->fs = &timer_fs;
    node->private_data = t;
    node->destructor = timer_destroy;
    node->dynamic = 1;
    node->refcount = 1;
    kstrncpy(node->name, "timerfd", VFS_MAX_NAME - 1);

    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock, &irq);
    vfs_fd_t* table = vfs_get_fd_table();
    for (int i = 3; i < VFS_MAX_FDS; ++i) {
        if (!table[i].used) {
            table[i] = (vfs_fd_t){.node=node, .flags=O_RDONLY | O_NONBLOCK, .used=1};
            spinlock_release(&vfs_global_lock, irq);
            return i;
        }
    }
    spinlock_release(&vfs_global_lock, irq);
    kfree(node);
    kfree(t);
    return ERR_NOMEM;
}

static int interval_ns(int64_t sec, int64_t nano, uint64_t* out) {
    if (sec < 0 || nano < 0 || nano >= (int64_t)NSEC ||
        (uint64_t)sec > (~0ULL >> 1) / NSEC - 1) return ERR_INVAL;
    *out = (uint64_t)sec * NSEC + (uint64_t)nano;
    return 0;
}

int kernel_timerfd_control(int fd, const timerfd_spec_t* value, timerfd_spec_t* old) {
    if (fd < 0 || fd >= VFS_MAX_FDS) return ERR_BADFD;
    uint64_t interval = 0, first = 0;
    if (value && (interval_ns(value->it_interval.tv_sec, value->it_interval.tv_nsec, &interval) ||
                  interval_ns(value->it_value.tv_sec, value->it_value.tv_nsec, &first)))
        return ERR_INVAL;
    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock, &irq);
    vfs_fd_t* f = &vfs_get_fd_table()[fd];
    vfs_node_t* node = f->used ? f->node : NULL;
    if (!node || node->fs != &timer_fs) {
        spinlock_release(&vfs_global_lock, irq);
        return ERR_BADFD;
    }
    __sync_fetch_and_add(&node->refcount, 1);
    spinlock_release(&vfs_global_lock, irq);

    struct timer_counter* t = node->private_data;
    spinlock_acquire(&t->lock, &irq);
    uint64_t now = hal_timer_get_ns();
    update(t, now);
    if (old) {
        uint64_t remain = t->deadline ? t->deadline - now : 0;
        old->it_value.tv_sec = remain / NSEC;
        old->it_value.tv_nsec = remain % NSEC;
        old->it_interval.tv_sec = t->interval / NSEC;
        old->it_interval.tv_nsec = t->interval % NSEC;
    }
    int ret = 0;
    if (value) {
        if (first > UMAX - now) ret = ERR_INVAL;
        else {
            t->deadline = first ? now + first : 0;
            t->interval = interval;
            t->pending = 0;
        }
    }
    spinlock_release(&t->lock, irq);
    if (__sync_fetch_and_sub(&node->refcount, 1) == 1) {
        timer_destroy(t);
        kfree(node);
    }
    return ret;
}
