#include "kernel.h"
#include "sfs.h"
#include "block.h"
#include "journal.h"
#include "fsck.h"
#include "pmm.h"
#include "kmalloc.h"
#include "hal.h"
#include "sync.h"
#include "process.h"

static int sfs_blocks_for_inodes(uint32_t count) {
    return (count + SFS_INODES_PER_BLOCK - 1) / SFS_INODES_PER_BLOCK;
}

static int sfs_blocks_for_bmap(uint32_t bits) {
    return (bits + SFS_BLOCK_SIZE * 8 - 1) / (SFS_BLOCK_SIZE * 8);
}

static uint32_t sfs_sb_checksum(const sfs_superblock_t* sb) {
    uint32_t c = 0;
    const uint32_t* p = (const uint32_t*)sb;
    for (uint32_t i = 0; i < sizeof(sfs_superblock_t) / sizeof(uint32_t); i++)
        c ^= p[i];
    return c;
}

static int sfs_sb_verify(const sfs_superblock_t* sb) {
    if (!SFS_VALID_MAGIC(sb->magic)) return 0;
    uint32_t stored = sb->checksum;
    ((sfs_superblock_t*)sb)->checksum = 0;
    int ok = (sfs_sb_checksum(sb) == stored);
    ((sfs_superblock_t*)sb)->checksum = stored;
    return ok;
}

static void sfs_sb_finalize(sfs_superblock_t* sb) {
    sb->checksum = 0;
    sb->checksum = sfs_sb_checksum(sb);
}

static err_t sfs_read_block(sfs_fs_t* fs, uint32_t block, void* buf) {
    return block_read(fs->bdev, block, 1, buf);
}

/* Journal-aware metadata write — logs then caches the write */
static err_t sfs_write_meta(sfs_fs_t* fs, uint32_t block, const void* buf) {
    if (fs->journal_failed) return ERR_IO;
    err_t e = ERR_OK;
    if (fs->journal_active) {
        e = journal_log(fs->bdev, fs->journal_start,
                        (uint32_t)fs->journal_seq, block, buf);
        if (e == ERR_NOSPACE) {
            e = journal_commit(fs->bdev, fs->journal_start, (uint32_t)fs->journal_seq);
            if (!e) e = journal_checkpoint(fs->bdev, fs->journal_start);
            uint32_t new_seq;
            if (!e) e = journal_start_txn(fs->bdev, fs->journal_start, &new_seq);
            if (!e) {
                fs->journal_seq = (int)new_seq;
                e = journal_log(fs->bdev, fs->journal_start, new_seq, block, buf);
            }
        }
    }
    if (!e) e = block_write(fs->bdev, block, 1, buf);
    if (e && fs->journal_active) fs->journal_failed = 1;
    return e;
}

/* Explicit outer transaction: helpers never reacquire journal_lock.
 * VFS namespace and SFS append locks may precede it; bitmap/cache locks
 * may follow it. No spinlock is held across acquisition or media I/O here. */
static err_t sfs_begin_op(sfs_fs_t* fs) {
    err_t err = mutex_lock(&fs->journal_lock, (uint64_t)-1);
    if (err) return err;
    if (fs->journal_failed) { mutex_unlock(&fs->journal_lock); return ERR_IO; }
    if (fs->journal_active) {
        uint32_t seq;
        err = journal_start_txn(fs->bdev, fs->journal_start, &seq);
        if (err) { mutex_unlock(&fs->journal_lock); return err; }
        fs->journal_seq = (int)seq;
    }
    return ERR_OK;
}

/* Preserve success payloads and ordinary errors, but never report success
 * after failed publication. A quarantined mount cannot start another
 * transaction; this is not rollback and does not change on-disk replay. */
static int64_t sfs_end_op(sfs_fs_t* fs, int64_t result) {
    err_t err = ERR_OK;
    if (fs->journal_active) {
        if (result == ERR_IO) fs->journal_failed = 1;
        if (fs->journal_failed) {
            err = ERR_IO;
        } else {
            err = journal_commit(fs->bdev, fs->journal_start, (uint32_t)fs->journal_seq);
            if (!err) err = journal_checkpoint(fs->bdev, fs->journal_start);
            if (err) fs->journal_failed = 1;
        }
    }
    mutex_unlock(&fs->journal_lock);
    return err ? err : result;
}

/* Keep the hint under the same lock as bitmap mutation. Sequential writes
 * must not reread the entire occupied prefix for every newly allocated sector. */
static int sfs_bmap_alloc(sfs_fs_t* fs, uint32_t bmap_start, uint32_t total,
                          uint32_t* hint) {
    const uint32_t per_sector = SFS_BLOCK_SIZE * 8;
    mutex_lock(&fs->bmap_lock, (uint64_t)-1);
    uint8_t buf[SFS_BLOCK_SIZE];
    uint32_t first = hint ? *hint : 0;
    int result = ERR_NOSPACE;
    for (uint32_t b = first / per_sector; b < (uint32_t)sfs_blocks_for_bmap(total); b++) {
        err_t e = sfs_read_block(fs, bmap_start + b, buf);
        if (e) { result = e; break; }
        const uint32_t base = b * per_sector;
        const uint32_t valid = total - base < per_sector ? total - base : per_sector;
        const uint32_t skip = first > base ? first - base : 0;
        for (uint32_t byte = skip / 8; byte < (valid + 7) / 8; byte++) {
            unsigned mask = (unsigned)(uint8_t)~buf[byte];
            if (byte == skip / 8) mask &= 0xffU << (skip % 8);
            if (!mask) continue;
            uint32_t bit = byte * 8 + (uint32_t)__builtin_ctz(mask);
            if (bit >= valid) break;
            buf[byte] |= (uint8_t)(1U << (bit % 8));
            e = sfs_write_meta(fs, bmap_start + b, buf);
            result = e ? e : (int)(base + bit);
            if (!e && hint) {
                uint32_t idx = base + bit;
                *hint = idx + 1;
                if (fs->block_owner && idx < fs->block_owner_count) {
                    if (fs->block_owner[idx / 8] & (1U << (idx % 8)))
                        kprintf("[SFS] WARN: block idx %u already marked allocated\n", idx);
                    fs->block_owner[idx / 8] |= 1U << (idx % 8);
                }
            }
            goto done;
        }
    }
    if (hint && result == ERR_NOSPACE) *hint = total;
done:
    mutex_unlock(&fs->bmap_lock);
    return result;
}

static void sfs_bmap_free(sfs_fs_t* fs, uint32_t bmap_start, uint32_t idx) {
    mutex_lock(&fs->bmap_lock, (uint64_t)-1);
    uint32_t block = idx / (SFS_BLOCK_SIZE * 8);
    uint32_t bit = idx % (SFS_BLOCK_SIZE * 8);
    uint8_t buf[SFS_BLOCK_SIZE];
    if (sfs_read_block(fs, bmap_start + block, buf) != ERR_OK) {
        if (fs->journal_active) fs->journal_failed = 1;
        mutex_unlock(&fs->bmap_lock);
        return;
    }
    buf[bit / 8] &= ~(1 << (bit % 8));
    if (sfs_write_meta(fs, bmap_start + block, buf) == ERR_OK &&
        bmap_start == fs->sb.block_bmap_start) {
        if (idx < fs->data_alloc_hint) fs->data_alloc_hint = idx;
        if (fs->block_owner && idx < fs->block_owner_count) {
            if (!(fs->block_owner[idx / 8] & (1U << (idx % 8))))
                kprintf("[SFS] WARN: freeing already free block idx %u\n", idx);
            fs->block_owner[idx / 8] &= ~(1U << (idx % 8));
        }
    }
    mutex_unlock(&fs->bmap_lock);
}

static int sfs_alloc_inode(sfs_fs_t* fs) {
    int idx = sfs_bmap_alloc(fs, fs->sb.inode_bmap_start, fs->sb.total_inodes, NULL);
    if (idx < 0) return idx;
    sfs_inode_t inode;
    kmemset(&inode, 0, sizeof(inode));
    err_t err = sfs_write_inode(fs, idx, &inode);
    if (err) {
        sfs_bmap_free(fs, fs->sb.inode_bmap_start, (uint32_t)idx);
        return err;
    }
    return idx;
}

static void sfs_free_inode(sfs_fs_t* fs, int idx) {
    if (idx < 0) return;
    sfs_bmap_free(fs, fs->sb.inode_bmap_start, (uint32_t)idx);
}

static int sfs_alloc_block(sfs_fs_t* fs) {
    uint32_t total_data = fs->sb.total_blocks - fs->sb.data_start;
    int idx = sfs_bmap_alloc(fs, fs->sb.block_bmap_start, total_data, &fs->data_alloc_hint);
    if (idx < 0) return idx;
    return (int)(fs->sb.data_start + idx);
}

static void sfs_free_block(sfs_fs_t* fs, uint32_t block) {
    if (block < fs->sb.data_start || block >= fs->sb.total_blocks) return;
    uint32_t idx = block - fs->sb.data_start;
    sfs_bmap_free(fs, fs->sb.block_bmap_start, idx);
}

