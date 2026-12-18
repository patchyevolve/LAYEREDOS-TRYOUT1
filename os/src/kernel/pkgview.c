/* One selector controls the entire published package-owned tree. */
#include "kernel.h"
#include "vfs.h"
#include "kmalloc.h"
#include "pkgview.h"
#include "pkg_system_store.h"

static vfs_fs_t fs;
static vfs_node_t root, active;
static uint64_t writer_pid;
static unsigned cold_seq, viewed_seq;
static struct pkg_selection cold_banks[2];

int64_t pkgview_writer(uint64_t pid, unsigned op, unsigned generation) {
    if (!pid) return ERR_PERM;
    if (op == PKG_WRITER_ACQUIRE)
        return __sync_bool_compare_and_swap(&writer_pid, 0, pid) ? ERR_OK : ERR_BUSY;
    if (op == PKG_WRITER_RELEASE)
        return __sync_bool_compare_and_swap(&writer_pid, pid, 0) ? ERR_OK : ERR_PERM;
    if (op == PKG_WRITER_BOOT_SEQ) return (int64_t)cold_seq;
    if (op == PKG_WRITER_CAN_REUSE) {
        if (__atomic_load_n(&writer_pid, __ATOMIC_ACQUIRE) != pid) return ERR_PERM;
        return generation > __atomic_load_n(&viewed_seq, __ATOMIC_ACQUIRE);
    }
    if (op == PKG_WRITER_CAN_PRUNE) {
        if (__atomic_load_n(&writer_pid, __ATOMIC_ACQUIRE) != pid) return ERR_PERM;
        if (!generation || generation > cold_seq) return 0;
        for (unsigned i = 0; i < 2; ++i)
            if (generation == cold_banks[i].active || generation == cold_banks[i].previous)
                return 0;
        return 1;
    }
    return ERR_INVAL;
}

void pkgview_drop_writer(uint64_t pid) {
    if (pid) (void)__sync_bool_compare_and_swap(&writer_pid, pid, 0);
}

static int trusted(const char* path, unsigned kind) {
    vfs_node_t* n = vfs_find_nofollow(path);
    vfs_stat_t st;
    return n && n->fs && n->fs != &fs && n->fs->ops && n->fs->ops->stat &&
           !n->fs->ops->stat(n, &st) && !st.uid && !(st.mode & 022) &&
           (st.flags & (OP_FILE_DIRECTORY | VFS_FLAG_SYMLINK)) == kind;
}

static int read_legacy(struct pkg_selection* out) {
    *out = (struct pkg_selection){0};
    if (!vfs_find_nofollow(PKG_SYS_SWITCH)) return 0;
    if (!trusted(PKG_SYS_SWITCH, 0)) return -1;
    int fd = vfs_open(PKG_SYS_SWITCH, O_RDONLY);
    if (fd < 0) return -1;
    int64_t bytes = vfs_lseek(fd, 0, VFS_SEEK_END);
    char* record = kmalloc(PKG_SEL_BLOCK);
    int result = -1;
    if (record && bytes >= 0 && bytes <= PKG_SEL_MAX * PKG_SEL_BLOCK) {
        unsigned blocks = (unsigned)bytes / PKG_SEL_BLOCK;
        /* Live publication can race the read of the newest block. If
         * its checksum is not yet valid, use the previous committed view. */
        for (unsigned skip = 0; skip < 2 && skip < blocks; skip++) {
            unsigned n = blocks - skip;
            int64_t offset = (int64_t)(n - 1) * PKG_SEL_BLOCK;
            struct pkg_selection test;
            if (vfs_lseek(fd, offset, VFS_SEEK_SET) == offset &&
                vfs_read(fd, record, PKG_SEL_BLOCK) == PKG_SEL_BLOCK &&
                !pkg_sel_decode(record, n, &test) && test.active != PKG_SEL_LEGACY &&
                test.previous != PKG_SEL_LEGACY) {
                *out = test;
                result = 0;
                break;
            }
        }
        if (result && blocks <= 1) result = 0;
    }
    if (record) kfree(record);
    vfs_close(fd);
    return result;
}

