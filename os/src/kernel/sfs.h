#ifndef SFS_H
#define SFS_H

#include "types.h"
#include "vfs.h"
#include "block.h"
#include "sync.h"

#define SFS_MAGIC_V1     0x53465301
#define SFS_MAGIC        0x53465302
#define SFS_MAGIC_OWNERS 0x53465303
#define SFS_VALID_MAGIC(m) ((m) == SFS_MAGIC || (m) == SFS_MAGIC_V1 || (m) == SFS_MAGIC_OWNERS)
#define SFS_BLOCK_SIZE   512
#define SFS_MAX_INODES   1024
#define SFS_NAME_MAX     64
#define SFS_DIRECT_BLOCKS 12

#define SFS_TYPE_FREE    0
#define SFS_TYPE_FILE    1
#define SFS_TYPE_DIR     2
#define SFS_TYPE_SYMLINK 3

#define SFS_INODE_FLAG_LOCKED 1

/* V3 keeps the original five 88-byte records at the same offsets.
 * Ownership is stored in five (uid,gid) pairs in the sector tail. */
#define SFS_DISK_INODE_SIZE 88U
#define SFS_INODES_PER_BLOCK (SFS_BLOCK_SIZE / SFS_DISK_INODE_SIZE)
#define SFS_OWNER_TABLE_OFFSET (SFS_INODES_PER_BLOCK * SFS_DISK_INODE_SIZE)
#define SFS_DIRENTS_PER_BLOCK (SFS_BLOCK_SIZE / sizeof(sfs_dirent_t))
#define SFS_INDIRECT_PTRS     (SFS_BLOCK_SIZE / 4)
#define SFS_DINDIRECT_PTRS    (SFS_INDIRECT_PTRS * SFS_INDIRECT_PTRS)
#define SFS_TINDIRECT_PTRS    (SFS_INDIRECT_PTRS * SFS_INDIRECT_PTRS * SFS_INDIRECT_PTRS)
#define SFS_INDIRECT_START    SFS_DIRECT_BLOCKS
#define SFS_DINDIRECT_START   (SFS_INDIRECT_START + SFS_INDIRECT_PTRS)
#define SFS_TINDIRECT_START   (SFS_DINDIRECT_START + SFS_DINDIRECT_PTRS)

#define SFS_MAX_BLOCKS(m) (SFS_TINDIRECT_START + ((m) != SFS_MAGIC_V1 ? SFS_TINDIRECT_PTRS : 0))

typedef struct sfs_superblock {
    uint32_t magic;
    uint32_t total_inodes;
    uint32_t total_blocks;
    uint32_t inode_bmap_start;
    uint32_t block_bmap_start;
    uint32_t inode_table_start;
    uint32_t data_start;
    uint32_t root_inode;
    uint32_t checksum;
    uint8_t  pad[476];
} __attribute__((packed)) sfs_superblock_t;

typedef struct sfs_inode {
    uint16_t type;
    uint16_t mode;
    uint32_t size;
    uint32_t direct[SFS_DIRECT_BLOCKS];
    uint32_t indirect;
    uint32_t double_indirect;
    uint32_t triple_indirect;
    uint32_t atime;
    uint32_t mtime;
    uint32_t ctime;
    uint32_t nlink;
    uint32_t flags;
    uint32_t uid;
    uint32_t gid;
} __attribute__((packed)) sfs_inode_t;

_Static_assert(__builtin_offsetof(sfs_inode_t, uid) == SFS_DISK_INODE_SIZE,
               "legacy SFS inode layout must not change");
_Static_assert(SFS_OWNER_TABLE_OFFSET + SFS_INODES_PER_BLOCK * 8 <= SFS_BLOCK_SIZE,
               "SFS ownership must fit in the inode sector");

typedef struct sfs_dirent {
    uint32_t inode;
    char     name[64];
} __attribute__((packed)) sfs_dirent_t;

typedef struct sfs_fs {
    block_dev_t*  bdev;
    sfs_superblock_t sb;
    vfs_fs_t      vfs_fs;
    vfs_node_t    root_node;
    mutex_t       bmap_lock;
    mutex_t       append_lock;
    uint32_t      data_alloc_hint; /* All earlier data bits were full or allocated. */
    spinlock_t    fs_lock;
    uint32_t      journal_start;
    int           journal_seq;
    int           journal_active;
    int           journal_failed; /* Protected by journal_lock; remount to recover. */
    mutex_t       journal_lock;   /* One writer transaction per mount. */
    uint8_t*      block_owner;      /* runtime bitmap, indexed from data_start */
    uint32_t      block_owner_count;
} sfs_fs_t;

err_t sfs_mount(block_dev_t* bdev);
err_t sfs_format(block_dev_t* bdev);
int   sfs_probe(block_dev_t* bdev);  /* returns 1 if valid SFS, 0 if not */
int   sfs_get_block_size(void);
void sfs_inode_decode(uint32_t magic, const uint8_t* sector, unsigned slot, sfs_inode_t* inode);
void sfs_inode_encode(uint32_t magic, uint8_t* sector, unsigned slot, const sfs_inode_t* inode);
err_t sfs_read_inode(sfs_fs_t* fs, int inum, sfs_inode_t* inode);
err_t sfs_write_inode(sfs_fs_t* fs, int inum, const sfs_inode_t* inode);
int   sfs_inode_get_block(sfs_fs_t* fs, sfs_inode_t* inode, uint32_t file_block, int create);
err_t sfs_read_data(sfs_fs_t* fs, uint32_t block, void* buf);

#endif
