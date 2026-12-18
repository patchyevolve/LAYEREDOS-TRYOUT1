#include "kernel.h"
#include "signalfd.h"
#include "fcntl.h"
#include "kmalloc.h"
#include "net.h"
#include "process.h"
#include "security.h"
#include "sync.h"
#include "vfs.h"

#define SIGNAL_RECORD_SIZE 128
#define ABI_SIGTERM 15
#define ABI_SIGCHLD 4
#define ABI_SIGUSR1 17

struct sigfd { uint64_t mask; };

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
    return p->pending_signals & p->blocked_signals & file->mask;
}

static int64_t signal_read(vfs_node_t* node, void* buf, uint64_t count, uint64_t offset) {
    (void)offset;
    process_t* p = current_thread ? current_thread->proc : NULL;
    if (!p || count < SIGNAL_RECORD_SIZE) return ERR_INVAL;
    cpu_flags_t irq;
    spinlock_acquire(&p->signal_lock, &irq);
    uint64_t queued = pending(p, node);
    if (!queued) {
        spinlock_release(&p->signal_lock, irq);
        return ERR_AGAIN;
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

static void destroy(void* data) { kfree(data); }
static vfs_file_ops_t ops = {.read = signal_read, .poll = signal_poll};
static vfs_fs_t fs = {.name = "signalfd", .ops = &ops};

int kernel_signalfd(uint64_t mask, int flags) {
    uint64_t internal = service_signal_mask(mask);
    if (flags != SFD_NONBLOCK || !internal || mask != service_signal_user_mask(internal))
        return ERR_INVAL;
    struct sigfd* file = kmalloc(sizeof(*file));
    vfs_node_t* node = kmalloc(sizeof(*node));
    if (!node || !file) {
        if (node) kfree(node);
        if (file) kfree(file);
        return ERR_NOMEM;
    }
    file->mask = internal;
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
            table[i] = (vfs_fd_t){.node=node, .flags=O_RDONLY | O_NONBLOCK, .used=1};
            spinlock_release(&vfs_global_lock, irq);
            return i;
        }
    }
    spinlock_release(&vfs_global_lock, irq);
    kfree(node);
    kfree(file);
    return ERR_NOMEM;
}
