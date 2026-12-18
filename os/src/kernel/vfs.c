#include "kernel.h"
#include "vfs.h"
#include "security.h"
#include "hal.h"
#include "process.h"
#include "eventbus.h"
#include "service_event.h"
#include "sched.h"
#include "sync.h"
#include "kmalloc.h"
#include "net.h"

/* Kernel fallback fd table (used by kernel threads with no process) */
static vfs_fd_t kernel_fd_table[VFS_MAX_FDS];

/* Dentry cache for accelerated path resolution */
#define DENTRY_CACHE_SIZE 64
typedef struct {
    vfs_node_t* parent;
    uint32_t    name_hash;
    vfs_node_t* child;
    int         age;
} dentry_entry_t;
static dentry_entry_t dentry_cache[DENTRY_CACHE_SIZE];
static int dentry_cache_age = 0;
static int dentry_cache_count = 0;
spinlock_t vfs_global_lock;
static mutex_t vfs_create_lock;
static spinlock_t dentry_lock;

vfs_fd_t* vfs_get_fd_table(void) {
    if (current_thread && current_thread->proc)
        return current_thread->proc->fds;
    return kernel_fd_table;
}
static vfs_node_t root_node;
static vfs_fs_t* mounted_fs = NULL;

#define VFS_MAX_MOUNTS 8
static struct {
    char prefix[64];
    vfs_fs_t* fs;
} mount_table[VFS_MAX_MOUNTS];
static int mount_count = 0;

static vfs_fs_t* vfs_fs_for_path(const char* path) {
    if (!path) return mounted_fs;
    vfs_fs_t* best = mounted_fs;
    int best_len = 0;
    for (int i = 0; i < mount_count; i++) {
        int len = kstrlen(mount_table[i].prefix);
        if (len == 0) continue;
        if (kstrncmp(path, mount_table[i].prefix, (size_t)len) == 0) {
            char c = path[len];
            if (c == '/' || c == '\0') {
                if (len > best_len) {
                    best = mount_table[i].fs;
                    best_len = len;
                }
            }
        }
    }
    return best;
}



err_t vfs_init(void) {
    spinlock_init(&vfs_global_lock, "vfs_global_lock");
    mutex_init(&vfs_create_lock);
    spinlock_init(&dentry_lock, "vfs_dentry");
    kmemset(&root_node, 0, sizeof(root_node));
    kstrncpy(root_node.name, "/", VFS_MAX_NAME - 1);
    root_node.flags = 1;

    for (int i = 0; i < VFS_MAX_FDS; i++)
        kernel_fd_table[i].used = 0;

    kmemset(dentry_cache, 0, sizeof(dentry_cache));
    dentry_cache_age = 0;
    dentry_cache_count = 0;

    kprintf("[VFS] Virtual filesystem initialized\n");
    return ERR_OK;
}

int vfs_register_fs(vfs_fs_t* fs) {
    if (!fs) return -1;
    mounted_fs = fs;
    root_node.fs = fs;
    if (fs->root) {
        fs->root->parent = &root_node;
        root_node.children = fs->root;
    }
    return 0;
}

err_t vfs_mount(const char* path, vfs_fs_t* fs) {
    if (!fs) return ERR_INVAL;
    if (mount_count < VFS_MAX_MOUNTS) {
        kstrncpy(mount_table[mount_count].prefix, path ? path : "/", 63);
        mount_table[mount_count].fs = fs;
        mount_count++;
    }
    if (!mounted_fs || kstrcmp(path, "/") == 0) {
        mounted_fs = fs;
        root_node.fs = fs;
        if (fs->root) {
            fs->root->parent = &root_node;
            root_node.children = fs->root;
        }
    }
    return ERR_OK;
}

/* Symlink recursion limit */
#define VFS_MAX_SYMLINKS 40

static uint32_t dentry_hash(const char* name, int len) {
    uint32_t h = 5381;
    for (int i = 0; i < len; i++)
        h = ((h << 5) + h) + (uint8_t)name[i];
    return h;
}

static void discard_dirent(vfs_node_t* dir, vfs_node_t* child) {
    if (!child || dir->fs->ops->readdir_borrowed) return;
    if (child->destructor) child->destructor(child->private_data);
    kfree(child);
}

static void dentry_clear(void) {
    cpu_flags_t flags;
    spinlock_acquire(&dentry_lock, &flags);
    kmemset(dentry_cache, 0, sizeof(dentry_cache));
    dentry_cache_count = 0;
    dentry_cache_age = 0;
    spinlock_release(&dentry_lock, flags);
}

static vfs_node_t* dentry_lookup(vfs_node_t* parent, const char* name, int len) {
    uint32_t h = dentry_hash(name, len);
    cpu_flags_t flags;
    spinlock_acquire(&dentry_lock, &flags);
    for (int i = 0; i < DENTRY_CACHE_SIZE; i++) {
        dentry_entry_t* e = &dentry_cache[i];
        if (e->child && e->parent == parent && e->name_hash == h) {
            if (kstrncmp(e->child->name, name, (size_t)len) == 0 &&
                e->child->name[len] == '\0') {
                e->age = ++dentry_cache_age;
                vfs_node_t* hit = e->child;
                spinlock_release(&dentry_lock, flags);
                return hit;
            }
        }
    }
    spinlock_release(&dentry_lock, flags);
    return NULL;
}

