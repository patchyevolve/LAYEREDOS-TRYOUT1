#include "kernel.h"
#include "shm.h"
#include "pmm.h"
#include "kmalloc.h"
#include "vfs.h"
#include "fcntl.h"
#include "errno.h"
#include "process.h"
#include "sched.h"
#include "vma.h"
#include <sys/shm.h>
#include "vfs.h"

static shm_object_t shm_objs[SHM_MAX_OBJS];
static spinlock_t   shm_global_lock;
static unsigned next_sys_id;

void shm_init(void) {
    spinlock_init(&shm_global_lock, "shm-global");
    kprintf("[SHM] shared memory initialized (%d objects max)\n", SHM_MAX_OBJS);
}

static shm_object_t* shm_find(const char* name) {
    for (int i = 0; i < SHM_MAX_OBJS; i++) {
        if (shm_objs[i].used && !shm_objs[i].deleted && !shm_objs[i].sys_id && kstrcmp(shm_objs[i].name, name) == 0)
            return &shm_objs[i];
    }
    return NULL;
}

static int shm_alloc_slot(const char* name) {
    for (int i = 0; i < SHM_MAX_OBJS; i++) {
        if (!shm_objs[i].used) {
            shm_objs[i].used = 1;
            kstrncpy(shm_objs[i].name, name, SHM_NAME_MAX - 1);
            shm_objs[i].name[SHM_NAME_MAX - 1] = 0;
            shm_objs[i].size = 0;
            shm_objs[i].pages = NULL;
            shm_objs[i].refcount = 0;
            shm_objs[i].deleted = 0;
            shm_objs[i].mapped = 0;
            shm_objs[i].sys_id = shm_objs[i].sys_key = 0;
            spinlock_init(&shm_objs[i].lock, "shm-obj");
            return i;
        }
    }
    return -1;
}

static int shm_vfs_open(vfs_node_t* node) {
    (void)node;
    return 0;
}

/* The global namespace lock protects object retirement. Each open node
 * retains one object reference; mappings and dup refer to that node. */
static void retire(shm_object_t* obj) {
    if (!obj->deleted || obj->refcount) return;
    if (obj->pages) {
        uint64_t n = (obj->size + PAGE_SIZE - 1) / PAGE_SIZE;
        for (uint64_t i = 0; i < n; ++i)
            if (obj->pages[i]) pmm_free_page(obj->pages[i]);
        kfree(obj->pages);
    }
    obj->pages = NULL;
    obj->size = 0;
    obj->used = 0;
}

static void shm_destroy(void* private_data) {
    shm_object_t* obj = private_data;
    cpu_flags_t irq;
    spinlock_acquire(&shm_global_lock, &irq);
    --obj->refcount;
    retire(obj);
    spinlock_release(&shm_global_lock, irq);
}

static int64_t shm_vfs_read(vfs_node_t* node, void* buf, uint64_t count, uint64_t offset) {
    if (!node || !node->private_data || !buf) return -1;
    shm_object_t* obj = (shm_object_t*)node->private_data;
    cpu_flags_t _sf;
    spinlock_acquire(&obj->lock, &_sf);
    if (offset >= obj->size) { spinlock_release(&obj->lock, _sf); return 0; }
    uint64_t avail = obj->size - offset;
    if (count > avail) count = avail;
    uint64_t done = 0;
    while (done < count) {
        uint64_t pg = (offset + done) / PAGE_SIZE;
        uint64_t pg_off = (offset + done) % PAGE_SIZE;
        uint64_t chunk = PAGE_SIZE - pg_off;
        if (chunk > count - done) chunk = count - done;
        if (!obj->pages || !obj->pages[pg]) {
            kmemset((uint8_t*)buf + done, 0, chunk); done += chunk; continue;
        }
        kmemcpy((uint8_t*)buf + done, (void*)PHYS_TO_VIRT(obj->pages[pg]) + pg_off, chunk);
        done += chunk;
    }
    spinlock_release(&obj->lock, _sf);
    return (int64_t)count;
}

static int64_t shm_vfs_write(vfs_node_t* node, const void* buf, uint64_t count, uint64_t offset) {
    if (!node || !node->private_data || !buf) return -1;
    shm_object_t* obj = (shm_object_t*)node->private_data;
    cpu_flags_t _sf;
    spinlock_acquire(&obj->lock, &_sf);
    if (offset >= obj->size) { spinlock_release(&obj->lock, _sf); return 0; }
    uint64_t avail = obj->size - offset;
    if (count > avail) count = avail;
    uint64_t done = 0;
    while (done < count) {
        uint64_t pg = (offset + done) / PAGE_SIZE;
        uint64_t pg_off = (offset + done) % PAGE_SIZE;
        uint64_t chunk = PAGE_SIZE - pg_off;
        if (chunk > count - done) chunk = count - done;
        if (!obj->pages || !obj->pages[pg]) { done += chunk; continue; }
        kmemcpy((void*)PHYS_TO_VIRT(obj->pages[pg]) + pg_off, (const uint8_t*)buf + done, chunk);
        done += chunk;
    }
    spinlock_release(&obj->lock, _sf);
    return (int64_t)count;
}

