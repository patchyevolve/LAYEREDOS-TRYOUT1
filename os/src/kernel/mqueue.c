#include "kernel.h"
#include "mqueue.h"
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

struct message {
    unsigned len, priority;
    uint8_t data[OP_MQ_MSG_MAX];
};
struct msg_queue {
    char name[MQ_NAME + 1];
    unsigned refs, linked, count, depth, msg_size;
    uint32_t owner, mode;
    unsigned waiting_readers;
    uint64_t notify_pid;
    struct mq_open_desc* notify_desc;
    struct message msg[OP_MQ_DEPTH_MAX];
};
struct mq_open_desc {
    struct msg_queue* queue;
    int nonblock;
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

static void queue_release(void* ptr) {
    struct mq_open_desc* desc = ptr;
    struct msg_queue* q = desc->queue;
    cpu_flags_t flags;
    spinlock_acquire(&mq_lock, &flags);
    if (q->notify_desc == desc) { q->notify_pid = 0; q->notify_desc = NULL; }
    --q->refs;
    spinlock_release(&mq_lock, flags);
    kfree(desc);
}

static int mq_poll(vfs_node_t* node, int events, int* revents) {
    struct mq_open_desc* desc = node->private_data;
    struct msg_queue* q = desc->queue;
    cpu_flags_t flags;
    spinlock_acquire(&mq_lock, &flags);
    *revents = ((q->count ? POLLIN : 0) | (q->count < q->depth ? POLLOUT : 0)) & events;
    spinlock_release(&mq_lock, flags);
    return 0;
}

static vfs_file_ops_t queue_ops = {.poll = mq_poll};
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
                    q->msg_size = attr ? (unsigned)attr->msgsize : OP_MQ_MSG_MAX;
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
        desc->nonblock = !!(flags & O_NONBLOCK);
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
    if (ret == 0) q->linked = 0;
    spinlock_release(&mq_lock, flags);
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

static int wait_retry(int nonblock, uint64_t start, uint64_t wait_ms) {
    if (nonblock) return ERR_AGAIN;
    process_t* self = current_thread ? current_thread->proc : NULL;
    if (self && (__atomic_load_n(&self->pending_signals, __ATOMIC_RELAXED) &
                 ~__atomic_load_n(&self->blocked_signals, __ATOMIC_RELAXED))) return ERR_INTR;
    if (wait_ms != (uint64_t)-1 && hal_timer_get_ns() - start >= wait_ms * 1000000ULL)
        return ERR_TIMEOUT;
    /* No held table or queue lock while allowing the peer to make progress. */
    thread_sleep(5);
    return 0;
}

int kernel_mq_send(int fd, const void* data, unsigned length, unsigned priority,
                   uint64_t wait_ms) {
    if (priority > 31) return ERR_INVAL;
    vfs_node_t* node = pin_queue(fd, 1);
    if (!node) return ERR_BADFD;
    struct mq_open_desc* desc = node->private_data;
    struct msg_queue* q = desc->queue;
    uint64_t start = hal_timer_get_ns();
    int ret;
    uint64_t notify = 0;
    for (;;) {
        cpu_flags_t flags;
        spinlock_acquire(&mq_lock, &flags);
        int nonblock = desc->nonblock;
        if (length > q->msg_size) ret = ERR_INVAL;
        else if (q->count == q->depth) ret = ERR_AGAIN;
        else {
            if (!q->count && !q->waiting_readers && q->notify_pid) {
                notify = q->notify_pid;
                q->notify_pid = 0;
                q->notify_desc = NULL;
            }
            struct message* m = &q->msg[q->count++];
            m->len = length;
            m->priority = priority;
            kmemcpy(m->data, data, length);
            ret = 0;
        }
        spinlock_release(&mq_lock, flags);
        if (ret != ERR_AGAIN || (ret = wait_retry(nonblock, start, wait_ms))) break;
    }
    if (notify) signal_send(notify, SIGUSR1);
    vfs_put_node(node);
    return ret;
}

int kernel_mq_receive(int fd, void* data, unsigned size, unsigned* priority,
                      uint64_t wait_ms) {
    vfs_node_t* node = pin_queue(fd, 0);
    if (!node) return ERR_BADFD;
    struct mq_open_desc* desc = node->private_data;
    struct msg_queue* q = desc->queue;
    uint64_t start = hal_timer_get_ns();
    int ret, waiting = 0;
    for (;;) {
        cpu_flags_t flags;
        spinlock_acquire(&mq_lock, &flags);
        int nonblock = desc->nonblock;
        if (size < q->msg_size) ret = ERR_INVAL;
        else if (!q->count) ret = ERR_AGAIN;
        else {
            unsigned best = 0;
            for (unsigned i = 1; i < q->count; ++i)
                if (q->msg[i].priority > q->msg[best].priority) best = i;
            struct message* m = &q->msg[best];
            ret = (int)m->len;
            *priority = m->priority;
            kmemcpy(data, m->data, m->len);
            for (unsigned i = best + 1; i < q->count; ++i)
                kmemcpy(&q->msg[i - 1], &q->msg[i], sizeof q->msg[i]);
            --q->count;
        }
        if (ret == ERR_AGAIN && !nonblock && !waiting) { ++q->waiting_readers; waiting = 1; }
        if (ret != ERR_AGAIN && waiting) { --q->waiting_readers; waiting = 0; }
        spinlock_release(&mq_lock, flags);
        if (ret != ERR_AGAIN || (ret = wait_retry(nonblock, start, wait_ms))) break;
    }
    if (waiting) {
        cpu_flags_t flags;
        spinlock_acquire(&mq_lock, &flags);
        --q->waiting_readers;
        spinlock_release(&mq_lock, flags);
    }
    vfs_put_node(node);
    return ret;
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
    if (change) desc->nonblock = !!(change->flags & O_NONBLOCK);
    spinlock_release(&mq_lock, flags);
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
