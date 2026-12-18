#include "kernel.h"
#include "timerfd.h"
#include "epoll.h"
#include "fcntl.h"
#include "hal.h"
#include "kmalloc.h"
#include "net.h"
#include "sync.h"
#include "vfs.h"
#include "work.h"
#include "process.h"

#define NSEC (1000000000ULL)
#define UMAX (~0ULL)
#define MONOTONIC_CLOCK 1

struct timer_counter {
    struct timer_counter* next;
    uint64_t deadline,interval,pending,epoch;
    int linked,nonblock;
};

static spinlock_t timer_lock;
static struct timer_counter* timers;
static deferred_task_t timer_work;
static void timer_wake(void* ignored);

void timerfd_init(void) {
    spinlock_init(&timer_lock,"timerfd");
    deferred_task_init(&timer_work,timer_wake,NULL);
}

static void unschedule_locked(struct timer_counter* t) {
    if (!t->linked) return;
    struct timer_counter** entry=&timers;
    while (*entry!=t) entry=&(*entry)->next;
    *entry=t->next;
    t->next=NULL;
    t->linked=0;
}

static void schedule_locked(struct timer_counter* t) {
    if (!t->deadline || t->pending || t->linked) return;
    struct timer_counter** entry=&timers;
    while (*entry && sched_deadline_reached(t->deadline,(*entry)->deadline))
        entry=&(*entry)->next;
    t->next=*entry;
    *entry=t;
    t->linked=1;
}

static void schedule_work_locked(void) {
    if (timers) (void)deferred_task_schedule_at(&timer_work,timers->deadline);
    else deferred_task_cancel(&timer_work);
}

static void update(struct timer_counter* t, uint64_t now) {
    if (!t->deadline || now < t->deadline) return;
    if (!t->pending && ++t->epoch==0) ++t->epoch;
    uint64_t n = t->interval ? 1 + (now - t->deadline) / t->interval : 1;
    t->pending = n > UMAX - t->pending ? UMAX : t->pending + n;
    if (!t->interval || n > (UMAX - t->deadline) / t->interval)
        t->deadline = 0;
    else
        t->deadline += n * t->interval;
}

static void refresh_locked(struct timer_counter* t,uint64_t now) {
    if (t->deadline && sched_deadline_reached(now,t->deadline)) {
        unschedule_locked(t);
        update(t,now);
        epoll_signal_source(t);
        sched_wake_timed(t);
    }
}

static void timer_wake(void* unused) {
    (void)unused;
    cpu_flags_t flags;
    spinlock_acquire(&timer_lock,&flags);
    uint64_t now=hal_timer_get_ns();
    while (timers && sched_deadline_reached(now,timers->deadline))
        refresh_locked(timers,now);
    schedule_work_locked();
    spinlock_release(&timer_lock,flags);
}

static int64_t timer_read(vfs_node_t* node,void* buf,uint64_t count,uint64_t offset) {
    (void)offset;
    if (count<8) return ERR_INVAL;
    struct timer_counter* t=node->private_data;
    for (;;) {
        cpu_flags_t flags;
        spinlock_acquire(&timer_lock,&flags);
        uint64_t now=hal_timer_get_ns();
        refresh_locked(t,now);
        if (t->pending) {
            uint64_t value=t->pending;
            t->pending=0;
            schedule_locked(t);
            schedule_work_locked();
            spinlock_release(&timer_lock,flags);
            kmemcpy(buf,&value,8);
            return 8;
        }
        if (t->nonblock) {
            spinlock_release(&timer_lock,flags);
            return ERR_AGAIN;
        }
        process_t* self=current_thread?current_thread->proc:NULL;
        if (self && (__atomic_load_n(&self->pending_signals,__ATOMIC_RELAXED)&
                    ~__atomic_load_n(&self->blocked_signals,__ATOMIC_RELAXED))) {
            spinlock_release(&timer_lock,flags);
            return ERR_INTR;
        }
        uint64_t deadline=now+20000000ULL;
        if (t->deadline && sched_deadline_reached(deadline,t->deadline)) deadline=t->deadline;
        (void)sched_block_until_unlock(t,deadline,&timer_lock,flags);
    }
}

static int timer_poll(vfs_node_t* node,int events,int* revents) {
    struct timer_counter* t=node->private_data;
    cpu_flags_t flags;
    spinlock_acquire(&timer_lock,&flags);
    refresh_locked(t,hal_timer_get_ns());
    *revents=t->pending?events&POLLIN:0;
    spinlock_release(&timer_lock,flags);
    return 0;
}

static int timer_epochs(vfs_node_t* node,int events,int* revents,uint64_t epochs[VFS_POLL_EPOCHS]) {
    struct timer_counter* t=node->private_data;
    cpu_flags_t flags;
    spinlock_acquire(&timer_lock,&flags);
    refresh_locked(t,hal_timer_get_ns());
    *revents=t->pending?events&POLLIN:0;
    epochs[0]=t->epoch; epochs[1]=epochs[2]=0;
    spinlock_release(&timer_lock,flags);
    return 0;
}

static void timer_destroy(void* counter) {
    struct timer_counter* t=counter;
    cpu_flags_t flags;
    spinlock_acquire(&timer_lock,&flags);
    unschedule_locked(t);
    schedule_work_locked();
    spinlock_release(&timer_lock,flags);
    kfree(t);
}

static vfs_file_ops_t timer_ops={.read=timer_read,.poll=timer_poll,.poll_edge=timer_epochs,.poll_driven=1};
static vfs_fs_t timer_fs = {.name = "timerfd", .ops = &timer_ops};

int kernel_timerfd_create(int clockid, int flags) {
    if (clockid != MONOTONIC_CLOCK || (flags & ~TFD_NONBLOCK)) return ERR_INVAL;
    struct timer_counter* t = kmalloc(sizeof(*t));
    vfs_node_t* node = kmalloc(sizeof(*node));
    if (!t || !node) {
        if (t) kfree(t);
        if (node) kfree(node);
        return ERR_NOMEM;
    }
    kmemset(t, 0, sizeof(*t));
    t->nonblock=!!(flags&TFD_NONBLOCK);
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
            table[i] = (vfs_fd_t){.node=node, .flags=O_RDONLY | (flags&TFD_NONBLOCK?O_NONBLOCK:0), .used=1};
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
    spinlock_acquire(&timer_lock,&irq);
    uint64_t now = hal_timer_get_ns();
    refresh_locked(t,now);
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
            unschedule_locked(t);
            t->deadline = first ? now + first : 0;
            t->interval = interval;
            t->pending=0;
            schedule_locked(t);
            schedule_work_locked();
            sched_wake_timed(t);
        }
    }
    spinlock_release(&timer_lock,irq);
    vfs_put_node(node);
    return ret;
}