static void sfs_init_block_owner(sfs_fs_t* fs) {
    uint32_t tdb = fs->sb.total_blocks - fs->sb.data_start;
    if (fs->block_owner) kfree(fs->block_owner);
    fs->data_alloc_hint = 0;
    uint32_t blocks = (uint32_t)sfs_blocks_for_bmap(tdb);
    fs->block_owner_count = tdb;
    fs->block_owner = kmalloc(blocks * SFS_BLOCK_SIZE);
    if (!fs->block_owner) { fs->block_owner_count = 0; return; }

    /* Journal recovery is complete and this mount has no active writers.
     * Read the diagnostic tracker in batches; keep just one bit per sector. */
    for (uint32_t b = 0; b < blocks; ) {
        uint8_t n = blocks - b > 32 ? 32 : (uint8_t)(blocks - b);
        if (fs->bdev->read(fs->bdev, fs->sb.block_bmap_start + b, n,
                           fs->block_owner + b * SFS_BLOCK_SIZE) != ERR_OK) {
            kfree(fs->block_owner);
            fs->block_owner = NULL;
            fs->block_owner_count = 0;
            return;
        }
        b += n;
    }
}

void sfs_inode_decode(uint32_t magic, const uint8_t* sector, unsigned slot, sfs_inode_t* inode) {
    kmemcpy(inode, sector + slot * SFS_DISK_INODE_SIZE, SFS_DISK_INODE_SIZE);
    inode->uid = inode->gid = 0;
    if (magic == SFS_MAGIC_OWNERS) {
        const uint8_t* owner = sector + SFS_OWNER_TABLE_OFFSET + slot * 8;
        kmemcpy(&inode->uid, owner, 4);
        kmemcpy(&inode->gid, owner + 4, 4);
    }
}

void sfs_inode_encode(uint32_t magic, uint8_t* sector, unsigned slot, const sfs_inode_t* inode) {
    kmemcpy(sector + slot * SFS_DISK_INODE_SIZE, inode, SFS_DISK_INODE_SIZE);
    if (magic == SFS_MAGIC_OWNERS) {
        uint8_t* owner = sector + SFS_OWNER_TABLE_OFFSET + slot * 8;
        kmemcpy(owner, &inode->uid, 4);
        kmemcpy(owner + 4, &inode->gid, 4);
    }
}

err_t sfs_read_inode(sfs_fs_t* fs, int inum, sfs_inode_t* inode) {
    if (inum < 0 || (uint32_t)inum >= fs->sb.total_inodes) return ERR_INVAL;
    uint32_t block = fs->sb.inode_table_start + inum / SFS_INODES_PER_BLOCK;
    uint32_t off = inum % SFS_INODES_PER_BLOCK;
    uint8_t buf[SFS_BLOCK_SIZE];
    err_t e = sfs_read_block(fs, block, buf);
    if (e) return e;
    sfs_inode_decode(fs->sb.magic, buf, off, inode);
    return ERR_OK;
}

err_t sfs_write_inode(sfs_fs_t* fs, int inum, const sfs_inode_t* inode) {
    if (inum < 0 || (uint32_t)inum >= fs->sb.total_inodes) return ERR_INVAL;
    if (fs->sb.magic != SFS_MAGIC_OWNERS && (inode->uid || inode->gid)) return ERR_NOSYS;
    uint32_t block = fs->sb.inode_table_start + inum / SFS_INODES_PER_BLOCK;
    uint32_t off = inum % SFS_INODES_PER_BLOCK;
    uint8_t buf[SFS_BLOCK_SIZE];
    err_t e = sfs_read_block(fs, block, buf);
    if (e) return e;
    sfs_inode_encode(fs->sb.magic, buf, off, inode);
    return sfs_write_meta(fs, block, buf);
}

err_t sfs_read_data(sfs_fs_t* fs, uint32_t block, void* buf) {
    return sfs_read_block(fs, block, buf);
}

static int sfs_valid_data_block(const sfs_fs_t* fs, uint32_t ptr) {
    return ptr >= fs->sb.data_start && ptr < fs->sb.total_blocks;
}

/* Each level consumes seven bits of the logical block number. A new
 * subtree is initialized bottom-up, and is not linked on ENOSPC. */
static int sfs_tree_get(sfs_fs_t* fs, uint32_t* root, unsigned depth,
                        uint32_t logical, int create) {
    if (!depth) {
        if (*root) return sfs_valid_data_block(fs, *root) ? (int)*root : ERR_IO;
        if (!create) return ERR_NOENT;
        int block = sfs_alloc_block(fs);
        if (block < 0) return block;
        uint8_t zero[SFS_BLOCK_SIZE];
        kmemset(zero, 0, sizeof(zero));
        err_t err = sfs_write_meta(fs, (uint32_t)block, zero);
        if (err) { sfs_free_block(fs, (uint32_t)block); return err; }
        *root = (uint32_t)block;
        return block;
    }

    uint32_t ptrs[SFS_INDIRECT_PTRS];
    uint32_t branch = *root;
    if (branch) {
        if (!sfs_valid_data_block(fs, branch)) return ERR_IO;
        err_t err = sfs_read_data(fs, branch, ptrs);
        if (err) return err;
    } else {
        if (!create) return ERR_NOENT;
        int block = sfs_alloc_block(fs);
        if (block < 0) return block;
        branch = (uint32_t)block;
        kmemset(ptrs, 0, sizeof(ptrs));
    }

    unsigned shift = 7 * (depth - 1);
    unsigned index = logical >> shift;
    uint32_t old = ptrs[index];
    int data = sfs_tree_get(fs, &ptrs[index], depth - 1,
                            logical & ((1U << shift) - 1), create);
    if (data < 0) {
        if (!*root) sfs_free_block(fs, branch);
        return data;
    }
    if (old != ptrs[index]) {
        err_t err = sfs_write_meta(fs, branch, ptrs);
        if (err) {
            /* Do not recycle an uncertain write: recovery may replay it. */
            return err;
        }
    }
    *root = branch;
    return data;
}

int sfs_inode_get_block(sfs_fs_t* fs, sfs_inode_t* inode, uint32_t file_block, int create) {
    if (file_block >= SFS_MAX_BLOCKS(fs->sb.magic)) return ERR_NOSPACE;
    uint32_t root, start;
    unsigned depth;
    if (file_block < SFS_DIRECT_BLOCKS) {
        root = inode->direct[file_block];
        start = file_block;
        depth = 0;
    } else if (file_block < SFS_DINDIRECT_START) {
        root = inode->indirect;
        start = SFS_INDIRECT_START;
        depth = 1;
    } else if (file_block < SFS_TINDIRECT_START) {
        root = inode->double_indirect;
        start = SFS_DINDIRECT_START;
        depth = 2;
    } else {
        root = inode->triple_indirect;
        start = SFS_TINDIRECT_START;
        depth = 3;
    }
    int result = sfs_tree_get(fs, &root, depth, file_block - start, create);
    if (result >= 0 && create) {
        switch (depth) {
        case 0: inode->direct[file_block] = root; break;
        case 1: inode->indirect = root; break;
        case 2: inode->double_indirect = root; break;
        case 3: inode->triple_indirect = root; break;
        }
    }
    return result;
}

static err_t sfs_read_block_data(sfs_fs_t* fs, sfs_inode_t* inode, uint32_t target_block, uint32_t file_off, void* buf, uint32_t count) {
    uint8_t tmp[SFS_BLOCK_SIZE];
    err_t e = sfs_read_data(fs, target_block, tmp);
    if (e) return e;
    uint32_t copy = count;
    if (file_off + copy > inode->size) copy = inode->size - file_off;
    kmemcpy(buf, tmp + file_off, copy);
    return ERR_OK;
}

static err_t sfs_write_block_data(sfs_fs_t* fs, sfs_inode_t* inode, uint32_t target_block, uint32_t file_off, const void* buf, uint32_t count) {
    uint8_t tmp[SFS_BLOCK_SIZE];
    if (count < SFS_BLOCK_SIZE) {
        err_t e = sfs_read_data(fs, target_block, tmp);
        if (e) return e;
    }
    kmemcpy(tmp + file_off, buf, count);
    return sfs_write_meta(fs, target_block, tmp);
}

/* VFS operations - forward declarations */
static int sfs_vfs_create(vfs_node_t* dir, const char* name, int is_dir);
static int sfs_vfs_unlink(vfs_node_t* dir, const char* name);

typedef struct sfs_file {
    sfs_fs_t* fs;
    int inum;
    sfs_inode_t inode;
    uint32_t offset;
} sfs_file_t;

/* Helper: load a temporary sfs_file_t from node->inode when private_data is NULL */
static int sfs_temp_load(vfs_node_t* node, sfs_file_t* tmp) {
    sfs_fs_t* fs = (sfs_fs_t*)((uint64_t)node->fs - __builtin_offsetof(sfs_fs_t, vfs_fs));
    kmemset(tmp, 0, sizeof(*tmp));
    tmp->fs = fs;
    tmp->inum = (int)node->inode;
    return sfs_read_inode(fs, tmp->inum, &tmp->inode);
}

static void sfs_file_destructor(void* p) { if (p) kfree(p); }

