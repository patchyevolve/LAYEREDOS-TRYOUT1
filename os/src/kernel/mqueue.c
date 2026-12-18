#include "kernel.h"
#include "mqueue.h"
#include "epoll.h"
#include "fcntl.h"
#include "hal.h"
#include "kmalloc.h"
#include "net.h"
#include "process.h"
#include "sched.h"
#include "sync.h"
#include "vfs.h"

#define MQ_COUNT 16
#define MQ_NAME 32
#define ABI_SIGUSR1 17
#define MQ_PRIORITIES 32
#define MQ_DEFAULT_MSG_SIZE 256U

struct message {
    struct message* next;
    unsigned len,priority;
    uint8_t data[];
};
struct msg_queue {
    char name[MQ_NAME + 1];
    unsigned refs, linked, count, depth, msg_size;
    uint32_t owner, mode;
    unsigned waiting_readers;
    uint64_t notify_pid;
    struct mq_open_desc* notify_desc;
    struct message* head[MQ_PRIORITIES];
    struct message* tail[MQ_PRIORITIES];
    uint32_t ready_priorities;
    unsigned read_key,write_key;
};
struct mq_open_desc {
    struct msg_queue* queue;
    int nonblock,access;
};
static struct msg_queue queues[MQ_COUNT];
static spinlock_t mq_lock;

void kernel_mq_init(void) { spinlock_init(&mq_lock, "mqueue"); }

static int valid_name(const char* name) {
    if (name[0] != '/' || !name[1]) return 0;
    for (unsigned i = 1; name[i]; ++i) {
        unsigned char c = name[i];
        if (i >= MQ_NAME || !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                             c == '-' || c == '_')) return 0;
    }
    return 1;
}

static struct msg_queue* lookup(const char* name) {
    for (unsigned i = 0; i < MQ_COUNT; ++i)
        if (queues[i].linked && !kstrcmp(queues[i].name, name)) return &queues[i];
    return NULL;
}

/* Neither open descriptions nor a namespace name may disappear while a
 * waiter pins the queue. Detached messages are freed outside the lock. */
static struct message* retire_locked(struct msg_queue* q) {
    if (q->linked || q->refs) return NULL;
    struct message* list=NULL;
    for (unsigned p=0;p<MQ_PRIORITIES;p++) {
        if (q->head[p]) {
            q->tail[p]->next=list;
            list=q->head[p];
        }
        q->head[p]=q->tail[p]=NULL;
    }
    q->count=0;
    q->ready_priorities=0;
    return list;
}

static void release_messages(struct message* m) {
    while (m) {
        struct message* next=m->next;
        kfree(m);
        m=next;
    }
}

static void queue_release(void* ptr) {
    struct mq_open_desc* desc = ptr;
    struct msg_queue* q = desc->queue;
    cpu_flags_t flags;
    spinlock_acquire(&mq_lock, &flags);
    if (q->notify_desc == desc) { q->notify_pid = 0; q->notify_desc = NULL; }
    --q->refs;
    struct message* retired=retire_locked(q);
    spinlock_release(&mq_lock,flags);
    release_messages(retired);
    kfree(desc);
}

static int mq_poll(vfs_node_t* node, int events, int* revents) {
    struct mq_open_desc* desc = node->private_data;
    struct msg_queue* q = desc->queue;
    cpu_flags_t flags;
    spinlock_acquire(&mq_lock, &flags);
    int ready=(desc->access!=O_WRONLY && q->count?POLLIN:0)|
              (desc->access!=O_RDONLY && q->count<q->depth?POLLOUT:0);
    *revents=ready&events;
    spinlock_release(&mq_lock, flags);
    return 0;
}

static const void* queue_poll_source(vfs_node_t* node) {
    const struct mq_open_desc* desc=node->private_data;
    return desc->queue;
}
static vfs_file_ops_t queue_ops={.poll=mq_poll,.poll_identity=queue_poll_source};
static vfs_fs_t queue_fs = {.name = "mqueue", .ops = &queue_ops};

