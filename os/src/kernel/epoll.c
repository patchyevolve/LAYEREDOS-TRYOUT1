#include "kernel.h"
#include "epoll.h"
#include "vfs.h"
#include "sched.h"
#include "net.h"
#include "kmalloc.h"
#include "process.h"
#include "hal.h"


typedef struct epoll_instance epoll_instance_t;
typedef struct epoll_item {
    int fd;
    uint64_t cookie;
    uint32_t events;
    uint64_t data;
    int enabled;
    uint64_t seen[VFS_POLL_EPOCHS];
    const void* source;
    struct epoll_item** prev;
    struct epoll_item* next;
    epoll_instance_t* owner;
    uint64_t bit;
} epoll_item_t;

struct epoll_instance {
    spinlock_t lock;                 /* interest and observed epochs */
    epoll_item_t items[MAX_EPOLL_ITEMS];
    uint64_t used, fallback;
    uint64_t pending, sequence;      /* protected by source_lock */
    unsigned next_scan;
#ifdef KERNEL_SELF_TEST
    uint64_t test_polls;
#endif
};

_Static_assert(MAX_EPOLL_ITEMS==64,"one bit per interest slot");
#define SOURCE_BUCKETS 128
static epoll_instance_t epoll_instances[MAX_EPOLL_INSTANCES];
static int epoll_used[MAX_EPOLL_INSTANCES];
static spinlock_t epoll_slots_lock;
static spinlock_t source_lock;
static epoll_item_t* sources[SOURCE_BUCKETS];
static int initialized;

static unsigned source_bucket(const void* ptr) {
    uintptr_t key=(uintptr_t)ptr;
    return ((key>>4)^(key>>13)^(key>>23))&(SOURCE_BUCKETS-1);
}

static void source_detach_locked(epoll_item_t* item) {
    if (!item->prev) return;
    *item->prev=item->next;
    if (item->next) item->next->prev=item->prev;
    item->prev=NULL;
    item->next=NULL;
}

static void source_refresh_locked(epoll_instance_t* ep,uint64_t bits) {
    ep->pending|=bits;
    ep->sequence++;
    sched_wake_timed(ep);
}

/* No object lookup or callback: producer may hold its own object lock.
 * A registration does not hold the object alive. An expired source key
 * can cause only a harmless wake; actual poll still validates its cookie. */
void epoll_signal_source(const void* key) {
    if (!key || !__atomic_load_n(&initialized,__ATOMIC_ACQUIRE)) return;
    cpu_flags_t flags;
    spinlock_acquire(&source_lock,&flags);
    for (epoll_item_t* item=sources[source_bucket(key)];item;item=item->next)
        if (item->source==key) source_refresh_locked(item->owner,item->bit);
    spinlock_release(&source_lock,flags);
}

static void epoll_release(void* private_data) {
    epoll_instance_t* ep=private_data;
    cpu_flags_t flags;
    spinlock_acquire(&source_lock,&flags);
    for (uint64_t bits=ep->used;bits;bits&=bits-1)
        source_detach_locked(&ep->items[__builtin_ctzll(bits)]);
    spinlock_release(&source_lock,flags);
    spinlock_acquire(&epoll_slots_lock,&flags);
    epoll_used[ep-epoll_instances]=0;
    spinlock_release(&epoll_slots_lock,flags);
}

/* VFS file ops for epoll fds */
static int epoll_vfs_open(vfs_node_t* node) {
    (void)node;
    return 0;
}

static int64_t epoll_vfs_read(vfs_node_t* node, void* buf, uint64_t count, uint64_t offset) {
    (void)node; (void)buf; (void)count; (void)offset;
    return -1;
}

static int64_t epoll_vfs_write(vfs_node_t* node, const void* buf, uint64_t count, uint64_t offset) {
    (void)node; (void)buf; (void)count; (void)offset;
    return -1;
}

static vfs_file_ops_t epoll_vfs_ops = {
    .open  = epoll_vfs_open,
    .read  = epoll_vfs_read,
    .write = epoll_vfs_write,
};

static vfs_fs_t epoll_fs = {
    .name = "epoll",
    .ops  = &epoll_vfs_ops,
};

void epoll_init(void) {
    spinlock_init(&epoll_slots_lock, "epoll_slots");
    spinlock_init(&source_lock,"epoll source watches");
    kmemset(epoll_instances, 0, sizeof(epoll_instances));
    kmemset(epoll_used, 0, sizeof(epoll_used));
    __atomic_store_n(&initialized,1,__ATOMIC_RELEASE);
    kprintf("[EPOLL] epoll subsystem initialized\n");
}