static int shm_vfs_truncate(vfs_node_t* node, uint64_t size) {
    if (!node || !node->private_data) return -1;
    shm_object_t* obj = (shm_object_t*)node->private_data;

    if (size > 64ULL * 1024 * 1024) return ERR_INVAL;
    cpu_flags_t irq;
    spinlock_acquire(&obj->lock, &irq);
    if (obj->mapped && size != obj->size) {
        spinlock_release(&obj->lock, irq);
        return ERR_BUSY;
    }
    uint64_t old_n = (obj->size + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t new_n = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (new_n > old_n) {
        uintptr_t* pages = kmalloc(new_n * sizeof(*pages));
        if (!pages) { spinlock_release(&obj->lock, irq); return ERR_NOMEM; }
        if (old_n) kmemcpy(pages, obj->pages, old_n * sizeof(*pages));
        for (uint64_t i = old_n; i < new_n; ++i) {
            pages[i] = pmm_alloc_page();
            if (!pages[i]) {
                while (i > old_n) pmm_free_page(pages[--i]);
                kfree(pages);
                spinlock_release(&obj->lock, irq);
                return ERR_NOMEM;
            }
            kmemset((void*)PHYS_TO_VIRT(pages[i]), 0, PAGE_SIZE);
        }
        if (obj->pages) kfree(obj->pages);
        obj->pages = pages;
    } else if (new_n < old_n) {
        for (uint64_t i = new_n; i < old_n; ++i) pmm_free_page(obj->pages[i]);
        if (!new_n) { kfree(obj->pages); obj->pages = NULL; }
    }
    if (size < obj->size && size % PAGE_SIZE)
        kmemset((uint8_t*)PHYS_TO_VIRT(obj->pages[size / PAGE_SIZE]) + size % PAGE_SIZE,
                0, PAGE_SIZE - size % PAGE_SIZE);
    obj->size = size;
    spinlock_release(&obj->lock, irq);
    return 0;
}

static uint64_t shm_vfs_get_page(vfs_node_t* node, uint64_t offset) {
    if (!node || !node->private_data) return 0;
    shm_object_t* obj = node->private_data;
    cpu_flags_t irq;
    spinlock_acquire(&obj->lock, &irq);
    uint64_t phys = offset < obj->size && obj->pages ? obj->pages[offset / PAGE_SIZE] : 0;
    if (phys) obj->mapped = 1;
    spinlock_release(&obj->lock, irq);
    return phys;
}

static int shm_vfs_stat(vfs_node_t* node, vfs_stat_t* st) {
    if (!node || !node->private_data) return -1;
    shm_object_t* obj = (shm_object_t*)node->private_data;
    cpu_flags_t _sf;
    spinlock_acquire(&obj->lock, &_sf);
    kmemset(st, 0, sizeof(*st));
    st->size = obj->size;
    st->mode = obj->mode;
    st->uid = obj->owner;
    st->gid = 0;
    spinlock_release(&obj->lock, _sf);
    return 0;
}

static vfs_file_ops_t shm_ops = {
    .open     = shm_vfs_open,
    .read     = shm_vfs_read,
    .write    = shm_vfs_write,
    .truncate = shm_vfs_truncate,
    .stat     = shm_vfs_stat,
    .get_page = shm_vfs_get_page,
};

static vfs_fs_t shm_fs = {
    .name = "shm",
    .ops  = &shm_ops,
};

int sys_shm_open(const char* name, int oflag, int mode) {
    process_t* self = current_thread ? current_thread->proc : NULL;
    unsigned owner = self ? self->euid : 0;
    int access = oflag & 3, created = 0;
    if (access != O_RDONLY && access != O_RDWR) return ERR_INVAL;
    if (access == O_RDONLY && (oflag & O_TRUNC)) return ERR_INVAL;
    char kname[SHM_NAME_MAX];
    if (!name) return ERR_INVAL;

    const char* src = name;
    while (*src == '/') src++;
    size_t len = kstrlen(src);
    if (len == 0 || len >= SHM_NAME_MAX) return ERR_INVAL;
    kmemset(kname, 0, SHM_NAME_MAX);
    kmemcpy(kname, src, len);

    cpu_flags_t _sf;
    spinlock_acquire(&shm_global_lock, &_sf);

    shm_object_t* obj = shm_find(kname);
    if (obj && (oflag & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
        spinlock_release(&shm_global_lock, _sf);
        return ERR_EXIST;
    }

    if (!obj) {
        if (!(oflag & O_CREAT)) {
            spinlock_release(&shm_global_lock, _sf);
            return ERR_NOENT;
        }
        int slot = shm_alloc_slot(kname);
        if (slot < 0) {
            spinlock_release(&shm_global_lock, _sf);
            return ERR_NOMEM;
        }
        obj = &shm_objs[slot];
        obj->owner = owner;
        obj->mode = mode & 0600;
        created = 1;
    }

    if (!created && owner &&
        (owner != obj->owner || !(obj->mode & 0400) ||
         (access == O_RDWR && !(obj->mode & 0200)))) {
        spinlock_release(&shm_global_lock, _sf);
        return ERR_PERM;
    }
    uint64_t flags = access | (oflag & O_NONBLOCK);

    vfs_node_t* node = (vfs_node_t*)kmalloc(sizeof(vfs_node_t));
    if (!node) {
        if (created) obj->used = 0;
        spinlock_release(&shm_global_lock, _sf);
        return ERR_NOMEM;
    }
    kmemset(node, 0, sizeof(*node));
    kstrncpy(node->name, kname, VFS_MAX_NAME - 1);
    node->name[VFS_MAX_NAME - 1] = 0;
    node->fs = &shm_fs;
    node->private_data = (void*)obj;
    node->dynamic = 1;
    node->refcount = 1;
    node->destructor = shm_destroy;
    if (oflag & O_TRUNC) {
        int ret = shm_vfs_truncate(node, 0);
        if (ret < 0) {
            kfree(node);
            if (created) obj->used = 0;
            spinlock_release(&shm_global_lock, _sf);
            return ret;
        }
    }

    int fd = -1;
    vfs_fd_t* ft = vfs_get_fd_table();
    cpu_flags_t _vsf;
    spinlock_acquire(&vfs_global_lock, &_vsf);
    for (int i = 0; i < VFS_MAX_FDS; i++) {
        if (!ft[i].used) {
            ft[i].node = node;
            ft[i].offset = 0;
            ft[i].flags = flags;
            ft[i].used = 1;
            fd = i;
            break;
        }
    }
    spinlock_release(&vfs_global_lock, _vsf);

    if (fd < 0) {
        kfree(node);
        if (created) obj->used = 0;
        spinlock_release(&shm_global_lock, _sf);
        return ERR_NOMEM;
    }

    obj->refcount++;
    spinlock_release(&shm_global_lock, _sf);
    return fd;
}

int sys_shm_unlink(const char* name) {
    char kname[SHM_NAME_MAX];
    if (!name) return ERR_INVAL;
    const char* src = name;
    while (*src == '/') src++;
    size_t len = kstrlen(src);
    if (len == 0 || len >= SHM_NAME_MAX) return ERR_INVAL;
    kmemset(kname, 0, SHM_NAME_MAX);
    kmemcpy(kname, src, len);

    cpu_flags_t _sf;
    spinlock_acquire(&shm_global_lock, &_sf);

    shm_object_t* obj = shm_find(kname);
    if (!obj) {
        spinlock_release(&shm_global_lock, _sf);
        return ERR_NOENT;
    }

    process_t* self = current_thread ? current_thread->proc : NULL;
    if (self && self->euid && self->euid != obj->owner) {
        spinlock_release(&shm_global_lock, _sf);
        return ERR_PERM;
    }
    obj->deleted = 1;
    retire(obj);
    spinlock_release(&shm_global_lock, _sf);
    return 0;
}

/* SysV IDs use a separate namespace and share the same page lifetime as shm_open. */
static shm_object_t* system_id(int id) {
    if (id <= 0) return NULL;
    for (int i = 0; i < SHM_MAX_OBJS; ++i)
        if (shm_objs[i].used && !shm_objs[i].deleted && shm_objs[i].sys_id == id)
            return &shm_objs[i];
    return NULL;
}

static uint32_t caller_euid(void) {
    process_t* p = current_thread ? current_thread->proc : NULL;
    return p ? p->euid : 0;
}

static int system_access(shm_object_t* obj, unsigned required) {
    uint32_t uid = caller_euid();
    return !uid || (uid == obj->owner && (obj->mode & required) == required);
}

int kernel_shmget(int key, uint64_t size, int flags) {
    if ((flags & ~(IPC_CREAT | IPC_EXCL | 0777)) || size > OP_SYSV_SHM_LIMIT)
        return ERR_INVAL;
    cpu_flags_t irq;
    spinlock_acquire(&shm_global_lock, &irq);
    if (key != IPC_PRIVATE) {
        for (int i = 0; i < SHM_MAX_OBJS; ++i) {
            shm_object_t* obj = &shm_objs[i];
            if (!obj->used || obj->deleted || !obj->sys_id || obj->sys_key != key) continue;
            int result = obj->sys_id;
            if ((flags & (IPC_CREAT | IPC_EXCL)) == (IPC_CREAT | IPC_EXCL)) result = ERR_EXIST;
            else if (size > obj->size) result = ERR_INVAL;
            else if (!system_access(obj, 0400)) result = ERR_PERM;
            spinlock_release(&shm_global_lock, irq);
            return result;
        }
        if (!(flags & IPC_CREAT)) {
            spinlock_release(&shm_global_lock, irq);
            return ERR_NOENT;
        }
    }
    if (!size || next_sys_id >= 0x7fffffffU) {
        spinlock_release(&shm_global_lock, irq);
        return ERR_INVAL;
    }
    int slot = shm_alloc_slot("");
    if (slot < 0) {
        spinlock_release(&shm_global_lock, irq);
        return ERR_NOSPACE;
    }
    shm_object_t* obj = &shm_objs[slot];
    obj->owner = caller_euid();
    obj->mode = flags & 0600;
    obj->sys_key = key;
    obj->sys_id = (int)++next_sys_id;
    vfs_node_t node = {.private_data = obj};
    int ret = shm_vfs_truncate(&node, size);
    if (ret < 0) {
        obj->deleted = 1;
        retire(obj);
    } else {
        ret = obj->sys_id;
    }
    spinlock_release(&shm_global_lock, irq);
    return ret;
}

uint64_t kernel_shmat(int id, uint64_t requested, int flags) {
    process_t* self = current_thread ? current_thread->proc : NULL;
    if (!self || self->thread_count != 1 || requested || (flags & ~SHM_RDONLY))
        return (uint64_t)(int64_t)ERR_INVAL;
    vfs_node_t* node = kmalloc(sizeof(*node));
    if (!node) return (uint64_t)(int64_t)ERR_NOMEM;
    cpu_flags_t irq;
    spinlock_acquire(&shm_global_lock, &irq);
    shm_object_t* obj = system_id(id);
    if (!obj || !system_access(obj, flags & SHM_RDONLY ? 0400 : 0600)) {
        spinlock_release(&shm_global_lock, irq);
        kfree(node);
        return (uint64_t)(int64_t)(obj ? ERR_PERM : ERR_NOENT);
    }
    uint64_t size = (obj->size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1ULL);
    ++obj->refcount;
    spinlock_release(&shm_global_lock, irq);

    kmemset(node, 0, sizeof(*node));
    node->fs = &shm_fs;
    node->private_data = obj;
    node->dynamic = 1;
    node->refcount = 1;
    node->destructor = shm_destroy;
    uint64_t at = self->mmap_brk;
    if (at >= 0x7FFF0000ULL || size > 0x7FFF0000ULL - at ||
        !vma_add(self, at, at + size, flags & SHM_RDONLY ? 1 : 3, 1, node, 0)) {
        vfs_put_node(node);
        return (uint64_t)(int64_t)ERR_NOMEM;
    }
    self->mmap_brk = at + size;
    vfs_put_node(node);
    return at;
}

int kernel_shmdt(uint64_t address) {
    process_t* self = current_thread ? current_thread->proc : NULL;
    if (!self || self->thread_count != 1) return ERR_INVAL;
    vma_t* v = vma_find(self, address);
    if (!v || v->start != address || !v->node || v->node->fs != &shm_fs)
        return ERR_INVAL;
    shm_object_t* obj = v->node->private_data;
    if (!obj || !obj->sys_id || v->file_offset ||
        v->end - v->start != ((obj->size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1ULL)))
        return ERR_INVAL;
    return vma_remove(self, address, v->end - v->start);
}

int kernel_shmctl(int id, int command, struct shmid_ds* info) {
    if (command != IPC_STAT && command != IPC_RMID) return ERR_INVAL;
    cpu_flags_t irq;
    spinlock_acquire(&shm_global_lock, &irq);
    shm_object_t* obj = system_id(id);
    int result = 0;
    if (!obj) result = ERR_NOENT;
    else if (command == IPC_RMID) {
        uint32_t uid = caller_euid();
        if (uid && uid != obj->owner) result = ERR_PERM;
        else { obj->deleted = 1; retire(obj); }
    } else {
        if (!info || !system_access(obj, 0400)) result = ERR_PERM;
        else *info = (struct shmid_ds){obj->size, obj->owner, obj->mode};
    }
    spinlock_release(&shm_global_lock, irq);
    return result;
}