static void dentry_add(vfs_node_t* parent, vfs_node_t* child) {
    cpu_flags_t flags;
    spinlock_acquire(&dentry_lock, &flags);
    int slot = dentry_cache_count < DENTRY_CACHE_SIZE
               ? dentry_cache_count++
               : 0;
    /* Find LRU slot */
    if (slot == 0 && dentry_cache_count >= DENTRY_CACHE_SIZE) {
        int oldest = 0;
        for (int i = 1; i < DENTRY_CACHE_SIZE; i++) {
            if (dentry_cache[i].age < dentry_cache[oldest].age)
                oldest = i;
        }
        slot = oldest;
    }
    dentry_cache[slot].parent    = parent;
    dentry_cache[slot].name_hash = dentry_hash(child->name, kstrlen(child->name));
    dentry_cache[slot].child     = child;
    dentry_cache[slot].age       = ++dentry_cache_age;
    spinlock_release(&dentry_lock, flags);
}



/* Keep the containing directory and any suffix for a relative symlink.
 * Use a separate output while path/component/suffix may alias the previous
 * expansion buffer. Backends return the length of a terminated target. */
static int expand_link(vfs_node_t* node, const char* path, const char* component,
                       const char* suffix, char out[512], int require_directory) {
    char target[256], expanded[512];
    if (!node->fs || !node->fs->ops || !node->fs->ops->readlink) return -1;
    int len = node->fs->ops->readlink(node, target, sizeof(target));
    if (len <= 0 || len >= (int)sizeof(target) || target[len]) return -1;
    size_t prefix = target[0] == '/' ? 0 : (size_t)(component - path);
    size_t tail = kstrlen(suffix);
    size_t used = prefix + (size_t)len;
    int join = (tail || require_directory) && target[len - 1] != '/';
    if (used + join + tail >= sizeof(expanded)) return -1;
    kmemcpy(expanded, path, prefix);
    kmemcpy(expanded + prefix, target, (size_t)len);
    if (join) expanded[used++] = '/';
    kmemcpy(expanded + used, suffix, tail + 1);
    kmemcpy(out, expanded, used + tail + 1);
    return 0;
}

/* The preceding components have already been traversed. Restart at the
 * resolved prefix so that ".." can cross a mount and never collapses a
 * symlink before that link's target has been interpreted. */
static int collapse_dot(const char* path,const char* component,const char* suffix,
                        int parent,char out[512]) {
    size_t keep=(size_t)(component-path);
    if (parent) {
        while (keep && path[keep-1]=='/') keep--;
        while (keep && path[keep-1]!='/') keep--;
    }
    size_t tail=kstrlen(suffix);
    if (keep+tail+2>512) return -1;
    char expanded[512];
    if (keep) kmemcpy(expanded,path,keep);
    else expanded[keep++]='/';
    if (tail && expanded[keep-1]!='/') expanded[keep++]='/';
    kmemcpy(expanded+keep,suffix,tail+1);
    kmemcpy(out,expanded,keep+tail+1);
    return 0;
}

static vfs_node_t* vfs_find_flags(const char* path, int follow) {
    if (!path || !*path || kstrlen(path)>=512) return NULL;
    /* Keep mount lookup consistent for leading slash aliases. */
    while (path[0]=='/' && path[1]=='/') path++;

    /* Buffer for symlink path reconstruction (kept at function scope) */
    char pathbuf[512];

    /* Follow symlinks up to VFS_MAX_SYMLINKS deep */
    int depth = 0;
    while (depth <= VFS_MAX_SYMLINKS) {
        int found_symlink = 0;

        /* Determine which filesystem owns this path */
        vfs_fs_t* fs = vfs_fs_for_path(path);
        if (!fs) return NULL;

        const char* inner_path = path;
        for (int i = 0; i < mount_count; i++) {
            if (mount_table[i].fs == fs) {
                int plen = kstrlen(mount_table[i].prefix);
                if (kstrncmp(path, mount_table[i].prefix, (size_t)plen) == 0) {
                    inner_path += plen;
                    while (*inner_path == '/') inner_path++;
                    if (*inner_path == '\0') inner_path = "/";
                    break;
                }
            }
        }

        /* if we have a mounted filesystem that provides its own find, delegate */
        if (fs && fs->ops && fs->ops->readdir) {
            /* Use generic path walking via readdir */
            if (inner_path[0] == '/' && inner_path[1] == '\0')
                return fs->root;

            const char* p = inner_path;
            while (*p == '/') p++;
            if (!*p) return fs->root;

            vfs_node_t* cur = fs->root;
            while (*p && cur) {
                const char* start = p;
                while (*p && *p != '/') p++;
                int len = (int)(p - start);
                if (len == 0) break;
                if (len>=VFS_MAX_NAME || !(cur->flags & OP_FILE_DIRECTORY)) return NULL;
                if (start[0]=='.' && (len==1 || (len==2 && start[1]=='.'))) {
                    while (*p=='/') p++;
                    if (collapse_dot(path,start,p,len==2,pathbuf)) return NULL;
                    path=pathbuf;
                    found_symlink=1;
                    break;
                }

                vfs_node_t* found = dentry_lookup(cur, start, len);
                if (!found) {
                    uint32_t idx = 0;
                    while (1) {
                        vfs_node_t* child = NULL;
                        if (cur->fs && cur->fs->ops && cur->fs->ops->readdir) {
                            int r = cur->fs->ops->readdir(cur, idx, &child);
                            if (r != 0 || !child) break;
                        } else {
                            break;
                        }
                        int match = 1;
                        for (int i = 0; i < len; i++) {
                            if (child->name[i] != start[i]) { match = 0; break; }
                        }
                        if (match && child->name[len] == '\0') {
                            found = child;
                            dentry_add(cur, child);
                            break;
                        }
                        discard_dirent(cur, child);
                        idx++;
                    }
                }

                if (!found) {
                    return NULL;
                }

                int slash = *p == '/';
                while (*p == '/') ++p;
                if ((found->flags & VFS_FLAG_SYMLINK) && (*p || follow || slash)) {
                    if (depth++ == VFS_MAX_SYMLINKS || expand_link(found, path, start, p, pathbuf, slash && !*p))
                        return NULL;
                    path = pathbuf;
                    found_symlink = 1;
                    break;
                }
                if (slash && !*p && !(found->flags & OP_FILE_DIRECTORY)) return NULL;
                cur = found;
            }
            if (found_symlink) continue;
            return cur;
        }

        /* Legacy: flat node list fallback */
        if (!fs || !fs->root) return NULL;

        if (inner_path[0] == '/' && inner_path[1] == '\0')
            return fs->root;

        vfs_node_t* cur = fs->root;
        const char* p = inner_path;
        while (*p == '/') p++;

        while (*p && cur) {
            const char* start = p;
            while (*p && *p != '/') p++;
            int len = (int)(p - start);
            if (len == 0) break;
            if (len>=VFS_MAX_NAME || !(cur->flags & OP_FILE_DIRECTORY)) return NULL;
            if (start[0]=='.' && (len==1 || (len==2 && start[1]=='.'))) {
                while (*p=='/') p++;
                if (collapse_dot(path,start,p,len==2,pathbuf)) return NULL;
                path=pathbuf;
                found_symlink=1;
                break;
            }

            if (!cur->children) return NULL;
            vfs_node_t* child = cur->children;
            while (child) {
                int match = 1;
                for (int i = 0; i < len; i++) {
                    if (child->name[i] != start[i]) { match = 0; break; }
                }
                if (match && child->name[len] == '\0')
                    break;
                child = child->next;
            }

            if (!child) return NULL;

            int slash = *p == '/';
            while (*p == '/') ++p;
            if ((child->flags & VFS_FLAG_SYMLINK) && (*p || follow || slash)) {
                if (depth++ == VFS_MAX_SYMLINKS || expand_link(child, path, start, p, pathbuf, slash && !*p))
                    return NULL;
                path = pathbuf;
                found_symlink = 1;
                break;
            }
            if (slash && !*p && !(child->flags & OP_FILE_DIRECTORY)) return NULL;
            cur = child;
        }
        if (found_symlink) continue;
        return cur;
    }

    return NULL; /* Too many symlink levels */
}