static int add_descriptor(vfs_node_t* node, int mode) {
    cpu_flags_t flags;
    spinlock_acquire(&vfs_global_lock, &flags);
    vfs_fd_t* table = vfs_get_fd_table();
    for (int i = 3; i < VFS_MAX_FDS; ++i) {
        if (!table[i].used) {
            table[i] = (vfs_fd_t){.node=node, .flags=mode, .used=1};
            spinlock_release(&vfs_global_lock, flags);
            return i;
        }
    }
    spinlock_release(&vfs_global_lock, flags);
    return ERR_NOMEM;
}

int kernel_mq_open(const char* name, int flags, uint32_t mode, const mq_params_t* attr) {
    process_t* self = current_thread ? current_thread->proc : NULL;
    if (!self) return ERR_PERM;
    int access = flags & 3;
    if (!valid_name(name) ||
        (flags & ~(O_CREAT | O_EXCL | O_NONBLOCK | 3)) || access == 3)
        return ERR_INVAL;

    vfs_node_t* node = kmalloc(sizeof(*node));
    if (!node) return ERR_NOMEM;
    struct mq_open_desc* desc = kmalloc(sizeof(*desc));
    if (!desc) { kfree(node); return ERR_NOMEM; }
    kmemset(node, 0, sizeof(*node));
    node->fs = &queue_fs;
    node->refcount = 1;
    node->dynamic = 1;
    node->destructor = queue_release;
    kstrncpy(node->name, name, VFS_MAX_NAME - 1);
    int result = ERR_NOENT, created = 0;
    cpu_flags_t irq;
    spinlock_acquire(&mq_lock, &irq);
    struct msg_queue* q = lookup(name);
    if (q && (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
        result = ERR_EXIST;
        q = NULL;
    } else if (!q && (flags & O_CREAT)) {
        if (attr && (attr->maxmsg < 1 || attr->maxmsg > OP_MQ_DEPTH_MAX ||
                     attr->msgsize < 1 || attr->msgsize > OP_MQ_MSG_MAX)) {
            result = ERR_INVAL;
        } else {
            result = ERR_NOSPACE;
            for (unsigned i = 0; i < MQ_COUNT; ++i) {
                if (!queues[i].linked && !queues[i].refs) {
                    q = &queues[i];
                    q->count = q->waiting_readers = 0;
                    q->notify_pid = 0;
                    q->notify_desc = NULL;
                    q->linked = 1;
                    q->owner = self->euid;
                    q->mode = mode & 0600;
                    q->depth = attr ? (unsigned)attr->maxmsg : 8;
                    q->msg_size=attr?(unsigned)attr->msgsize:MQ_DEFAULT_MSG_SIZE;
                    q->ready_priorities=0;
                    kstrncpy(q->name, name, MQ_NAME);
                    q->name[MQ_NAME] = 0;
                    created = 1;
                    break;
                }
            }
        }
    }
    if (q && !created && self->euid &&
        (self->euid != q->owner || (access != O_WRONLY && !(q->mode & 0400)) ||
         (access != O_RDONLY && !(q->mode & 0200)))) {
        result = ERR_PERM;
        q = NULL;
    }
    if (q) {
        desc->queue = q;
        desc->nonblock=!!(flags&O_NONBLOCK);
        desc->access=access;
        node->private_data = desc;
        q->refs++;
        result = add_descriptor(node, access);
        if (result < 0) {
            q->refs--;
            if (created) q->linked = 0;
        }
    }
    spinlock_release(&mq_lock, irq);
    if (result < 0) { kfree(desc); kfree(node); }
    return result;
}

int kernel_mq_unlink(const char* name) {
    process_t* self = current_thread ? current_thread->proc : NULL;
    if (!self) return ERR_PERM;
    if (!valid_name(name)) return ERR_INVAL;
    cpu_flags_t flags;
    spinlock_acquire(&mq_lock, &flags);
    struct msg_queue* q = lookup(name);
    int ret = !q ? ERR_NOENT : self->euid && self->euid != q->owner ? ERR_PERM : 0;
    struct message* retired=NULL;
    if (!ret) {
        q->linked=0;
        retired=retire_locked(q);
    }
    spinlock_release(&mq_lock,flags);
    release_messages(retired);
    return ret;
}

static vfs_node_t* pin_queue(int fd, int write) {
    if (fd < 0 || fd >= VFS_MAX_FDS) return NULL;
    cpu_flags_t flags;
    spinlock_acquire(&vfs_global_lock, &flags);
    vfs_fd_t* f = &vfs_get_fd_table()[fd];
    vfs_node_t* node = f->used ? f->node : NULL;
    if (!node || node->fs != &queue_fs ||
        (write >= 0 && (f->flags & 3) == (write ? O_RDONLY : O_WRONLY))) node = NULL;
    if (node) __sync_fetch_and_add(&node->refcount, 1);
    spinlock_release(&vfs_global_lock, flags);
    return node;
}

/* Peers wake this exact wait site after releasing mq_lock. A bounded
 * signal check also covers processes without a signal-interruptible wait. */
static int wait_queue_locked(const struct mq_open_desc* desc,const void* key,
                             uint64_t start,uint64_t wait_ms,cpu_flags_t flags) {
    if (desc->nonblock) { spinlock_release(&mq_lock,flags); return ERR_AGAIN; }
    process_t* self=current_thread?current_thread->proc:NULL;
    if (self && (__atomic_load_n(&self->pending_signals,__ATOMIC_RELAXED) &
                 ~__atomic_load_n(&self->blocked_signals,__ATOMIC_RELAXED))) {
        spinlock_release(&mq_lock,flags);
        return ERR_INTR;
    }
    uint64_t now=hal_timer_get_ns(),deadline=now+20000000ULL;
    int final_deadline=0;
    if (wait_ms!=(uint64_t)-1) {
        uint64_t end=start+wait_ms*1000000ULL;
        if (sched_deadline_reached(now,end)) {
            spinlock_release(&mq_lock,flags);
            return ERR_TIMEOUT;
        }
        if (sched_deadline_reached(deadline,end)) {
            deadline=end;
            final_deadline=1;
        }
    }
    int ret=sched_block_until_unlock(key,deadline,&mq_lock,flags);
    /* A late peer cannot convert the expiry of a real deadline into
     * success. Only the periodic signal-liveness check may retry. */
    return ret==ERR_TIMEOUT&&!final_deadline?0:ret;
}

int kernel_mq_send(int fd,const void* data,unsigned length,unsigned priority,uint64_t wait_ms) {
    if (priority>=MQ_PRIORITIES || length>OP_MQ_MSG_MAX) return ERR_INVAL;
    vfs_node_t* node=pin_queue(fd,1);
    if (!node) return ERR_BADFD;
    struct mq_open_desc* desc=node->private_data;
    struct msg_queue* q=desc->queue;
    struct message* pending=NULL;
    uint64_t start=hal_timer_get_ns(),notify=0;
    int result=0;
    for (;;) {
        cpu_flags_t flags;
        spinlock_acquire(&mq_lock,&flags);
        if (length>q->msg_size) {
            spinlock_release(&mq_lock,flags);
            result=ERR_INVAL;
            break;
        }
        if (q->count==q->depth) {
            result=wait_queue_locked(desc,&q->write_key,start,wait_ms,flags);
            if (result) break;
            continue;
        }
        if (!pending) {
            spinlock_release(&mq_lock,flags);
            pending=kmalloc(sizeof *pending+length);
            if (!pending) { result=ERR_NOMEM; break; }
            pending->next=NULL;
            pending->len=length;
            pending->priority=priority;
            if (length) kmemcpy(pending->data,data,length);
            continue;
        }
        if (!q->count && !q->waiting_readers && q->notify_pid) {
            notify=q->notify_pid;
            q->notify_pid=0;
            q->notify_desc=NULL;
        }
        if (q->tail[priority]) q->tail[priority]->next=pending;
        else q->head[priority]=pending;
        q->tail[priority]=pending;
        q->ready_priorities|=1U<<priority;
        q->count++;
        pending=NULL;
        spinlock_release(&mq_lock,flags);
        epoll_signal_source(q);
        sched_wake_timed(&q->read_key);
        break;
    }
    if (pending) kfree(pending);
    if (notify) signal_send(notify,SIGUSR1);
    vfs_put_node(node);
    return result;
}

int kernel_mq_receive(int fd,void* data,unsigned size,unsigned* priority,uint64_t wait_ms) {
    vfs_node_t* node=pin_queue(fd,0);
    if (!node) return ERR_BADFD;
    struct mq_open_desc* desc=node->private_data;
    struct msg_queue* q=desc->queue;
    uint64_t start=hal_timer_get_ns();
    int result=0,waiting=0;
    for (;;) {
        cpu_flags_t flags;
        spinlock_acquire(&mq_lock,&flags);
        if (size<q->msg_size) {
            spinlock_release(&mq_lock,flags);
            result=ERR_INVAL;
            break;
        }
        if (!q->count) {
            if (!waiting && !desc->nonblock) { ++q->waiting_readers; waiting=1; }
            result=wait_queue_locked(desc,&q->read_key,start,wait_ms,flags);
            if (result) break;
            continue;
        }
        if (waiting) { --q->waiting_readers; waiting=0; }
        unsigned best=31U-__builtin_clz(q->ready_priorities);
        struct message* m=q->head[best];
        q->head[best]=m->next;
        if (!q->head[best]) {
            q->tail[best]=NULL;
            q->ready_priorities&=~(1U<<best);
        }
        q->count--;
        spinlock_release(&mq_lock,flags);
        epoll_signal_source(q);
        sched_wake_timed(&q->write_key);
        result=(int)m->len;
        *priority=m->priority;
        if (m->len) kmemcpy(data,m->data,m->len);
        kfree(m);
        break;
    }
    if (waiting) {
        cpu_flags_t flags;
        spinlock_acquire(&mq_lock,&flags);
        --q->waiting_readers;
        spinlock_release(&mq_lock,flags);
    }
    vfs_put_node(node);
    return result;
}

int kernel_mq_attr(int fd, const mq_params_t* change, mq_params_t* old) {
    if (change && (change->flags != 0 && change->flags != O_NONBLOCK)) return ERR_INVAL;
    vfs_node_t* node = pin_queue(fd, -1);
    if (!node) return ERR_BADFD;
    struct mq_open_desc* desc = node->private_data;
    struct msg_queue* q = desc->queue;
    cpu_flags_t flags;
    spinlock_acquire(&mq_lock, &flags);
    *old = (mq_params_t){desc->nonblock ? O_NONBLOCK : 0, q->depth, q->msg_size, q->count};
    int changed=change && desc->nonblock!=!!(change->flags&O_NONBLOCK);
    if (change) desc->nonblock=!!(change->flags&O_NONBLOCK);
    spinlock_release(&mq_lock,flags);
    if (changed) {
        sched_wake_timed(&q->read_key);
        sched_wake_timed(&q->write_key);
    }
    vfs_put_node(node);
    return 0;
}

int kernel_mq_notify(int fd, int user_signal) {
    process_t* self = current_thread ? current_thread->proc : NULL;
    if (!self) return ERR_PERM;
    if (user_signal && (user_signal != ABI_SIGUSR1 ||
        !(__atomic_load_n(&self->blocked_signals, __ATOMIC_RELAXED) & (1ULL << SIGUSR1))))
        return ERR_INVAL;
    vfs_node_t* node = pin_queue(fd, -1);
    if (!node) return ERR_BADFD;
    struct mq_open_desc* desc = node->private_data;
    struct msg_queue* q = desc->queue;
    cpu_flags_t flags;
    spinlock_acquire(&mq_lock, &flags);
    int ret = 0;
    if (user_signal && q->notify_pid) {
        ret = ERR_BUSY;
    } else if (user_signal) {
        q->notify_pid = self->pid;
        q->notify_desc = desc;
    } else if (q->notify_pid == self->pid) {
        q->notify_pid = 0;
        q->notify_desc = NULL;
    }
    spinlock_release(&mq_lock, flags);
    vfs_put_node(node);
    return ret;
}

void kernel_mq_process_exit(uint64_t pid) {
    cpu_flags_t flags;
    spinlock_acquire(&mq_lock, &flags);
    for (unsigned i = 0; i < MQ_COUNT; ++i) {
        if (queues[i].notify_pid == pid) {
            queues[i].notify_pid = 0;
            queues[i].notify_desc = NULL;
        }
    }
    spinlock_release(&mq_lock, flags);
}