static int sfs_vfs_open(vfs_node_t* node) {
    if (!node) return -1;
    if (!node->private_data && node->inode) {
        sfs_file_t* f = kmalloc(sizeof(sfs_file_t));
        if (!f) return -1;
        f->fs = (sfs_fs_t*)((uint64_t)node->fs - __builtin_offsetof(sfs_fs_t, vfs_fs));
        f->inum = (int)node->inode;
        f->offset = 0;
        sfs_read_inode(f->fs, f->inum, &f->inode);
        node->private_data = f;
        node->destructor = sfs_file_destructor;
    }
    return 0;
}

static int sfs_vfs_close(vfs_node_t* node) {
    (void)node;
    return 0;
}

static int64_t sfs_vfs_read(vfs_node_t* node, void* buf, uint64_t count, uint64_t offset) {
    sfs_file_t* f = (sfs_file_t*)node->private_data;
    if (!f) return -1;

    uint64_t remain = f->inode.size > offset ? f->inode.size - offset : 0;
    if (count > remain) count = remain;
    if (count == 0) return 0;

    err_t error = ERR_OK;
    uint64_t done = 0;
    while (done < count) {
        uint32_t file_block = (uint32_t)((offset + done) / SFS_BLOCK_SIZE);
        uint32_t block_off = (uint32_t)((offset + done) % SFS_BLOCK_SIZE);
        uint32_t chunk = SFS_BLOCK_SIZE - block_off;
        if (chunk > count - done) chunk = (uint32_t)(count - done);

        int phys = sfs_inode_get_block(f->fs, &f->inode, file_block, 0);
        if (phys == ERR_NOENT) {
            kmemset((uint8_t*)buf + done, 0, chunk);
        } else {
            error = phys < 0 ? phys :
                sfs_read_block_data(f->fs, &f->inode, (uint32_t)phys, block_off,
                                    (uint8_t*)buf + done, chunk);
            if (error) break;
        }
        done += chunk;
    }
    /* SFS reads are noatime. Writing a read-side cached inode can
     * overwrite size/block metadata committed by a concurrent writer. */
    return done ? (int64_t)done : error;
}

/* Caller owns the mount journal transaction, including synthetic writes
 * used to append dirents and populate symlink data. */
static int64_t sfs_write_in_op(vfs_node_t* node, const void* buf, uint64_t count, uint64_t offset) {
    sfs_file_t* f = (sfs_file_t*)node->private_data;
    if (!f) return ERR_INVAL;
    if (!count) return 0;
    const uint64_t max_size = (uint64_t)SFS_MAX_BLOCKS(f->fs->sb.magic) * SFS_BLOCK_SIZE;
    if (offset >= max_size) return ERR_NOSPACE;

    err_t error = ERR_OK;
    uint64_t done = 0;
    while (done < count && offset + done < max_size) {
        uint32_t file_block = (uint32_t)((offset + done) / SFS_BLOCK_SIZE);
        uint32_t block_off = (uint32_t)((offset + done) % SFS_BLOCK_SIZE);
        uint32_t chunk = SFS_BLOCK_SIZE - block_off;
        if (chunk > count - done) chunk = (uint32_t)(count - done);

        int phys = sfs_inode_get_block(f->fs, &f->inode, file_block, 1);
        if (phys < 0) { error = (err_t)phys; break; }

        error = sfs_write_block_data(f->fs, &f->inode, (uint32_t)phys,
                                      block_off, (const uint8_t*)buf + done, chunk);
        if (error) break;
        done += chunk;
    }

    if (error == ERR_IO) return error;

    /* Do not advance EOF for an unsuccessful write after a seek. Persist
     * any pointer metadata already allocated and report short progress. */
    if (done && offset + done > f->inode.size)
        f->inode.size = (uint32_t)(offset + done);
    f->inode.mtime = (uint32_t)hal_timer_get_ticks();
    err_t save = sfs_write_inode(f->fs, f->inum, &f->inode);
    node->size = f->inode.size;
    if (save) return save;
    return done ? (int64_t)done : error ? error : ERR_NOSPACE;
}

static int64_t sfs_vfs_write(vfs_node_t* node, const void* buf, uint64_t count, uint64_t offset) {
    sfs_file_t* f = (sfs_file_t*)node->private_data;
    if (!f) return ERR_INVAL;
    if (!count) return 0;
    if (f->inode.type != SFS_TYPE_FILE) return ERR_INVAL;
    err_t err = sfs_begin_op(f->fs);
    if (err) return err;
    int64_t result = sfs_write_in_op(node, buf, count, offset);
    return sfs_end_op(f->fs, result);
}

/* Independent opens cache separate inode copies. Choose EOF and write
 * under a single mount-scoped lock so appenders cannot overwrite each other. */
static int64_t sfs_vfs_append(vfs_node_t* node, const void* buf,
                              uint64_t count, uint64_t* offset) {
    sfs_file_t* f = (sfs_file_t*)node->private_data;
    if (!f) return ERR_INVAL;
    if (!count) return 0;
    err_t err = mutex_lock(&f->fs->append_lock, (uint64_t)-1);
    if (err) return err;
    err = sfs_read_inode(f->fs, f->inum, &f->inode);
    int64_t ret = err;
    if (!err) {
        if (f->inode.type != SFS_TYPE_FILE) {
            ret = ERR_INVAL;
        } else {
            *offset = f->inode.size;
            ret = sfs_vfs_write(node, buf, count, *offset);
        }
    }
    mutex_unlock(&f->fs->append_lock);
    return ret;
}

static int sfs_readdir_in_op(vfs_node_t* node, uint32_t index, vfs_node_t** out) {
    if (!node) return -1;
    sfs_file_t local_f;
    sfs_file_t* f = (sfs_file_t*)node->private_data;
    if (!f) {
        if (sfs_temp_load(node, &local_f) != ERR_OK) return -1;
        f = &local_f;
    }
    sfs_inode_t inode;
    if (sfs_read_inode(f->fs, f->inum, &inode) != ERR_OK) return ERR_IO;
    if (inode.type != SFS_TYPE_DIR) return ERR_INVAL;
    uint32_t max_entries = inode.size / sizeof(sfs_dirent_t);
    if (index >= max_entries) return ERR_NOENT;

    uint32_t byte_off = index * sizeof(sfs_dirent_t);
    uint32_t entry_block = byte_off / SFS_BLOCK_SIZE;
    uint32_t entry_off = byte_off % SFS_BLOCK_SIZE;
    uint32_t file_block_num = entry_block;

    uint8_t* tmp = kmalloc(2 * SFS_BLOCK_SIZE);
    if (!tmp) return -1;
    int phys = sfs_inode_get_block(f->fs, &inode, file_block_num, 0);
    if (phys < 0) { kfree(tmp); return -1; }
    err_t e = sfs_read_data(f->fs, (uint32_t)phys, tmp);
    if (e) { kfree(tmp); return -1; }

    if (entry_off + sizeof(sfs_dirent_t) > SFS_BLOCK_SIZE) {
        int next_phys = sfs_inode_get_block(f->fs, &inode, file_block_num + 1, 0);
        if (next_phys < 0 ||
            sfs_read_data(f->fs, (uint32_t)next_phys, tmp + SFS_BLOCK_SIZE) != ERR_OK) {
            kfree(tmp);
            return -1;
        }
    }

    sfs_dirent_t de;
    kmemcpy(&de, tmp + entry_off, sizeof(de));
    kfree(tmp);
    if (!de.inode || de.inode >= f->fs->sb.total_inodes) return -1;

    sfs_inode_t cinode;
    if (sfs_read_inode(f->fs, (int)de.inode, &cinode) != ERR_OK ||
        cinode.type == SFS_TYPE_FREE)
        return -1;

    vfs_node_t* child = kmalloc(sizeof(*child));
    if (!child) return -1;
    sfs_file_t* cf = kmalloc(sizeof(*cf));
    if (!cf) { kfree(child); return -1; }

    kmemset(child, 0, sizeof(*child));
    const uint32_t name_bytes = sizeof(de.name) < sizeof(child->name) - 1
                                  ? sizeof(de.name) : sizeof(child->name) - 1;
    kmemcpy(child->name, de.name, name_bytes);
    child->size = cinode.size;
    child->flags = (cinode.type == SFS_TYPE_DIR) ? 1 : 0;
    if (cinode.type == SFS_TYPE_SYMLINK) child->flags |= VFS_FLAG_SYMLINK;
    child->fs = &f->fs->vfs_fs;

    cf->fs = f->fs;
    cf->inum = (int)de.inode;
    cf->offset = 0;
    cf->inode = cinode;
    child->private_data = cf;
    child->destructor = sfs_file_destructor;

    *out = child;
    return 0;
}

static int sfs_vfs_readdir(vfs_node_t* node, uint32_t index, vfs_node_t** out) {
    if (!node || !node->fs) return ERR_INVAL;
    sfs_fs_t* fs = container_of(node->fs, sfs_fs_t, vfs_fs);
    err_t err = mutex_lock(&fs->journal_lock, (uint64_t)-1);
    if (err) return err;
    int ret = fs->journal_failed ? ERR_IO : sfs_readdir_in_op(node, index, out);
    mutex_unlock(&fs->journal_lock);
    return ret;
}