vfs_node_t* vfs_find(const char* path) {
    return vfs_find_flags(path, 1);
}

vfs_node_t* vfs_find_nofollow(const char* path) {
    return vfs_find_flags(path, 0);
}

/* Check if current process can access a file with the given node.
 * Returns 0 on success, -1 on denial. */
int vfs_access_check(vfs_node_t* node, int want_write) {
    process_t* proc = current_thread ? current_thread->proc : NULL;
    /* Kernel threads with no process can access everything */
    if (!proc) return 0;
    /* Root (euid 0) can access everything */
    if (proc->euid == 0) return 0;
    /* CAP_DAC_OVERRIDE bypasses permission checks */
    if (proc->caps & CAP_DAC_OVERRIDE) return 0;

    /* Stat the node to get mode, uid, gid */
    vfs_stat_t st;
    int has_stat = 0;
    if (node->fs && node->fs->ops && node->fs->ops->stat) {
        if (node->fs->ops->stat(node, &st) == 0) has_stat = 1;
    }
    if (!has_stat) {
        st.mode = node->mode;
        st.uid  = node->uid;
        st.gid  = node->gid;
    }
    /* mode=0 means not set — allow for backward compat */
    if (st.mode == 0) return 0;

    uint32_t mode = st.mode & 0xFFFF; /* lower 16 bits are permissions */

    /* Determine which set of permission bits to use */
    uint32_t check_bits;
    if (proc->euid == st.uid)
        check_bits = (mode >> 6) & 7;  /* owner: bits 8-6 */
    else if (proc->egid == st.gid)
        check_bits = (mode >> 3) & 7;  /* group: bits 5-3 */
    else
        check_bits = mode & 7;         /* other: bits 2-0 */

    if (want_write) {
        if (!(check_bits & 2)) return -1;  /* write bit not set */
    } else {
        if (!(check_bits & 4)) return -1;  /* read bit not set */
    }
    return 0;
}

static uint64_t path_fingerprint(const char* path);
static uint64_t open_serial; /* protected by vfs_global_lock */

static void publish_content(unsigned action, uint64_t path, uint64_t effect) {
    if (path) eventbus_publish_activity(OP_EVENT_FS_CONTENT, action,
                                        process_get_current_pid(), path, effect);
}

static int truncate_node(vfs_node_t* node, uint64_t size, uint64_t watched_path) {
    vfs_file_ops_t* ops = node->fs ? node->fs->ops : NULL;
    if (!ops || !ops->truncate) return ERR_NOSYS;
    vfs_stat_t old, now;
    int compare = watched_path && ops->stat && !ops->stat(node, &old);
    int rc = ops->truncate(node, size);
    if (!rc && compare && !ops->stat(node, &now) && now.size != old.size)
        publish_content(OP_FS_TRUNCATE, watched_path, now.size);
    return rc;
}

struct vfs_path_label {
    unsigned refs;
    char text[];
};

static vfs_path_label_t* new_path_label(const char* path) {
    size_t len=kstrlen(path);
    unsigned prefix=path[0]!='/' ? 1 : 0;
    if (!len || len+prefix>=512) return NULL;
    vfs_path_label_t* label=kmalloc(sizeof(*label)+len+prefix+1);
    if (!label) return NULL;
    label->refs=1;
    if (prefix) label->text[0]='/';
    kmemcpy(label->text+prefix,path,len+1);
    return label;
}

void vfs_hold_path_label(vfs_path_label_t* label) {
    if (label) __atomic_fetch_add(&label->refs,1,__ATOMIC_RELAXED);
}