static int read_selected(struct pkg_selection* out, struct pkg_selection banks[2]) {
    *out = (struct pkg_selection){0};
    banks[0] = banks[1] = *out;
    char* record = kmalloc(PKG_SEL_BLOCK);
    if (!record) return -1;
    for (unsigned parity = 0; parity < 2; ++parity) {
        const char* path = pkg_sys_slot(parity);
        if (!trusted(path, 0)) continue;
        int fd = vfs_open(path, O_RDONLY);
        if (fd < 0) continue;
        struct pkg_selection state;
        if (vfs_lseek(fd, 0, VFS_SEEK_END) == PKG_SEL_BLOCK &&
            vfs_lseek(fd, 0, VFS_SEEK_SET) == 0 &&
            vfs_read(fd, record, PKG_SEL_BLOCK) == PKG_SEL_BLOCK &&
            !pkg_sys_decode(record, parity, &state)) {
            banks[parity] = state;
            if (state.seq > out->seq) *out = state;
        }
        vfs_close(fd);
    }
    kfree(record);
    /* The predecessor log remains a fallback until the first bank commits. */
    if (!out->seq) {
        int result = read_legacy(out);
        if (!result) banks[out->seq & 1U] = *out;
        return result;
    }
    return 0;
}

static int trusted_store(void) {
    return trusted("/var", OP_FILE_DIRECTORY) && trusted("/var/pkg", OP_FILE_DIRECTORY) &&
           trusted(PKG_SYS_ROOT, OP_FILE_DIRECTORY);
}

static int view_readlink(vfs_node_t* n, char* buffer, uint64_t size) {
    if (n != &active) return ERR_INVAL;
    if (!trusted_store()) return ERR_NOENT;
    struct pkg_selection selection, banks[2];
    if (read_selected(&selection, banks)) return ERR_IO;
    char generation[sizeof PKG_SYS_ROOT + 10];
    char checked[sizeof generation + 8], data[sizeof PKG_SYS_COMPLETE];
    pkg_sys_generation(selection.active, generation);
    if (!trusted(generation, OP_FILE_DIRECTORY)) return ERR_NOENT;
    kmemcpy(checked, generation, sizeof generation);
    kmemcpy(checked + sizeof generation - 1, "/ready", 7);
    if (!trusted(checked, 0)) return ERR_NOENT;
    int fd = vfs_open(checked, O_RDONLY);
    if (fd < 0) return ERR_NOENT;
    int64_t got = vfs_read(fd, data, sizeof data);
    vfs_close(fd);
    if (got != sizeof data - 1 || kmemcmp(data, PKG_SYS_COMPLETE, sizeof data - 1))
        return ERR_IO;
    kmemcpy(checked + sizeof generation - 1, "/tree", 6);
    if (!trusted(checked, OP_FILE_DIRECTORY)) return ERR_NOENT;
    unsigned len = kstrlen(checked);
    if (size <= len) return ERR_INVAL;
    unsigned old = __atomic_load_n(&viewed_seq, __ATOMIC_ACQUIRE);
    while (old < selection.seq &&
           !__atomic_compare_exchange_n(&viewed_seq, &old, selection.seq, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { }
    kmemcpy(buffer, checked, len + 1);
    return (int)len;
}

static int view_readdir(vfs_node_t* node, uint32_t i, vfs_node_t** out) {
    if (node != &root || i) return ERR_NOENT;
    *out = &active;
    return 0;
}

static int view_stat(vfs_node_t* node, vfs_stat_t* st) {
    kmemset(st, 0, sizeof *st);
    st->flags = node->flags;
    st->mode = node == &root ? 0555 : 0444;
    st->inode = node == &root ? 1 : 2;
    return 0;
}

static vfs_file_ops_t ops = {.readlink=view_readlink,.readdir=view_readdir,.stat=view_stat};

err_t pkgview_mount(void) {
    if (vfs_find_nofollow(PKG_SYS_VIEW)) return ERR_EXIST;
    kmemcpy(fs.name, "pkgview", sizeof "pkgview");
    fs.root = &root;
    fs.ops = &ops;
    fs.mappable=1;
    fs.read_only = 1;
    kmemcpy(root.name, "pkg-view", sizeof "pkg-view");
    root.mode = 0555;
    root.flags = OP_FILE_DIRECTORY;
    root.fs = &fs;
    kmemcpy(active.name, "active", sizeof "active");
    active.mode = 0444;
    active.flags = VFS_FLAG_SYMLINK;
    active.fs = &fs;
    err_t error = vfs_mount(PKG_SYS_VIEW, &fs);
    /* Before any userspace can open a path in a retired generation. */
    if (!error && trusted_store()) {
        struct pkg_selection startup;
        if (!read_selected(&startup, cold_banks)) cold_seq = viewed_seq = startup.seq;
    }
    return error;
}