static int sfs_vfs_stat(vfs_node_t* node, vfs_stat_t* st) {
    if (!node || !st) return -1;
    sfs_file_t local_f;
    sfs_file_t* f = (sfs_file_t*)node->private_data;
    if (!f) {
        if (sfs_temp_load(node, &local_f) != ERR_OK) return -1;
        f = &local_f;
    }
    /* A cached directory entry is a name lookup, not permission state.
     * Stat must see the inode currently stored by metadata operations. */
    sfs_inode_t inode;
    err_t err = sfs_read_inode(f->fs, f->inum, &inode);
    if (err) return err;
    if (inode.type == SFS_TYPE_FREE) return ERR_NOENT;
    st->size  = inode.size;
    st->inode = f->inum;
    st->mode  = inode.mode | (inode.type << 16);
    st->flags = node->flags | (inode.type == SFS_TYPE_FILE ? OP_FILE_REGULAR : 0);
    st->atime = inode.atime;
    st->mtime = inode.mtime;
    st->ctime = inode.ctime;
    st->fs_flags = inode.flags;
    st->uid  = inode.uid;
    st->gid  = inode.gid;
    return 0;
}

/* Prune a bounded-depth indirect tree. Keep exactly the prefix of logical
 * child blocks requested by truncate; an empty tree releases its metadata. */
static err_t sfs_tree_trim(sfs_fs_t* fs, uint32_t* root, unsigned depth, uint32_t keep) {
    uint32_t span = 1U << (7 * depth);
    if (!*root || keep >= span) return ERR_OK;
    if (!sfs_valid_data_block(fs, *root)) return ERR_IO;
    if (!depth) {
        sfs_free_block(fs, *root);
        *root = 0;
        return ERR_OK;
    }

    uint32_t ptrs[SFS_INDIRECT_PTRS];
    err_t err = sfs_read_data(fs, *root, ptrs);
    if (err) return err;
    uint32_t step = span / SFS_INDIRECT_PTRS;
    int changed = 0, nonempty = 0;
    for (uint32_t i = 0; i < SFS_INDIRECT_PTRS; ++i) {
        uint32_t before = ptrs[i], start = i * step;
        err = sfs_tree_trim(fs, &ptrs[i], depth - 1, keep > start ? keep - start : 0);
        if (err) return err;
        changed |= before != ptrs[i];
        nonempty |= ptrs[i] != 0;
    }
    if (!nonempty) {
        sfs_free_block(fs, *root);
        *root = 0;
    } else if (changed) {
        return sfs_write_meta(fs, *root, ptrs);
    }
    return ERR_OK;
}

static err_t sfs_trim_inode(sfs_fs_t* fs, sfs_inode_t* inode, uint32_t keep) {
    for (uint32_t i = keep; i < SFS_DIRECT_BLOCKS; ++i) {
        uint32_t ptr = inode->direct[i];
        err_t err = sfs_tree_trim(fs, &ptr, 0, 0);
        if (err) return err;
        inode->direct[i] = ptr;
    }
    uint32_t roots[] = {inode->indirect, inode->double_indirect, inode->triple_indirect};
    const uint32_t starts[] = {SFS_INDIRECT_START, SFS_DINDIRECT_START, SFS_TINDIRECT_START};
    for (unsigned i = 0; i < 3; ++i) {
        if (i == 2 && fs->sb.magic == SFS_MAGIC_V1) break;
        err_t err = sfs_tree_trim(fs, &roots[i], i + 1, keep > starts[i] ? keep - starts[i] : 0);
        if (err) return err;
        switch (i) {
        case 0: inode->indirect = roots[i]; break;
        case 1: inode->double_indirect = roots[i]; break;
        case 2: inode->triple_indirect = roots[i]; break;
        }
    }
    return ERR_OK;
}

static int sfs_vfs_truncate(vfs_node_t* node, uint64_t size) {
    if (!node) return -1;
    int heap_alloced = 0;
    sfs_file_t* f = (sfs_file_t*)node->private_data;
    if (!f) {
        f = kmalloc(sizeof(sfs_file_t));
        if (!f) return -1;
        if (sfs_temp_load(node, f) != ERR_OK) { kfree(f); return -1; }
        node->private_data = f;
        node->destructor = sfs_file_destructor;
        heap_alloced = 1;
    }
    if (f->inode.type != SFS_TYPE_FILE) {
        if (heap_alloced) { kfree(f); node->private_data = NULL; node->destructor = NULL; }
        return ERR_INVAL;
    }
    if (size >= f->inode.size) {
        if (heap_alloced) { kfree(f); node->private_data = NULL; node->destructor = NULL; }
        return 0;
    }

    err_t err = sfs_begin_op(f->fs);
    if (!err) {
        uint32_t keep = (uint32_t)((size + SFS_BLOCK_SIZE - 1) / SFS_BLOCK_SIZE);
        uint32_t tail = (uint32_t)(size % SFS_BLOCK_SIZE);
        if (tail) {
            int phys = sfs_inode_get_block(f->fs, &f->inode, keep - 1, 0);
            if (phys >= 0) {
                uint8_t zeros[SFS_BLOCK_SIZE];
                kmemset(zeros, 0, sizeof(zeros));
                err = sfs_write_block_data(f->fs, &f->inode, (uint32_t)phys,
                                          tail, zeros, SFS_BLOCK_SIZE - tail);
            } else if (phys != ERR_NOENT) {
                err = phys;
            }
        }
        if (!err) err = sfs_trim_inode(f->fs, &f->inode, keep);
        if (!err) {
            f->inode.size = (uint32_t)size;
            f->inode.mtime = (uint32_t)hal_timer_get_ticks();
            err = sfs_write_inode(f->fs, f->inum, &f->inode);
            if (!err) node->size = f->inode.size;
        }
        err = (err_t)sfs_end_op(f->fs, err);
    }
    if (heap_alloced) { kfree(f); node->private_data = NULL; node->destructor = NULL; }
    return err;
}

static int sfs_vfs_chmod(vfs_node_t* node, uint32_t mode) {
    if (!node) return -1;
    sfs_file_t local_f;
    sfs_file_t* f = (sfs_file_t*)node->private_data;
    if (!f) {
        if (sfs_temp_load(node, &local_f) != ERR_OK) return -1;
        f = &local_f;
    }
    /* Refresh after acquiring journal_lock: another metadata update may
     * have committed since path lookup, so only change the current mode. */
    err_t err = sfs_begin_op(f->fs);
    if (err) return err;
    sfs_inode_t current;
    err = sfs_read_inode(f->fs, f->inum, &current);
    if (!err && current.type == SFS_TYPE_FREE) err = ERR_NOENT;
    if (!err) {
        current.mode = mode & 0xFFFF;
        err = sfs_write_inode(f->fs, f->inum, &current);
    }
    err = (err_t)sfs_end_op(f->fs, err);
    if (err) return err;
    f->inode = current;
    return ERR_OK;
}

static int sfs_update_lock_flag(sfs_file_t* f, int locked) {
    err_t err = sfs_begin_op(f->fs);
    if (err) return err;
    sfs_inode_t current;
    err = sfs_read_inode(f->fs, f->inum, &current);
    if (!err && current.type == SFS_TYPE_FREE) err = ERR_NOENT;
    if (!err) {
        if (locked) current.flags |= SFS_INODE_FLAG_LOCKED;
        else current.flags &= ~SFS_INODE_FLAG_LOCKED;
        err = sfs_write_inode(f->fs, f->inum, &current);
    }
    err = (err_t)sfs_end_op(f->fs, err);
    if (err) return err;
    f->inode = current;
    return ERR_OK;
}

static int sfs_vfs_lock(vfs_node_t* node) {
    if (!node) return -1;
    sfs_file_t local_f;
    sfs_file_t* f = (sfs_file_t*)node->private_data;
    if (!f) {
        if (sfs_temp_load(node, &local_f) != ERR_OK) return -1;
        f = &local_f;
    }
    return sfs_update_lock_flag(f, 1);
}

static int sfs_vfs_unlock(vfs_node_t* node) {
    if (!node) return -1;
    sfs_file_t local_f;
    sfs_file_t* f = (sfs_file_t*)node->private_data;
    if (!f) {
        if (sfs_temp_load(node, &local_f) != ERR_OK) return -1;
        f = &local_f;
    }
    return sfs_update_lock_flag(f, 0);
}

static int sfs_vfs_rename(vfs_node_t* old_dir, const char* old_name,
                          vfs_node_t* new_dir, const char* new_name);
static int sfs_vfs_link(vfs_node_t* dir, const char* name, vfs_node_t* target);
static int sfs_vfs_rename_local(vfs_node_t* dir, const char* old_name, const char* new_name);
static int sfs_vfs_symlink(vfs_node_t* dir, const char* name, const char* target);
static int sfs_vfs_readlink(vfs_node_t* node, char* buf, uint64_t size);

static int sfs_vfs_create_setup_home(vfs_node_t* dir, const char* name);