void vfs_drop_path_label(vfs_path_label_t* label) {
    if (label && __atomic_fetch_sub(&label->refs,1,__ATOMIC_ACQ_REL)==1) kfree(label);
}

const char* vfs_path_label_text(const vfs_path_label_t* label) {
    return label ? label->text : NULL;
}

int vfs_open(const char* path, int flags) {
    /* Exclusive create rejects an existing leaf, even if it is a symlink. */
    if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
        if (vfs_find_nofollow(path)) return ERR_EXIST;
        if (vfs_create(path, 0) < 0)
            return vfs_find_nofollow(path) ? ERR_EXIST : ERR_NOENT;
    } else if (flags & O_CREAT) {
        vfs_stat_t st;
        if (vfs_stat(path, &st) != 0) {
            int cr = vfs_create(path, 0);
            if (cr < 0) { kprintf("[VFS_OPEN] create '%s' failed\n", path); return -1; }
        }
    }

    vfs_node_t* node = vfs_find(path);
    if (!node) { kprintf("[VFS_OPEN] vfs_find '%s' failed\n", path); return -1; }

    /* Synthetic views cannot be opened for mutation even by root.
     * Apply the policy to the resolved object, not a symlink alias. */
    if (node->fs && node->fs->read_only && (flags & (O_WRONLY | O_RDWR | O_TRUNC)))
        return ERR_PERM;
    /* DAC permission check */
    if (flags & (O_WRONLY | O_RDWR)) {
        if (vfs_access_check(node, 1) != 0) return -1;
    } else {
        if (vfs_access_check(node, 0) != 0) return -1;
    }

    /* Advisory write lock check */
    if ((flags & (O_WRONLY | O_RDWR)) && node->fs && node->fs->ops && node->fs->ops->stat) {
        vfs_stat_t st;
        if (node->fs->ops->stat(node, &st) == 0) {
            if (st.fs_flags & VFS_FS_FLAG_LOCKED) {
                kprintf("[VFS_OPEN] '%s' locked\n", path);
                return -1;
            }
        }
    }

    uint64_t watched_path = node->fs && node->fs->watch_content &&
        !(node->flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK)) ? path_fingerprint(path) : 0;
    /* Record only a successful size change. Never swallow truncate errors. */
    if (flags & O_TRUNC) {
        if (!(flags & (O_WRONLY | O_RDWR))) return ERR_PERM;
        int truncated = truncate_node(node, 0, watched_path);
        if (truncated) return truncated;
    }

    if (node->fs && node->fs->ops && node->fs->ops->open)
        if (node->fs->ops->open(node) != 0) {
            kprintf("[VFS_OPEN] ops->open '%s' failed\n", path);
            return -1;
        }

    vfs_path_label_t* label=new_path_label(path);
    int fd = -1;
    {
        cpu_flags_t _sf;
        spinlock_acquire(&vfs_global_lock, &_sf);
        for (int i = 0; i < VFS_MAX_FDS; i++) {
            if (!vfs_get_fd_table()[i].used) {
                vfs_get_fd_table()[i].node   = node;
                vfs_get_fd_table()[i].offset = 0;
                vfs_get_fd_table()[i].flags  = flags & ~O_CLOEXEC;
                vfs_get_fd_table()[i].fd_flags = (flags & O_CLOEXEC) ? VFS_FD_CLOEXEC : 0;
                vfs_get_fd_table()[i].opened_path = watched_path;
                vfs_get_fd_table()[i].open_cookie = ++open_serial;
                vfs_get_fd_table()[i].path_label = label;
                vfs_get_fd_table()[i].used   = 1;
                __sync_fetch_and_add(&node->refcount, 1);
                fd = i;
                break;
            }
        }
        spinlock_release(&vfs_global_lock, _sf);
    }
    if (fd < 0) vfs_drop_path_label(label);
    return fd;
}

static void close_node(vfs_node_t* node) {
    if (!node) return;
    if (node->fs && node->fs->ops && node->fs->ops->close)
        node->fs->ops->close(node);
    vfs_put_node(node);
}

int vfs_close(int fd) {
    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock, &irq);
    vfs_fd_t* table = vfs_get_fd_table();
    if (fd < 0 || fd >= VFS_MAX_FDS || !table[fd].used) {
        spinlock_release(&vfs_global_lock, irq);
        return ERR_BADFD;
    }
    vfs_node_t* node = table[fd].node;
    vfs_path_label_t* label = table[fd].path_label;
    table[fd] = (vfs_fd_t){0};
    spinlock_release(&vfs_global_lock, irq);
    vfs_drop_path_label(label);
    close_node(node);
    return 0;
}

void vfs_close_on_exec(void) {
    vfs_node_t* remove[VFS_MAX_FDS];
    vfs_path_label_t* labels[VFS_MAX_FDS];
    unsigned n = 0;
    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock, &irq);
    vfs_fd_t* table = vfs_get_fd_table();
    for (int fd = 0; fd < VFS_MAX_FDS; ++fd) {
        if (table[fd].used && (table[fd].fd_flags & VFS_FD_CLOEXEC)) {
            labels[n] = table[fd].path_label;
            remove[n++] = table[fd].node;
            table[fd] = (vfs_fd_t){0};
        }
    }
    spinlock_release(&vfs_global_lock, irq);
    for (unsigned i = 0; i < n; ++i) {
        vfs_drop_path_label(labels[i]);
        close_node(remove[i]);
    }
}

/* target == -1 allocates; otherwise replace target atomically. Duplicates
 * clear close-on-exec, except dup2(fd,fd) which leaves the fd untouched. */