/* Pin the instance across a ctl or wait, including sleeping waits.
 * Dropping the last fd cannot recycle an instance under a live caller. */
static vfs_node_t* epoll_hold(int fd) {
    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock, &irq);
    vfs_fd_t* table = vfs_get_fd_table();
    vfs_node_t* node = (fd >= 0 && fd < VFS_MAX_FDS && table[fd].used) ? table[fd].node : NULL;
    if (node && node->fs == &epoll_fs) __sync_fetch_and_add(&node->refcount, 1);
    else node = NULL;
    spinlock_release(&vfs_global_lock, irq);
    return node;
}

int do_epoll_create1(int flags) {
    if (flags & ~EPOLL_CLOEXEC) return ERR_INVAL;

    int idx = -1;
    cpu_flags_t flags_irq;
    spinlock_acquire(&epoll_slots_lock, &flags_irq);
    for (int i = 0; i < MAX_EPOLL_INSTANCES; i++) {
        if (!epoll_used[i]) { idx = i; epoll_used[i] = 1; break; }
    }
    spinlock_release(&epoll_slots_lock, flags_irq);
    if (idx < 0) return ERR_NOMEM;
    epoll_instance_t* ep = &epoll_instances[idx];
    kmemset(ep, 0, sizeof(epoll_instance_t));
    spinlock_init(&ep->lock, "epoll_lock");


    vfs_node_t* node = (vfs_node_t*)kmalloc(sizeof(vfs_node_t));
    if (!node) {
        epoll_release(ep);
        return ERR_NOMEM;
    }
    kmemset(node, 0, sizeof(vfs_node_t));
    kstrncpy(node->name, "epoll", VFS_MAX_NAME - 1);
    node->fs = &epoll_fs;
    node->private_data = ep;
    node->dynamic = 1;
    node->destructor = epoll_release;

    vfs_fd_t* ft = vfs_get_fd_table();
    int fd = -1;
    cpu_flags_t _sf;
    spinlock_acquire(&vfs_global_lock, &_sf);
    for (int i = 3; i < VFS_MAX_FDS; i++) {
        if (!ft[i].used) {
            ft[i].node = node;
            ft[i].offset = 0;
            ft[i].flags = 0;
            ft[i].fd_flags = (flags & EPOLL_CLOEXEC) ? VFS_FD_CLOEXEC : 0;
            ft[i].used = 1;
            __sync_fetch_and_add(&node->refcount, 1);
            fd = i;
            break;
        }
    }
    spinlock_release(&vfs_global_lock, _sf);

    if (fd < 0) {
        kfree(node);
        epoll_release(ep);
        return ERR_NOMEM;
    }

    return fd;
}