static vfs_file_ops_t sfs_ops = {
    .open    = sfs_vfs_open,
    .close   = sfs_vfs_close,
    .read    = sfs_vfs_read,
    .write   = sfs_vfs_write,
    .append  = sfs_vfs_append,
    .readdir = sfs_vfs_readdir,
    .create  = sfs_vfs_create,
    .create_setup_home = sfs_vfs_create_setup_home,
    .unlink  = sfs_vfs_unlink,
    .link    = sfs_vfs_link,
    .rename  = sfs_vfs_rename,
    .rename_local = sfs_vfs_rename_local,
    .stat    = sfs_vfs_stat,
    .truncate = sfs_vfs_truncate,
    .chmod   = sfs_vfs_chmod,
    .lock    = sfs_vfs_lock,
    .unlock  = sfs_vfs_unlock,
    .symlink = sfs_vfs_symlink,
    .readlink = sfs_vfs_readlink,
};

static int sfs_lookup(sfs_fs_t* fs, int dir_inum, const char* name) {
    sfs_inode_t dir_inode;
    err_t err = sfs_read_inode(fs, dir_inum, &dir_inode);
    if (err) return err;
    if (dir_inode.type != SFS_TYPE_DIR) return ERR_INVAL;

    uint32_t max_entries = dir_inode.size / sizeof(sfs_dirent_t);
    uint8_t* tmp = kmalloc(2 * SFS_BLOCK_SIZE);
    if (!tmp) return ERR_NOMEM;

    int result = ERR_NOENT;
    for (uint32_t i = 0; i < max_entries; i++) {
        uint32_t byte_off = i * sizeof(sfs_dirent_t);
        uint32_t bi = byte_off / SFS_BLOCK_SIZE;
        uint32_t off = byte_off % SFS_BLOCK_SIZE;
        unsigned count = off + sizeof(sfs_dirent_t) > SFS_BLOCK_SIZE ? 2 : 1;
        for (unsigned n = 0; n < count; n++) {
            int phys = sfs_inode_get_block(fs, &dir_inode, bi + n, 0);
            err = phys < 0 ? ERR_IO :
                  sfs_read_data(fs, (uint32_t)phys, tmp + n * SFS_BLOCK_SIZE);
            if (err) { result = err; goto done; }
        }
        const sfs_dirent_t* de = (const sfs_dirent_t*)(tmp + off);
        if (de->inode && kstrcmp(de->name, name) == 0) {
            result = (int)de->inode;
            break;
        }
    }
done:
    kfree(tmp);
    return result;
}

static err_t sfs_add_dirent(sfs_fs_t* fs, int dir_inum, const char* name, int child_inum) {
    vfs_node_t parent_node;
    sfs_file_t parent_file;
    kmemset(&parent_node, 0, sizeof(parent_node));
    kmemset(&parent_file, 0, sizeof(parent_file));

    parent_file.fs = fs;
    parent_file.inum = dir_inum;
    parent_file.offset = 0;
    err_t load = sfs_read_inode(fs, dir_inum, &parent_file.inode);
    if (load) return load;

    if (parent_file.inode.type != SFS_TYPE_DIR) return ERR_INVAL;

    uint32_t size = parent_file.inode.size;

    sfs_dirent_t de;
    kmemset(&de, 0, sizeof(de));
    de.inode = (uint32_t)child_inum;
    kstrncpy(de.name, name, SFS_NAME_MAX - 1);

    parent_node.fs = &fs->vfs_fs;
    parent_node.private_data = &parent_file;

    int64_t ret = sfs_write_in_op(&parent_node, &de, sizeof(de), size);
    if (ret == sizeof(de)) return ERR_OK;
    if (ret > 0) {
        /* If a dirent crossed a sector boundary on a full volume, discard
         * the partial append so the next entry still starts at a dirent boundary. */
        parent_file.inode.size = size;
        err_t e = sfs_write_inode(fs, dir_inum, &parent_file.inode);
        if (e) return e;
    }
    return ret < 0 ? (err_t)ret : ERR_NOSPACE;
}

static err_t sfs_remove_dirent(sfs_fs_t* fs, int dir_inum, const char* name) {
    sfs_inode_t dir_inode;
    err_t load = sfs_read_inode(fs, dir_inum, &dir_inode);
    if (load) return load;

    uint32_t max_entries = dir_inode.size / sizeof(sfs_dirent_t);
    int found_idx = -1;

    /* Find the entry to remove */
    uint8_t* tmp = kmalloc(2 * SFS_BLOCK_SIZE);
    if (!tmp) return ERR_NOMEM;

    for (uint32_t i = 0; i < max_entries; i++) {
        uint32_t byte_off = i * sizeof(sfs_dirent_t);
        uint32_t bi = byte_off / SFS_BLOCK_SIZE;
        uint32_t off = byte_off % SFS_BLOCK_SIZE;

        int phys = sfs_inode_get_block(fs, &dir_inode, bi, 0);
        if (phys < 0) { kfree(tmp); return ERR_NOENT; }
        if (sfs_read_data(fs, (uint32_t)phys, tmp) != ERR_OK) { kfree(tmp); return ERR_IO; }
        if (off + sizeof(sfs_dirent_t) > SFS_BLOCK_SIZE) {
            int next_phys = sfs_inode_get_block(fs, &dir_inode, bi + 1, 0);
            if (next_phys < 0) { kfree(tmp); return ERR_NOENT; }
            if (sfs_read_data(fs, (uint32_t)next_phys, tmp + SFS_BLOCK_SIZE) != ERR_OK) { kfree(tmp); return ERR_IO; }
        }
        sfs_dirent_t* de = (sfs_dirent_t*)(tmp + off);
        if (de->inode != 0 && kstrcmp(de->name, name) == 0) {
            found_idx = (int)i;
            break;
        }
    }
    kfree(tmp);
    if (found_idx < 0) return ERR_NOENT;

    /* Compact: shift all subsequent entries back by one */
    /* We pack entries tightly without padding, so the compact operation
       shifts raw bytes, handling cross-block boundaries naturally via
       read-modify-write of each affected block. */
    uint32_t src_start = (uint32_t)(found_idx + 1) * sizeof(sfs_dirent_t);
    uint32_t dst_start = (uint32_t)found_idx * sizeof(sfs_dirent_t);
    uint32_t move_size = (max_entries - (uint32_t)found_idx - 1) * sizeof(sfs_dirent_t);

    if (move_size > 0) {
        uint32_t src_byte = src_start;
        uint32_t dst_byte = dst_start;
        uint32_t remaining = move_size;

        while (remaining > 0) {
            uint32_t src_block = src_byte / SFS_BLOCK_SIZE;
            uint32_t src_off = src_byte % SFS_BLOCK_SIZE;
            uint32_t dst_block = dst_byte / SFS_BLOCK_SIZE;
            uint32_t dst_off = dst_byte % SFS_BLOCK_SIZE;

            uint32_t chunk = SFS_BLOCK_SIZE - src_off;
            if (chunk > SFS_BLOCK_SIZE - dst_off) chunk = SFS_BLOCK_SIZE - dst_off;
            if (chunk > remaining) chunk = remaining;

            uint8_t sbuf[SFS_BLOCK_SIZE], dbuf[SFS_BLOCK_SIZE];
            int sphys = sfs_inode_get_block(fs, &dir_inode, src_block, 0);
            int dphys = sfs_inode_get_block(fs, &dir_inode, dst_block, 0);
            if (sphys < 0 || dphys < 0 ||
                sfs_read_data(fs, (uint32_t)sphys, sbuf) != ERR_OK ||
                sfs_read_data(fs, (uint32_t)dphys, dbuf) != ERR_OK)
                return ERR_IO;
            kmemcpy(dbuf + dst_off, sbuf + src_off, chunk);
            err_t err = sfs_write_meta(fs, (uint32_t)dphys, dbuf);
            if (err) return err;

            src_byte += chunk;
            dst_byte += chunk;
            remaining -= chunk;
        }
    }

    /* Clear the last (now-orphaned) dirent slot by zeroing its bytes */
    uint32_t last_byte = max_entries * sizeof(sfs_dirent_t) - sizeof(sfs_dirent_t);
    uint32_t last_block = last_byte / SFS_BLOCK_SIZE;
    uint32_t last_off = last_byte % SFS_BLOCK_SIZE;
    {
        uint8_t zbuf[SFS_BLOCK_SIZE];
        int zphys = sfs_inode_get_block(fs, &dir_inode, last_block, 0);
        if (zphys < 0) return ERR_IO;
        err_t err = sfs_read_data(fs, (uint32_t)zphys, zbuf);
        if (err) return err;
        {
            uint32_t clear_sz = sizeof(sfs_dirent_t);
            if (last_off + clear_sz > SFS_BLOCK_SIZE)
                clear_sz = SFS_BLOCK_SIZE - last_off;
            kmemset(zbuf + last_off, 0, clear_sz);
            err = sfs_write_meta(fs, (uint32_t)zphys, zbuf);
            if (err) return err;
        }
    }

    uint32_t new_size = dir_inode.size - sizeof(sfs_dirent_t);
    dir_inode.size = new_size;
    return sfs_write_inode(fs, dir_inum, &dir_inode);
}