int vfs_dup_fd(int source, int target, int minfd) {
    if (source < 0 || source >= VFS_MAX_FDS || target < -1 || target >= VFS_MAX_FDS)
        return ERR_BADFD;
    if (minfd < 0 || minfd >= VFS_MAX_FDS) return ERR_INVAL;
    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock, &irq);
    vfs_fd_t* table = vfs_get_fd_table();
    int result = ERR_BADFD;
    vfs_node_t* previous = NULL;
    vfs_path_label_t* prev_label = NULL;
    if (!table[source].used) goto done;
    if (target == source) { result = source; goto done; }
    if (target < 0) {
        for (int i = minfd; i < VFS_MAX_FDS; ++i)
            if (!table[i].used) { target = i; break; }
        if (target < 0) { result = ERR_NOSPACE; goto done; }
    }
    if (table[target].used) {
        previous = table[target].node;
        prev_label = table[target].path_label;
    }
    table[target] = table[source];
    table[target].fd_flags = 0;
    vfs_hold_path_label(table[target].path_label);
    if (table[target].node) __sync_fetch_and_add(&table[target].node->refcount, 1);
    result = target;
done:
    spinlock_release(&vfs_global_lock, irq);
    vfs_drop_path_label(prev_label);
    close_node(previous);
    return result;
}

int vfs_fcntl_fd(int fd, int cmd, long arg) {
    if (cmd == 0) {
        if (arg < 0 || arg >= VFS_MAX_FDS) return ERR_INVAL;
        return vfs_dup_fd(fd, -1, (int)arg);
    }
    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock, &irq);
    vfs_fd_t* table = vfs_get_fd_table();
    int result = ERR_BADFD;
    if (fd >= 0 && fd < VFS_MAX_FDS && table[fd].used) {
        vfs_fd_t* f = &table[fd];
        result = 0;
        switch (cmd) {
            case 1: result = f->fd_flags; break;
            case 2:
                if (arg & ~VFS_FD_CLOEXEC) result = ERR_INVAL;
                else f->fd_flags = (unsigned)arg;
                break;
            case 3: result = f->flags; break;
            case 4:
                f->flags = (f->flags & ~(O_APPEND | O_NONBLOCK)) |
                    (arg & (O_APPEND | O_NONBLOCK));
                break;
            default: result = ERR_INVAL; break;
        }
    }
    spinlock_release(&vfs_global_lock, irq);
    return result;
}

void vfs_put_node(vfs_node_t* node) {
    if (node && __sync_fetch_and_sub(&node->refcount, 1) == 1 && node->dynamic) {
        if (node->destructor) node->destructor(node->private_data);
        kfree(node);
    }
}

int vfs_dir_name_at(int fd, uint32_t index, char name[OP_DIR_NAME_CAP]) {
    cpu_flags_t flags;
    spinlock_acquire(&vfs_global_lock, &flags);
    vfs_fd_t* table = vfs_get_fd_table();
    if (fd < 0 || fd >= VFS_MAX_FDS || !table[fd].used ||
        (table[fd].flags & 3) == O_WRONLY || !table[fd].node) {
        spinlock_release(&vfs_global_lock, flags);
        return ERR_BADFD;
    }
    vfs_node_t* dir = table[fd].node;
    __sync_fetch_and_add(&dir->refcount, 1);
    spinlock_release(&vfs_global_lock, flags);
    int ret = ERR_NOSYS;
    if (!(dir->flags & OP_FILE_DIRECTORY)) {
        ret = ERR_INVAL;
    } else if (dir->fs && dir->fs->ops && dir->fs->ops->readdir) {
        vfs_node_t* entry = NULL;
        ret = dir->fs->ops->readdir(dir, index, &entry);
        if (ret == ERR_NOENT) {
            ret = 0;
        } else if (!ret && entry) {
            kstrncpy(name, entry->name, OP_DIR_NAME_CAP - 1);
            name[OP_DIR_NAME_CAP - 1] = 0;
            discard_dirent(dir, entry);
            ret = 1;
        } else if (!ret) {
            ret = ERR_IO;
        }
    }
    vfs_put_node(dir);
    return ret;
}

int64_t vfs_read(int fd,void* buf,uint64_t count) {
    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock,&irq);
    vfs_fd_t* table=vfs_get_fd_table();
    if (fd<0 || fd>=VFS_MAX_FDS || !table[fd].used || !table[fd].node) {
        spinlock_release(&vfs_global_lock,irq);
        return ERR_BADFD;
    }
    vfs_fd_t* f=&table[fd];
    if ((f->flags&3)==O_WRONLY) {
        spinlock_release(&vfs_global_lock,irq);
        return ERR_PERM;
    }
    vfs_node_t* node=f->node;
    if (!f->open_cookie) f->open_cookie=++open_serial;
    uint64_t cookie=f->open_cookie,offset=f->offset;
    __sync_fetch_and_add(&node->refcount,1);
    spinlock_release(&vfs_global_lock,irq);

    int64_t result=ERR_NOSYS;
    if (node->fs && node->fs->ops && node->fs->ops->read)
        result=node->fs->ops->read(node,buf,count,offset);
    if (result>0) {
        spinlock_acquire(&vfs_global_lock,&irq);
        if (f->used && f->node==node && f->open_cookie==cookie) f->offset=offset+result;
        spinlock_release(&vfs_global_lock,irq);
    }
    vfs_put_node(node);
    return result;
}

