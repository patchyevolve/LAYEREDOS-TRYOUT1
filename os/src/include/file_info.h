#ifndef OPERTUR_FILE_INFO_H
#define OPERTUR_FILE_INFO_H
#ifndef TYPES_H
#include <stdint.h>
#endif

/* Shared native ABI for stat, lstat and fstat. */
typedef struct vfs_stat {
    uint64_t size, inode;
    uint32_t mode, flags;
    uint64_t atime, mtime, ctime;
    uint32_t fs_flags, uid, gid;
} vfs_stat_t;

#define OP_FILE_DIRECTORY 1U
#define OP_FILE_SYMLINK 2U
#define OP_FILE_REGULAR 4U
#define OP_DIR_NAME_CAP 256U

#ifndef TYPES_H
/* Read an SFS directory entry by index: 1 entry, 0 at end, or -1. */
int dir_name_at(int fd, unsigned index, char name[OP_DIR_NAME_CAP]);
int file_lstat(const char* path, vfs_stat_t* out);
int file_fstat(int fd, vfs_stat_t* out);
int file_rename_local(const char* old_name, const char* new_name);
#endif
#endif