/* Capture the creator before publishing any directory entry. Legacy
 * media cannot represent a non-root owner, so do not silently assign root. */
static err_t sfs_set_creator(sfs_fs_t* fs, sfs_inode_t* inode) {
    process_t* owner = current_thread ? current_thread->proc : NULL;
    inode->uid = owner ? owner->euid : 0;
    inode->gid = owner ? owner->egid : 0;
    if (fs->sb.magic != SFS_MAGIC_OWNERS && (inode->uid || inode->gid)) return ERR_NOSYS;
    return ERR_OK;
}

static int sfs_create_entry(vfs_node_t* dir, const char* name, int is_dir, int setup_home) {
    if (!dir || !name) return -1;
    sfs_file_t dir_local;
    sfs_file_t* f = (sfs_file_t*)dir->private_data;
    if (!f) {
        if (sfs_temp_load(dir, &dir_local) != ERR_OK) return -1;
        f = &dir_local;
    }
    if (f->inode.type != SFS_TYPE_DIR) { kprintf("[CREATE] not a dir\n"); return -1; }

    int found = sfs_lookup(f->fs, f->inum, name);
    if (found != ERR_NOENT) return found < 0 ? found : ERR_EXIST;
    sfs_inode_t inode;
    kmemset(&inode, 0, sizeof(inode));
    if (setup_home) {
        if (f->fs->sb.magic != SFS_MAGIC_OWNERS) return ERR_NOSYS;
        inode.uid = 1000;
        inode.gid = 1000;
    } else {
        err_t owner = sfs_set_creator(f->fs, &inode);
        if (owner) return owner;
    }
    err_t begin = sfs_begin_op(f->fs);
    if (begin != ERR_OK) return begin;

    int inum = sfs_alloc_inode(f->fs);
    if (inum < 0) {
        kprintf("[CREATE] alloc_inode failed\n");
        return (int)sfs_end_op(f->fs, inum);
    }

    inode.type = (uint16_t)(is_dir ? SFS_TYPE_DIR : SFS_TYPE_FILE);
    inode.mode = setup_home ? 0700 : (is_dir && f->fs->sb.magic == SFS_MAGIC_OWNERS ? 0755 : 0644);
    inode.size = 0;
    uint64_t now = hal_timer_get_ticks();
    inode.atime = (uint32_t)now;
    inode.mtime = (uint32_t)now;
    inode.ctime = (uint32_t)now;
    inode.nlink = 1;
    err_t err = sfs_write_inode(f->fs, inum, &inode);
    if (!err) err = sfs_add_dirent(f->fs, f->inum, name, inum);
    if (err && !f->fs->journal_failed) sfs_free_inode(f->fs, inum);
    return (int)sfs_end_op(f->fs, err ? err : inum);
}

static int sfs_vfs_create(vfs_node_t* dir, const char* name, int is_dir) {
    return sfs_create_entry(dir, name, is_dir, 0);
}

static int sfs_vfs_create_setup_home(vfs_node_t* dir, const char* name) {
    return sfs_create_entry(dir, name, 1, 1);
}

static int sfs_vfs_unlink(vfs_node_t* dir, const char* name) {
    if (!dir || !name) return -1;
    sfs_file_t dir_local;
    sfs_file_t* f = (sfs_file_t*)dir->private_data;
    if (!f) {
        if (sfs_temp_load(dir, &dir_local) != ERR_OK) return -1;
        f = &dir_local;
    }

    int inum = sfs_lookup(f->fs, f->inum, name);
    if (inum < 0) return inum;
    err_t begin = sfs_begin_op(f->fs);
    if (begin) return begin;

    sfs_inode_t inode;
    err_t e = sfs_read_inode(f->fs, inum, &inode);
    if (!e) e = sfs_remove_dirent(f->fs, f->inum, name);
    if (!e && inode.nlink > 1) {
        inode.nlink--;
        e = sfs_write_inode(f->fs, inum, &inode);
    } else if (!e) {
        /* Last link: release both data and all levels of pointer blocks. */
        e = sfs_trim_inode(f->fs, &inode, 0);
        if (!e) sfs_free_inode(f->fs, inum);
    }
    return (int)sfs_end_op(f->fs, e);
}

static int sfs_rename_same_dir(vfs_node_t* dir, const char* old_name,
                               const char* new_name, int allow_same_inode);

static int sfs_vfs_rename(vfs_node_t* old_dir, const char* old_name,
                          vfs_node_t* new_dir, const char* new_name) {
    if (!old_dir || !old_name || !new_dir || !new_name) return ERR_INVAL;
    if (old_dir->fs != new_dir->fs) return ERR_NOSYS;
    /* SFS readdir vnodes carry the authoritative identity in private_data;
     * their generic inode slot is not populated on that path. */
    sfs_file_t old_local, new_local;
    sfs_file_t* old_file = old_dir->private_data;
    sfs_file_t* new_file = new_dir->private_data;
    if (!old_file) {
        err_t e = sfs_temp_load(old_dir, &old_local);
        if (e) return e;
        old_file = &old_local;
    }
    if (!new_file) {
        err_t e = sfs_temp_load(new_dir, &new_local);
        if (e) return e;
        new_file = &new_local;
    }
    if (old_file->fs != new_file->fs || old_file->inum != new_file->inum)
        return ERR_NOSYS;
    return sfs_rename_same_dir(old_dir, old_name, new_name, 1);
}

/* Read the full dirent without interpreting an I/O error as absence. */
static err_t sfs_rename_entry(sfs_fs_t* fs, sfs_inode_t* parent, uint32_t i,
                              uint8_t* data, uint32_t blocks[2],
                              uint32_t* count, uint32_t* offset) {
    const uint32_t byte = i * sizeof(sfs_dirent_t);
    const uint32_t logical = byte / SFS_BLOCK_SIZE;
    *offset = byte % SFS_BLOCK_SIZE;
    *count = *offset + sizeof(sfs_dirent_t) > SFS_BLOCK_SIZE ? 2 : 1;
    for (uint32_t j = 0; j < *count; j++) {
        int phys = sfs_inode_get_block(fs, parent, logical + j, 0);
        if (phys < 0) return ERR_IO;
        blocks[j] = (uint32_t)phys;
        err_t err = sfs_read_data(fs, blocks[j], data + j * SFS_BLOCK_SIZE);
        if (err) return err;
    }
    return ERR_OK;
}

/* Same-directory regular-file rename: change the name in place, keeping
 * inode, file data, open references and link count unchanged. */
static int sfs_rename_same_dir(vfs_node_t* dir, const char* old_name,
                               const char* new_name, int allow_same_inode) {
    sfs_file_t local;
    sfs_file_t* f = (sfs_file_t*)dir->private_data;
    if (!f) {
        err_t err = sfs_temp_load(dir, &local);
        if (err) return err;
        f = &local;
    }
    sfs_fs_t* fs = f->fs;
    if (!fs->journal_active) return ERR_NOSYS;
    err_t err = mutex_lock(&fs->journal_lock, (uint64_t)-1);
    if (err) return err;
    if (fs->journal_failed) { err = ERR_IO; goto done; }

    sfs_inode_t parent, source;
    err = sfs_read_inode(fs, f->inum, &parent);
    if (err) goto done;
    if (parent.type != SFS_TYPE_DIR) { err = ERR_INVAL; goto done; }
    if (parent.size % sizeof(sfs_dirent_t)) { err = ERR_IO; goto done; }
    process_t* proc = current_thread ? current_thread->proc : NULL;
    uint32_t uid = proc ? proc->euid : 0;
    /* Legacy mkdir records 0644 for directories; root already has search
     * access on these volumes. Keep the exact legacy mode exception limited
     * to root, and keep owner/search and non-shared checks on owned media. */
    int legacy_root_dir = fs->sb.magic != SFS_MAGIC_OWNERS &&
                          uid == 0 && parent.mode == 0644;
    if (parent.uid != uid || (parent.mode & 022) ||
        ((parent.mode & 0300) != 0300 && !legacy_root_dir)) {
        err = ERR_PERM;
        goto done;
    }

    const uint32_t entries = parent.size / sizeof(sfs_dirent_t);
    uint8_t data[2 * SFS_BLOCK_SIZE];
    uint32_t blocks[2], count, off, found = entries, target = 0;
    for (uint32_t i = 0; i < entries; i++) {
        err = sfs_rename_entry(fs, &parent, i, data, blocks, &count, &off);
        if (err) goto done;
        const sfs_dirent_t* entry = (const sfs_dirent_t*)(data+off);
        if (!entry->inode) continue;
        if (!kstrncmp(entry->name, new_name, SFS_NAME_MAX)) {
            if (!allow_same_inode) { err = ERR_EXIST; goto done; }
            target = entry->inode;
        }
        if (!kstrncmp(entry->name, old_name, SFS_NAME_MAX)) found = i;
    }
    if (found == entries) { err = ERR_NOENT; goto done; }
    err = sfs_rename_entry(fs, &parent, found, data, blocks, &count, &off);
    if (err) goto done;
    sfs_dirent_t* entry = (sfs_dirent_t*)(data+off);
    err = sfs_read_inode(fs, (int)entry->inode, &source);
    if (err) goto done;
    if (source.type != SFS_TYPE_FILE) { err = ERR_INVAL; goto done; }
    if (target) { err = target == entry->inode ? ERR_OK : ERR_EXIST; goto done; }
    kmemset(entry->name, 0, sizeof entry->name);
    kstrncpy(entry->name, new_name, sizeof entry->name - 1);
    err = journal_publish_metadata(fs->bdev, fs->journal_start, blocks, data, count);
    if (!err) {
        /* Publish both home cache images before checkpoint. Directory
         * readers hold journal_lock, so can't see a cross-sector mix. */
        for (uint32_t i = 0; i < count && !err; i++)
            err = block_write(fs->bdev, blocks[i], 1, data + i*SFS_BLOCK_SIZE);
        if (!err) err = journal_checkpoint(fs->bdev, fs->journal_start);
    }
    /* Once publication has been attempted, recovery is the only safe way
     * to resolve an uncertain media result or an unexpectedly dirty log. */
    if (err) { fs->journal_failed = 1; err = ERR_IO; }
done:
    mutex_unlock(&fs->journal_lock);
    return err;
}