int64_t vfs_write_checked(int fd,const void* buf,uint64_t count,int* missing) {
    if (missing) *missing=0;
    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock, &irq);
    vfs_fd_t* table = vfs_get_fd_table();
    if (fd < 0 || fd >= VFS_MAX_FDS || !table[fd].used || !table[fd].node) {
        if (missing && fd>=0 && fd<VFS_MAX_FDS && !table[fd].used) *missing=1;
        spinlock_release(&vfs_global_lock,irq);
        return ERR_BADFD;
    }
    vfs_fd_t* f = &table[fd];
    if ((f->flags & 3) == O_RDONLY) {
        spinlock_release(&vfs_global_lock, irq);
        return ERR_PERM;
    }
    vfs_node_t* node = f->node;
    __sync_fetch_and_add(&node->refcount, 1);
    if (!f->open_cookie) f->open_cookie=++open_serial;
    uint64_t watched_path = f->opened_path, cookie = f->open_cookie;
    uint64_t offset = f->offset;
    int append = f->flags & O_APPEND;
    if (append) offset = node->size;
    spinlock_release(&vfs_global_lock, irq);

    int64_t result = ERR_NOSYS;
    if (node->fs && node->fs->ops && node->fs->ops->write) {
        result = append && node->fs->ops->append ?
            node->fs->ops->append(node, buf, count, &offset) :
            node->fs->ops->write(node, buf, count, offset);
        if (result > 0) {
            spinlock_acquire(&vfs_global_lock, &irq);
            if (f->used && f->node == node && f->open_cookie == cookie) f->offset = offset + result;
            spinlock_release(&vfs_global_lock, irq);
            publish_content(OP_FS_WRITE, watched_path, (uint64_t)result);
        }
    }
    vfs_put_node(node);
    return result;
}

int64_t vfs_write(int fd,const void* buf,uint64_t count) {
    return vfs_write_checked(fd,buf,count,NULL);
}

int64_t vfs_lseek(int fd, int64_t offset, int whence) {
    cpu_flags_t _sf;
    spinlock_acquire(&vfs_global_lock, &_sf);

    if (fd < 0 || fd >= VFS_MAX_FDS || !vfs_get_fd_table()[fd].used) {
        spinlock_release(&vfs_global_lock, _sf);
        return -1;
    }

    vfs_fd_t* f = &vfs_get_fd_table()[fd];
    vfs_node_t* node = f->node;

    switch (whence) {
        case VFS_SEEK_SET: f->offset = (uint64_t)offset; break;
        case VFS_SEEK_CUR: f->offset += offset; break;
        case VFS_SEEK_END: f->offset = node->size + offset; break;
        default: spinlock_release(&vfs_global_lock, _sf); return -1;
    }
    int64_t result = (int64_t)f->offset;
    spinlock_release(&vfs_global_lock, _sf);
    return result;
}

static uint64_t path_fingerprint(const char* path) {
    if (!path) return 0;
    uint64_t value = 14695981039346656037ULL;
    while (*path) {
        value ^= (unsigned char)*path++;
        value *= 1099511628211ULL;
    }
    return value;
}

static void publish_name_change(unsigned action, const char* source, const char* destination) {
    eventbus_publish_activity(OP_EVENT_FS_NAME, action, process_get_current_pid(),
                              path_fingerprint(source), path_fingerprint(destination));
}

static int split_path(const char* path,vfs_node_t** parent_out,const char** name_out);

int vfs_create(const char* path, int is_dir) {
    const char* name;
    vfs_node_t* parent;
    if (split_path(path,&parent,&name) || vfs_access_check(parent,1)) return -1;
    if (parent->fs && parent->fs->ops && parent->fs->ops->create) {
        if (mutex_lock(&vfs_create_lock, (uint64_t)-1) != ERR_OK) return -1;
        int ret = parent->fs->ops->create(parent, name, is_dir);
        mutex_unlock(&vfs_create_lock);
        if (ret >= 0) publish_name_change(is_dir ? OP_FS_MKDIR : OP_FS_CREATE, path, NULL);
        return ret;
    }
    return -1;
}

static int trim_trailing_slashes(const char* path,char buf[512]) {
    if (!path) return ERR_INVAL;
    size_t n=kstrlen(path);
    if (!n || n>=512) return ERR_INVAL;
    while (n>1 && path[n-1]=='/') n--;
    kmemcpy(buf,path,n);
    buf[n]=0;
    return 0;
}

int vfs_mkdir(const char* path) {
    char trimmed[512];
    if (trim_trailing_slashes(path,trimmed)) return ERR_INVAL;
    return vfs_create(trimmed,1);
}

int vfs_rmdir(const char* path) {
    char trimmed[512];
    if (trim_trailing_slashes(path,trimmed)) return ERR_INVAL;
    vfs_node_t* node = vfs_find_nofollow(trimmed);
    if (!node) return -1;
    if (!(node->flags & 1)) return -1;

    /* Check directory is empty */
    if (node->fs && node->fs->ops && node->fs->ops->readdir) {
        vfs_node_t* child = NULL;
        if (node->fs->ops->readdir(node,0,&child)==0) {
            if (child) discard_dirent(node,child);
            return ERR_BUSY;
        }
    }

    return vfs_unlink(trimmed);
}

int vfs_ftruncate(int fd, uint64_t size) {
    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock, &irq);
    vfs_fd_t* table = vfs_get_fd_table();
    if (fd < 0 || fd >= VFS_MAX_FDS || !table[fd].used || !table[fd].node) {
        spinlock_release(&vfs_global_lock, irq);
        return ERR_BADFD;
    }
    if ((table[fd].flags & 3) == O_RDONLY) {
        spinlock_release(&vfs_global_lock, irq);
        return ERR_PERM;
    }
    vfs_node_t* node = table[fd].node;
    uint64_t watched_path = table[fd].opened_path;
    __sync_fetch_and_add(&node->refcount, 1);
    spinlock_release(&vfs_global_lock, irq);
    int rc = truncate_node(node, size, watched_path);
    vfs_put_node(node);
    return rc;
}