int do_epoll_ctl(int epfd,int op,int fd,const epoll_event_t* event) {
    if (epfd == fd && op != EPOLL_CTL_DEL)
        return ERR_INVAL;

    vfs_node_t* instance = epoll_hold(epfd);
    if (!instance) return ERR_BADFD;
    epoll_instance_t* ep = instance->private_data;
    uint64_t cookie=vfs_poll_cookie(fd,instance);
    if (!cookie) { vfs_put_node(instance); return ERR_BADFD; }

    epoll_event_t ev={0};
    if (op == EPOLL_CTL_ADD || op == EPOLL_CTL_MOD) {
        if (!event) { vfs_put_node(instance); return ERR_FAULT; }
        ev=*event;
        if (ev.events & ~(EPOLLIN | EPOLLOUT | EPOLLERR | EPOLLHUP | EPOLLET | EPOLLONESHOT)) {
            vfs_put_node(instance);
            return ERR_INVAL;
        }
        if (ev.events & EPOLLET) {
            int result;
            uint64_t epochs[VFS_POLL_EPOCHS];
            int check=vfs_poll_expected(fd,cookie,0,&result,epochs);
            if (check < 0) { vfs_put_node(instance); return check; }
        }
    }

    const void* source=vfs_poll_source(fd,cookie);
    int ret=0;
    cpu_flags_t usage,notify;
    spinlock_acquire(&ep->lock,&usage);

    int idx=-1;
    /* Control operations are infrequent and may reclaim stale registrations.
     * The steady-state wait path only visits dirty or compatibility entries. */
    for (uint64_t bits=ep->used;bits;bits&=bits-1) {
        unsigned i=__builtin_ctzll(bits);
        uint64_t bit=1ULL<<i;
        epoll_item_t* item=&ep->items[i];
        if (!vfs_poll_matches(item->fd,item->cookie)) {
            spinlock_acquire(&source_lock,&notify);
            source_detach_locked(item);
            ep->pending&=~bit;
            spinlock_release(&source_lock,notify);
            ep->used&=~bit;
            ep->fallback&=~bit;
        } else if (item->fd==fd && item->cookie==cookie) idx=(int)i;
    }
    if (op==EPOLL_CTL_ADD) {
        if (idx>=0) { ret=ERR_EXIST; goto done; }
        if (!~ep->used) { ret=ERR_NOSPACE; goto done; }
        idx=__builtin_ctzll(~ep->used);
    } else if (op==EPOLL_CTL_MOD || op==EPOLL_CTL_DEL) {
        if (idx<0) { ret=ERR_NOENT; goto done; }
    } else {
        ret=ERR_INVAL;
        goto done;
    }
    const uint64_t bit=1ULL<<idx;
    epoll_item_t* item=&ep->items[idx];
    spinlock_acquire(&source_lock,&notify);
    if (ep->used&bit) source_detach_locked(item);
    ep->pending&=~bit;
    if (op==EPOLL_CTL_DEL) {
        ep->used&=~bit;
        ep->fallback&=~bit;
        source_refresh_locked(ep,0);
    } else {
        *item=(epoll_item_t){.fd=fd,.cookie=cookie,.events=ev.events,.data=ev.data,
                            .enabled=1,.source=source,.owner=ep,.bit=bit};
        ep->used|=bit;
        if (source) {
            unsigned bucket=source_bucket(source);
            item->prev=&sources[bucket];
            item->next=sources[bucket];
            if (item->next) item->next->prev=&item->next;
            sources[bucket]=item;
            ep->fallback&=~bit;
        } else ep->fallback|=bit;
        source_refresh_locked(ep,bit); /* include readiness already present */
    }
    spinlock_release(&source_lock,notify);
done:
    spinlock_release(&ep->lock,usage);
    vfs_put_node(instance);
    return ret;
}

static unsigned next_event_slot(uint64_t bits,unsigned start) {
    uint64_t upper=bits&(~0ULL<<start);
    return __builtin_ctzll(upper?upper:bits);
}

static int wait_ready(epoll_instance_t* ep,epoll_event_t* events,int maxevents,int timeout) {
    if (maxevents>MAX_EPOLL_ITEMS) maxevents=MAX_EPOLL_ITEMS;
    uint64_t deadline=hal_timer_get_ns()+(timeout>0?(uint64_t)timeout*1000000ULL:0);
    for (;;) {
        int ready=0;
        cpu_flags_t usage,notify;
        spinlock_acquire(&ep->lock,&usage);
        spinlock_acquire(&source_lock,&notify);
        uint64_t seq=ep->sequence;
        uint64_t candidates=(ep->pending|ep->fallback)&ep->used;
        spinlock_release(&source_lock,notify);
        int has_fallback=!!ep->fallback;

        while (candidates && ready<maxevents) {
            unsigned i=next_event_slot(candidates,ep->next_scan);
            uint64_t bit=1ULL<<i;
            candidates&=~bit;
            epoll_item_t* item=&ep->items[i];
            spinlock_acquire(&source_lock,&notify);
            ep->pending&=~bit;
            spinlock_release(&source_lock,notify);
            if (!item->enabled) continue;
            int interest=(int)(item->events&(EPOLLIN|EPOLLOUT))|EPOLLERR|EPOLLHUP;
            int observed=0,edge=!!(item->events&EPOLLET);
            uint64_t epochs[VFS_POLL_EPOCHS];
#ifdef KERNEL_SELF_TEST
            ep->test_polls++;
#endif
            int rc=vfs_poll_expected(item->fd,item->cookie,interest,&observed,edge?epochs:NULL);
            if (rc<0) continue;
            uint32_t flags=(uint32_t)(observed&interest);
            if (edge) {
                const uint32_t masks[VFS_POLL_EPOCHS]={EPOLLIN,EPOLLOUT,EPOLLHUP|EPOLLERR};
                for (int k=0;k<VFS_POLL_EPOCHS;k++) {
                    if (!(flags&masks[k])) continue;
                    if (item->seen[k]==epochs[k]) flags&=~masks[k];
                    else item->seen[k]=epochs[k];
                }
            }
            if (!flags) continue;
            if (item->events&EPOLLONESHOT) {
                item->enabled=0;
                ep->fallback&=~bit;
                spinlock_acquire(&source_lock,&notify);
                source_detach_locked(item);
                ep->pending&=~bit;
                spinlock_release(&source_lock,notify);
            } else if (!edge && item->source) {
                spinlock_acquire(&source_lock,&notify);
                source_refresh_locked(ep,bit);
                spinlock_release(&source_lock,notify);
            }
            kmemset(&events[ready],0,sizeof events[ready]);
            events[ready].events=flags;
            events[ready++].data=item->data;
            ep->next_scan=(i+1)&63;
        }
        spinlock_release(&ep->lock,usage);
        if (ready) return ready;
        if (!timeout) return 0;

        uint64_t now=hal_timer_get_ns();
        if (timeout>0 && sched_deadline_reached(now,deadline)) return 0;
        process_t* self=current_thread?current_thread->proc:NULL;
        if (self && (__atomic_load_n(&self->pending_signals,__ATOMIC_RELAXED)&
                     ~__atomic_load_n(&self->blocked_signals,__ATOMIC_RELAXED))) return ERR_INTR;
        /* Driven sources skip fd polling even when an interruptible wait
         * periodically rechecks signals. Compatibility sources still scan. */
        uint64_t wake=now+(has_fallback?10000000ULL:50000000ULL);
        if (timeout>0 && sched_deadline_reached(wake,deadline)) wake=deadline;
        spinlock_acquire(&source_lock,&notify);
        if (seq!=ep->sequence || ep->pending) {
            spinlock_release(&source_lock,notify);
            continue;
        }
        (void)sched_block_until_unlock(ep,wake,&source_lock,notify);
    }
}