static int sfs_vfs_rename_local(vfs_node_t* dir, const char* old_name, const char* new_name) {
    return sfs_rename_same_dir(dir, old_name, new_name, 0);
}

static int sfs_vfs_symlink(vfs_node_t* dir, const char* name, const char* target) {
    if (!dir || !name || !target) return -1;
    sfs_file_t dir_local;
    sfs_file_t* dir_f = (sfs_file_t*)dir->private_data;
    if (!dir_f) {
        if (sfs_temp_load(dir, &dir_local) != ERR_OK) return -1;
        dir_f = &dir_local;
    }

    int found = sfs_lookup(dir_f->fs, dir_f->inum, name);
    if (found != ERR_NOENT) return found < 0 ? found : ERR_EXIST;

    sfs_inode_t inode;
    kmemset(&inode, 0, sizeof(inode));
    err_t owner = sfs_set_creator(dir_f->fs, &inode);
    if (owner) return owner;
    err_t begin = sfs_begin_op(dir_f->fs);
    if (begin) return begin;

    int inum = sfs_alloc_inode(dir_f->fs);
    if (inum < 0) return (int)sfs_end_op(dir_f->fs, inum);

    inode.type = SFS_TYPE_SYMLINK;
    inode.mode = 0777;
    uint64_t now = hal_timer_get_ticks();
    inode.atime = (uint32_t)now;
    inode.mtime = (uint32_t)now;
    inode.ctime = (uint32_t)now;
    inode.nlink = 1;

    /* Write target path into data blocks using a temporary vfs_node */
    vfs_node_t tmp_node;
    kmemset(&tmp_node, 0, sizeof(tmp_node));
    sfs_file_t tmp_f;
    tmp_f.fs = dir_f->fs;
    tmp_f.inum = inum;
    tmp_f.offset = 0;
    tmp_f.inode = inode;
    tmp_node.private_data = &tmp_f;
    tmp_node.size = 0;

    size_t target_len = kstrlen(target);
    int64_t written = sfs_write_in_op(&tmp_node, target, target_len, 0);
    err_t err = written < 0 ? (err_t)written :
                (uint64_t)written != target_len ? ERR_NOSPACE : ERR_OK;
    if (!err) err = sfs_write_inode(dir_f->fs, inum, &tmp_f.inode);
    if (!err) err = sfs_add_dirent(dir_f->fs, dir_f->inum, name, inum);
    if (err && !dir_f->fs->journal_failed) {
        err_t cleanup = sfs_trim_inode(dir_f->fs, &tmp_f.inode, 0);
        if (!cleanup) sfs_free_inode(dir_f->fs, inum);
        else err = cleanup;
    }
    return (int)sfs_end_op(dir_f->fs, err);
}

static int sfs_vfs_readlink(vfs_node_t* node, char* buf, uint64_t size) {
    if (!node || !buf) return -1;
    sfs_file_t local_f;
    sfs_file_t* f = (sfs_file_t*)node->private_data;
    if (!f) {
        if (sfs_temp_load(node, &local_f) != ERR_OK) return -1;
        f = &local_f;
    }
    if (f->inode.type != SFS_TYPE_SYMLINK) return -1;

    uint32_t to_read = f->inode.size;
    if (to_read >= size) to_read = (uint32_t)(size - 1);
    if (to_read == 0) { buf[0] = '\0'; return 0; }

    /* Read from data blocks */
    vfs_node_t tmp_node;
    kmemset(&tmp_node, 0, sizeof(tmp_node));
    sfs_file_t tmp_f = *f;
    tmp_node.private_data = &tmp_f;

    int64_t r = sfs_vfs_read(&tmp_node, buf, to_read, 0);
    if (r < 0) return -1;
    buf[r] = '\0';
    return (int)r;
}

static int sfs_vfs_link(vfs_node_t* dir, const char* name, vfs_node_t* target) {
    if (!dir || !name || !target) return -1;
    sfs_file_t dir_local, tgt_local;
    sfs_file_t* dir_f = (sfs_file_t*)dir->private_data;
    if (!dir_f) {
        if (sfs_temp_load(dir, &dir_local) != ERR_OK) return -1;
        dir_f = &dir_local;
    }
    sfs_file_t* tgt_f = (sfs_file_t*)target->private_data;
    if (!tgt_f) {
        if (sfs_temp_load(target, &tgt_local) != ERR_OK) return -1;
        tgt_f = &tgt_local;
    }

    int found = sfs_lookup(dir_f->fs, dir_f->inum, name);
    if (found != ERR_NOENT) return found < 0 ? found : ERR_EXIST;

    err_t begin = sfs_begin_op(dir_f->fs);
    if (begin) return begin;

    int inum = tgt_f->inum;
    sfs_inode_t inode;
    err_t err = sfs_read_inode(tgt_f->fs, inum, &inode);
    if (!err) err = sfs_add_dirent(dir_f->fs, dir_f->inum, name, inum);
    if (!err) {
        inode.nlink++;
        err = sfs_write_inode(tgt_f->fs, inum, &inode);
    }
    return (int)sfs_end_op(dir_f->fs, err);
}

err_t sfs_format(block_dev_t* bdev) {
    /* Reserve journal blocks at the end of the device */
    uint32_t journal_start = (uint32_t)bdev->block_count - JOURNAL_BLOCKS;
    uint64_t total_blocks = journal_start;
    if (total_blocks < 16) return ERR_NOSPACE;

    sfs_superblock_t sb;
    kmemset(&sb, 0, sizeof(sb));
    sb.magic = SFS_MAGIC;
    sb.total_inodes = SFS_MAX_INODES;
    sb.total_blocks = (uint32_t)total_blocks;
    sb.inode_bmap_start = 1;
    sb.block_bmap_start = sb.inode_bmap_start + sfs_blocks_for_bmap(SFS_MAX_INODES);
    sb.inode_table_start = sb.block_bmap_start + sfs_blocks_for_bmap((uint32_t)total_blocks);
    uint32_t inode_table_blocks = (uint32_t)sfs_blocks_for_inodes(SFS_MAX_INODES);
    sb.data_start = sb.inode_table_start + inode_table_blocks;

    /* Initialise journal */
    journal_init(bdev, journal_start);
    sb.root_inode = 0;
    sfs_sb_finalize(&sb);

    uint8_t zero[SFS_BLOCK_SIZE];
    kmemset(zero, 0, SFS_BLOCK_SIZE);

    block_write(bdev, 0, 1, &sb);

    uint32_t meta_end = sb.data_start;
    for (uint32_t b = 1; b < meta_end; b++)
        block_write(bdev, b, 1, zero);

    {
        uint8_t bmap_buf[SFS_BLOCK_SIZE];
        block_read(bdev, sb.inode_bmap_start, 1, bmap_buf);
        bmap_buf[0] |= 1;
        block_write(bdev, sb.inode_bmap_start, 1, bmap_buf);
    }

    sfs_inode_t root_inode;
    kmemset(&root_inode, 0, sizeof(root_inode));
    root_inode.type = SFS_TYPE_DIR;
    root_inode.size = 0;

    uint32_t inode_block = sb.inode_table_start;
    uint8_t inode_buf[SFS_BLOCK_SIZE];
    block_read(bdev, inode_block, 1, inode_buf);
    sfs_inode_encode(sb.magic, inode_buf, 0, &root_inode);
    block_write(bdev, inode_block, 1, inode_buf);

    block_sync_dev(bdev);
    return ERR_OK;
}

int sfs_probe(block_dev_t* bdev) {
    sfs_superblock_t sb;
    err_t e = block_read(bdev, 0, 1, &sb);
    if (e) return 0;
    if (!SFS_VALID_MAGIC(sb.magic)) return 0;
    /* Verify checksum — temporarily zero it to compute */
    uint32_t stored = sb.checksum;
    sb.checksum = 0;
    int ok = (sfs_sb_checksum(&sb) == stored);
    return ok;
}