int vfs_stat(const char* path, vfs_stat_t* st) {
    if (!path || !st) return -1;
    vfs_node_t* node = vfs_find(path);
    if (!node) return -1;
    if (node->fs && node->fs->ops && node->fs->ops->stat)
        return node->fs->ops->stat(node, st);
    st->size  = node->size;
    st->inode = node->inode;
    st->mode  = node->flags;
    st->flags = node->flags;
    st->atime = 0;
    st->mtime = 0;
    st->ctime = 0;
    st->fs_flags = 0;
    st->uid  = node->uid;
    st->gid  = node->gid;
    return 0;
}

int vfs_chmod(const char* path, uint32_t mode) {
    if (!path) return -1;
    vfs_node_t* node = vfs_find(path);
    if (!node) return -1;
    process_t* proc = current_thread ? current_thread->proc : NULL;
    if (proc && proc->euid != 0) {
        vfs_stat_t st;
        if (!node->fs || !node->fs->ops || !node->fs->ops->stat ||
            node->fs->ops->stat(node, &st) || proc->euid != st.uid)
            return ERR_PERM;
    }
    if (node->fs && node->fs->ops && node->fs->ops->chmod)
        return node->fs->ops->chmod(node, mode);
    return -1;
}

int vfs_lock(const char* path) {
    if (!path) return -1;
    vfs_node_t* node = vfs_find(path);
    if (!node) return -1;
    if (node->fs && node->fs->ops && node->fs->ops->lock)
        return node->fs->ops->lock(node);
    return -1;
}

int vfs_unlock(const char* path) {
    if (!path) return -1;
    vfs_node_t* node = vfs_find(path);
    if (!node) return -1;
    if (node->fs && node->fs->ops && node->fs->ops->unlock)
        return node->fs->ops->unlock(node);
    return -1;
}

int vfs_unlink(const char* path) {
    const char* name;
    vfs_node_t* parent;
    if (split_path(path,&parent,&name) || vfs_access_check(parent,1)) return -1;
    if (parent->fs && parent->fs->ops && parent->fs->ops->unlink) {
        if (mutex_lock(&vfs_create_lock, (uint64_t)-1) != ERR_OK) return -1;
        int ret = parent->fs->ops->unlink(parent, name);
        if (ret >= 0) dentry_clear();
        mutex_unlock(&vfs_create_lock);
        if (ret >= 0) publish_name_change(OP_FS_REMOVE, path, NULL);
        return ret;
    }
    return -1;
}

/* Helper: parse a path into (parent_dir, basename) */
static int split_path(const char* path, vfs_node_t** parent_out, const char** name_out) {
    if (!path) return -1;
    const char* slash = NULL;
    for (const char* p = path; *p; p++)
        if (*p == '/') slash = p;
    if (slash) {
        int parent_len = (int)(slash - path);
        if (parent_len == 0) {
            *parent_out = vfs_find("/");
        } else {
            char parent_path[256];
            if ((size_t)parent_len >= sizeof parent_path) return ERR_NAMETOOLONG;
            kmemcpy(parent_path, path, (size_t)parent_len);
            parent_path[parent_len] = '\0';
            *parent_out = vfs_find(parent_path);
        }
        *name_out = slash + 1;
    } else {
        *parent_out = vfs_find("/");
        *name_out = path;
    }
    const char* name=*name_out;
    if (!*name || kstrlen(name)>=VFS_MAX_NAME || !kstrcmp(name,".") || !kstrcmp(name,".."))
        return ERR_INVAL;
    return *parent_out && ((*parent_out)->flags & OP_FILE_DIRECTORY) ? 0 : ERR_NOENT;
}

int vfs_rename(const char* oldpath, const char* newpath) {
    if (!oldpath || !newpath) return -1;
    vfs_node_t* old_parent;
    vfs_node_t* new_parent;
    const char* old_name;
    const char* new_name;
    if (split_path(oldpath, &old_parent, &old_name) < 0) return -1;
    if (split_path(newpath, &new_parent, &new_name) < 0) return -1;
    if (old_parent->fs != new_parent->fs || vfs_access_check(old_parent, 1) ||
        vfs_access_check(new_parent, 1))
        return ERR_PERM;
    if (old_parent->fs && old_parent->fs->ops && old_parent->fs->ops->rename) {
        if (mutex_lock(&vfs_create_lock, (uint64_t)-1) != ERR_OK) return ERR_BUSY;
        int ret = old_parent->fs->ops->rename(old_parent, old_name, new_parent, new_name);
        if (ret >= 0) dentry_clear();
        mutex_unlock(&vfs_create_lock);
        if (ret >= 0) publish_name_change(OP_FS_RENAME, oldpath, newpath);
        return ret;
    }
    return -1;
}

int vfs_link(const char* target, const char* linkpath) {
    if (!target || !linkpath) return -1;
    vfs_node_t* target_node = vfs_find(target);
    if (!target_node || (target_node->flags & 1)) return -1;
    vfs_node_t* parent;
    const char* name;
    if (split_path(linkpath, &parent, &name) < 0) return -1;
    if (parent->fs != target_node->fs || vfs_access_check(parent, 1) != 0)
        return ERR_PERM;
    if (parent->fs && parent->fs->ops && parent->fs->ops->link) {
        if (mutex_lock(&vfs_create_lock, (uint64_t)-1) != ERR_OK) return ERR_BUSY;
        int ret = parent->fs->ops->link(parent, name, target_node);
        if (ret >= 0) dentry_clear();
        mutex_unlock(&vfs_create_lock);
        if (ret >= 0) publish_name_change(OP_FS_LINK, target, linkpath);
        return ret;
    }
    return -1;
}