/* Syscall entry points */
int do_epoll_wait(int epfd,epoll_event_t* events,int maxevents,int timeout) {
    if (maxevents<=0 || !events) return ERR_INVAL;
    vfs_node_t* instance = epoll_hold(epfd);
    if (!instance) return ERR_BADFD;
    int result = wait_ready(instance->private_data,events,maxevents,timeout);
    vfs_put_node(instance);
    return result;
}

#ifdef KERNEL_SELF_TEST
uint64_t epoll_test_poll_count(int epfd) {
    vfs_node_t* instance=epoll_hold(epfd);
    if (!instance) return ~0ULL;
    epoll_instance_t* ep=instance->private_data;
    cpu_flags_t flags;
    spinlock_acquire(&ep->lock,&flags);
    uint64_t count=ep->test_polls;
    spinlock_release(&ep->lock,flags);
    vfs_put_node(instance);
    return count;
}
#endif

uint64_t sys_epoll_create1(int_frame_t* frame) {
    int flags = (int)frame->rdi;
    return (uint64_t)(int64_t)do_epoll_create1(flags);
}

uint64_t sys_epoll_ctl(int_frame_t* frame) {
    int epfd = (int)frame->rdi;
    int op = (int)frame->rsi;
    int fd = (int)frame->rdx;
    if (op!=EPOLL_CTL_ADD && op!=EPOLL_CTL_MOD)
        return (uint64_t)(int64_t)do_epoll_ctl(epfd,op,fd,NULL);
    epoll_event_t ev;
    if (copy_from_user(&ev,(const void*)frame->r10,sizeof ev))
        return (uint64_t)(int64_t)ERR_FAULT;
    return (uint64_t)(int64_t)do_epoll_ctl(epfd,op,fd,&ev);
}

uint64_t sys_epoll_wait(int_frame_t* frame) {
    int epfd = (int)frame->rdi;
    epoll_event_t* events = (epoll_event_t*)frame->rsi;
    int maxevents = (int)frame->rdx;
    int timeout = (int)frame->r10;
    if (maxevents<=0) return (uint64_t)(int64_t)ERR_INVAL;
    if (maxevents>MAX_EPOLL_ITEMS) maxevents=MAX_EPOLL_ITEMS;
    if (check_user_write(events,(size_t)maxevents*sizeof *events))
        return (uint64_t)(int64_t)ERR_FAULT;
    epoll_event_t ready[MAX_EPOLL_ITEMS];
    int n=do_epoll_wait(epfd,ready,maxevents,timeout);
    if (n>0 && copy_to_user(events,ready,(size_t)n*sizeof *ready))
        return (uint64_t)(int64_t)ERR_FAULT;
    return (uint64_t)(int64_t)n;
}