err_t sfs_mount(block_dev_t* bdev) {
    if (!bdev || bdev->block_size != SFS_BLOCK_SIZE || bdev->block_count <= JOURNAL_BLOCKS ||
        bdev->block_count - JOURNAL_BLOCKS > 0x7fffffffU)
        return ERR_INVAL;
    sfs_fs_t* fs = kmalloc(sizeof(sfs_fs_t));
    if (!fs) return ERR_NOMEM;
    kmemset(fs, 0, sizeof(sfs_fs_t));

    fs->bdev = bdev;
    fs->journal_start = (uint32_t)bdev->block_count - JOURNAL_BLOCKS;
    fs->journal_active = 1;
    mutex_init(&fs->bmap_lock);
    mutex_init(&fs->append_lock);
    mutex_init(&fs->journal_lock);

    /* Recover journal before reading superblock */
    int journal_dirty = 0;
    err_t e = journal_recover(bdev, fs->journal_start, &journal_dirty);
    if (e) { kfree(fs); return e; }

    e = block_read(bdev, 0, 1, &fs->sb);
    if (e) { kfree(fs); return e; }

    if (!sfs_sb_verify(&fs->sb) || fs->sb.total_blocks > fs->journal_start ||
        fs->sb.data_start >= fs->sb.total_blocks ||
        fs->sb.inode_bmap_start == 0 ||
        !fs->sb.total_inodes || fs->sb.total_inodes > SFS_BLOCK_SIZE * 8 ||
        fs->sb.root_inode >= fs->sb.total_inodes ||
        fs->sb.inode_bmap_start >= fs->sb.block_bmap_start ||
        fs->sb.block_bmap_start >= fs->sb.inode_table_start ||
        fs->sb.inode_table_start >= fs->sb.data_start ||
        fs->sb.data_start - fs->sb.inode_table_start <
          (uint32_t)sfs_blocks_for_inodes(fs->sb.total_inodes) ||
        fs->sb.inode_table_start - fs->sb.block_bmap_start <
          (uint32_t)sfs_blocks_for_bmap(fs->sb.total_blocks - fs->sb.data_start)) {
        kputs("[SFS] Invalid filesystem geometry or checksum\n");
        kfree(fs);
        return ERR_INVAL;
    }

    if (journal_dirty) {
        kprintf("[SFS] Journal was dirty, running fsck -r...\n");
        sfs_fsck(bdev, 1);
        /* Recovery and fsck apply metadata before building the tracker. */
        block_sync_dev(bdev);
    }
    sfs_init_block_owner(fs);

    kstrncpy(fs->vfs_fs.name, "sfs", sizeof(fs->vfs_fs.name) - 1);
    fs->vfs_fs.root = &fs->root_node;
    fs->vfs_fs.ops = &sfs_ops;
    fs->vfs_fs.mappable=1;
    fs->vfs_fs.share_regular_pos=1;
    fs->vfs_fs.strict_dir_search = fs->sb.magic == SFS_MAGIC_OWNERS;
    fs->vfs_fs.watch_content = 1;

    sfs_file_t* rf = kmalloc(sizeof(sfs_file_t));
    if (!rf) { if (fs->block_owner) kfree(fs->block_owner); kfree(fs); return ERR_NOMEM; }
    rf->fs = fs;
    rf->inum = (int)fs->sb.root_inode;
    rf->offset = 0;
    e = sfs_read_inode(fs, (int)fs->sb.root_inode, &rf->inode);
    if (e || rf->inode.type != SFS_TYPE_DIR) {
        if (fs->block_owner) kfree(fs->block_owner);
        kfree(rf);
        kfree(fs);
        return e ? e : ERR_INVAL;
    }

    kmemset(&fs->root_node, 0, sizeof(fs->root_node));
    kstrncpy(fs->root_node.name, "/", VFS_MAX_NAME - 1);
    fs->root_node.flags = 1;
    fs->root_node.size = rf->inode.size;
    fs->root_node.fs = &fs->vfs_fs;
    fs->root_node.private_data = rf;
    fs->root_node.destructor = sfs_file_destructor;

    vfs_register_fs(&fs->vfs_fs);

    kprintf("[SFS] Mounted on '%s' (%u blocks, %u inodes)\n",
            bdev->name, fs->sb.total_blocks, fs->sb.total_inodes);
    return ERR_OK;
}

int sfs_get_block_size(void) { return SFS_BLOCK_SIZE; }

#ifdef SFS_SELF_TEST
#include "test_framework.h"

/* This device never becomes a VFS mount and never touches the boot disk. */
#define SFS_END_TEST_BLOCKS 512
/* Allocate only when the fixture runs, not in the EFI-loaded kernel image. */
static uint8_t* end_test_disk;
static unsigned end_test_mode, end_test_commit, end_test_journal_writes, end_test_hits;
static err_t end_test_read(block_dev_t* dev, uint64_t lba, uint8_t count, void* buf) {
    if (lba >= dev->block_count || count > dev->block_count - lba) return ERR_INVAL;
    if (end_test_mode == 2 && end_test_commit == 2 &&
        lba == SFS_END_TEST_BLOCKS - JOURNAL_BLOCKS) {
        end_test_hits++;
        return ERR_IO;
    }
    kmemcpy(buf, end_test_disk + lba * SFS_BLOCK_SIZE, count * SFS_BLOCK_SIZE);
    return ERR_OK;
}

static err_t end_test_write(block_dev_t* dev, uint64_t lba, uint8_t count, const void* buf) {
    if (lba >= dev->block_count || count > dev->block_count - lba) return ERR_INVAL;
    uint32_t type;
    kmemcpy(&type, buf, sizeof(type));
    const uint64_t start = SFS_END_TEST_BLOCKS - JOURNAL_BLOCKS;
    if (lba >= start) end_test_journal_writes++;
    if (end_test_mode && lba > start && type == JENT_COMMIT) {
        if (end_test_mode == 1) { end_test_hits++; return ERR_IO; }
        end_test_commit = 1;
    } else if (lba == start && end_test_commit == 1) {
        end_test_commit = 2;
    }
    kmemcpy(end_test_disk + lba * SFS_BLOCK_SIZE, buf, count * SFS_BLOCK_SIZE);
    return ERR_OK;
}

int sfs_test_mutation_finish_error(void) {
    static block_dev_t dev = {
        .name = "sfs-finish-mock", .block_count = SFS_END_TEST_BLOCKS,
        .block_size = SFS_BLOCK_SIZE, .read = end_test_read, .write = end_test_write,
    };
    size_t bytes = (size_t)SFS_END_TEST_BLOCKS * SFS_BLOCK_SIZE;
    if (!end_test_disk) end_test_disk = kmalloc(bytes);
    ASSERT_NOT_NULL(end_test_disk, "allocate mock device in the running kernel");
    kmemset(end_test_disk, 0, bytes);
    for (unsigned mode = 1; mode <= 2; mode++) {
        ASSERT_EQ(sfs_format(&dev), ERR_OK, "format disposable memory device");
        sfs_fs_t fs;
        kmemset(&fs, 0, sizeof(fs));
        fs.bdev = &dev;
        fs.journal_start = SFS_END_TEST_BLOCKS - JOURNAL_BLOCKS;
        fs.journal_active = 1;
        mutex_init(&fs.bmap_lock);
        mutex_init(&fs.journal_lock);
        ASSERT_EQ(block_read(&dev, 0, 1, &fs.sb), ERR_OK, "load fixture superblock");
        sfs_file_t root = { .fs = &fs, .inum = (int)fs.sb.root_inode };
        ASSERT_EQ(sfs_read_inode(&fs, root.inum, &root.inode), ERR_OK, "load fixture root");
        vfs_node_t dir = { .private_data = &root, .fs = &fs.vfs_fs };
        ASSERT_TRUE(sfs_vfs_create(&dir, "ordinary", 0) > 0, "healthy create returns inode");
        end_test_mode = mode;
        end_test_commit = end_test_hits = 0;
        int result = mode == 1 ? sfs_vfs_create(&dir, "unconfirmed", 0) :
                                 sfs_vfs_unlink(&dir, "ordinary");
        unsigned hits = end_test_hits;
        end_test_mode = end_test_commit = 0;
        /* A read can evict an already-dirty home-sector cache line.
         * Count journal writes here: the denied operation must not
         * publish a new transaction, regardless of old cache writeback. */
        unsigned writes = end_test_journal_writes;
        int denied = sfs_vfs_create(&dir, "subsequent", 0);
        int additional_write = end_test_journal_writes != writes;
        ASSERT_EQ(block_sync_dev(&dev), ERR_OK, "drain disposable fixture cache");
        ASSERT_EQ(hits, 1, "intended failure point reached");
        ASSERT_EQ(result, ERR_IO, "ordinary operation reports failed finalization");
        ASSERT_EQ(denied, ERR_IO, "later mutation refused");
        ASSERT_EQ(additional_write, 0, "no later transaction publication");
    }
    /* Cache drained above; no later code uses this private mock device. */
    kfree(end_test_disk);
    end_test_disk = NULL;
    kprintf("[TEST] sfs_mutation_finish_error: PASS\n");
    return TEST_PASS;
}
#endif