int vfs_symlink(const char* target, const char* linkpath) {
    if (!target || !linkpath) return -1;
    vfs_node_t* parent;
    const char* name;
    if (split_path(linkpath, &parent, &name) < 0) return -1;
    if (vfs_access_check(parent, 1) != 0) return ERR_PERM;
    if (parent->fs && parent->fs->ops && parent->fs->ops->symlink) {
        int ret = parent->fs->ops->symlink(parent, name, target);
        if (ret >= 0) publish_name_change(OP_FS_SYMLINK, NULL, linkpath);
        return ret;
    }
    return -1;
}

int vfs_readlink(const char* path, char* buf, uint64_t size) {
    if (!path || !buf) return -1;
    vfs_node_t* node = vfs_find_nofollow(path);
    if (!node) return -1;
    if (node->fs && node->fs->ops && node->fs->ops->readlink)
        return node->fs->ops->readlink(node, buf, size);
    return -1;
}

uint64_t vfs_poll_cookie(int fd,const vfs_node_t* exclude_fs) {
    if (fd<0 || fd>=VFS_MAX_FDS) return 0;
    cpu_flags_t flags;
    spinlock_acquire(&vfs_global_lock,&flags);
    vfs_fd_t* f=&vfs_get_fd_table()[fd];
    uint64_t cookie=0;
    if (f->used && f->node && (!exclude_fs || f->node->fs!=exclude_fs->fs)) {
        if (!f->open_cookie) f->open_cookie=++open_serial;
        cookie=f->open_cookie;
    }
    spinlock_release(&vfs_global_lock,flags);
    return cookie;
}

int vfs_poll_matches(int fd,uint64_t cookie) {
    if (!cookie || fd<0 || fd>=VFS_MAX_FDS) return 0;
    cpu_flags_t flags;
    spinlock_acquire(&vfs_global_lock,&flags);
    const vfs_fd_t* f=&vfs_get_fd_table()[fd];
    int match=f->used && f->node && f->open_cookie==cookie;
    spinlock_release(&vfs_global_lock,flags);
    return match;
}

const void* vfs_poll_source(int fd,uint64_t cookie) {
    if (fd<0 || fd>=VFS_MAX_FDS || !cookie) return NULL;
    cpu_flags_t flags;
    spinlock_acquire(&vfs_global_lock,&flags);
    const vfs_fd_t* f=&vfs_get_fd_table()[fd];
    vfs_node_t* node=f->used && f->open_cookie==cookie?f->node:NULL;
    vfs_file_ops_t* ops=node && node->fs?node->fs->ops:NULL;
    const void* source=NULL;
    if (ops && ops->poll_identity) source=ops->poll_identity(node);
    else if (ops && ops->poll_driven) source=node->private_data;
    else if (ops && !ops->poll && !(node->flags&OP_FILE_DIRECTORY))
        source=node; /* synchronous regular files are ready independently of writes */
    spinlock_release(&vfs_global_lock,flags);
    return source;
}

int vfs_poll_expected(int fd,uint64_t cookie,int events,int* revents,uint64_t* epochs) {
    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock, &irq);
    vfs_fd_t* table = vfs_get_fd_table();
    if (fd < 0 || fd >= VFS_MAX_FDS || !table[fd].used || !table[fd].node ||
        (cookie && table[fd].open_cookie!=cookie)) {
        spinlock_release(&vfs_global_lock, irq);
        *revents = POLLNVAL;
        return ERR_BADFD;
    }
    vfs_node_t* node=table[fd].node;
    int mode=table[fd].flags&3;
    if (mode==O_RDONLY) events&=~POLLOUT;
    if (mode==O_WRONLY) events&=~POLLIN;
    __sync_fetch_and_add(&node->refcount,1);
    spinlock_release(&vfs_global_lock, irq);
    vfs_file_ops_t* ops = node->fs ? node->fs->ops : NULL;
    int result = 0;
    if (ops && ops->poll) {
        if (!epochs) result=ops->poll(node,events,revents);
        else if (ops->poll_edge) result=ops->poll_edge(node,events,revents,epochs);
        else { *revents=0; result=ERR_NOSYS; }
    } else if (ops && !(node->flags&OP_FILE_DIRECTORY)) {
        *revents=((ops->read?POLLIN:0)|(ops->write?POLLOUT:0))&events;
        if (epochs) { epochs[VFS_POLL_READ]=1; epochs[VFS_POLL_WRITE]=1; epochs[VFS_POLL_TERMINAL]=0; }
    } else {
        *revents=0;
        if (epochs) result=ERR_NOSYS;
    }
    vfs_put_node(node);
    return result;
}

int vfs_poll(int fd, int events, int* revents) {
    return vfs_poll_expected(fd,0,events,revents,NULL);
}

int vfs_poll_edge(int fd, int events, int* revents, uint64_t epochs[VFS_POLL_EPOCHS]) {
    if (!epochs) return ERR_INVAL;
    return vfs_poll_expected(fd,0,events,revents,epochs);
}

int vfs_ioctl(int fd,uint64_t request,void* argp) {
    cpu_flags_t irq;
    spinlock_acquire(&vfs_global_lock,&irq);
    vfs_fd_t* table=vfs_get_fd_table();
    if (fd<0 || fd>=VFS_MAX_FDS || !table[fd].used || !table[fd].node) {
        spinlock_release(&vfs_global_lock,irq);
        return ERR_BADFD;
    }
    vfs_node_t* node=table[fd].node;
    __sync_fetch_and_add(&node->refcount,1);
    spinlock_release(&vfs_global_lock,irq);
    int rc=ERR_NOSYS;
    if (node->fs && node->fs->ops && node->fs->ops->ioctl)
        rc=node->fs->ops->ioctl(node,request,argp);
    vfs_put_node(node);
    return rc;
}
