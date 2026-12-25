#ifndef VFS_H
#define VFS_H

#include "types.h"

#define VFS_MAX_NAME   64
#define VFS_MAX_FILES  64
#define VFS_MAX_FDS    128
#define VFS_SEEK_SET   0
#define VFS_SEEK_CUR   1
#define VFS_SEEK_END   2

/* Open flags (POSIX-ish) */
#define O_RDONLY    0
#define O_WRONLY    1
#define O_RDWR      2
#define O_CREAT   0100
#define O_EXCL    0200
#define O_TRUNC   01000
#define O_APPEND  02000
#define O_NONBLOCK 04000
#define O_CLOEXEC 02000000
#define VFS_FD_CLOEXEC 1

/* FS flags returned by stat */
#define VFS_FS_FLAG_LOCKED 1

/* Node flags */
#define VFS_FLAG_SYMLINK 2

typedef struct vfs_node vfs_node_t;
typedef struct vfs_fs   vfs_fs_t;

extern spinlock_t vfs_global_lock;

typedef struct vfs_node {
    char        name[VFS_MAX_NAME];
    uint32_t    flags;          // <-- NOT mode/permissions, but node flags (e.g. VFS_FLAG_SYMLINK)
    uint32_t    mode;           // cached permission mode (lower 16 bits)
    uint64_t    size;
    uint64_t    inode;
    vfs_node_t* parent;
    vfs_node_t* children;
    vfs_node_t* next;
    vfs_fs_t*   fs;
    void*       private_data;
    int         refcount;
    int         dynamic;        /* non-zero → vfs_close kfrees node when refcount hits 0 */
    void        (*destructor)(void* private_data);
    uid_t       uid;            // cached file owner
    gid_t       gid;            // cached file group
} vfs_node_t;

/* Permission mode bits (POSIX S_I* equivalents) */
#define S_IRWXU  00700
#define S_IRUSR  00400
#define S_IWUSR  00200
#define S_IXUSR  00100
#define S_IRWXG  00070
#define S_IRGRP  00040
#define S_IWGRP  00020
#define S_IXGRP  00010
#define S_IRWXO  00007
#define S_IROTH  00004
#define S_IWOTH  00002
#define S_IXOTH  00001
#define S_ISUID  04000
#define S_ISGID  02000
#define S_ISVTX  01000

/* Check if current process can access a file with the given mode.
 * Returns 0 on success, negative errno on denial. */
extern int vfs_access_check(vfs_node_t* node, int want_write);
int vfs_directory_search(vfs_node_t* node);
int vfs_strict_directory_checks(void);

#include "file_info.h"

enum { VFS_POLL_READ, VFS_POLL_WRITE, VFS_POLL_TERMINAL, VFS_POLL_EPOCHS };
typedef struct vfs_file_ops {
    int     (*open)(vfs_node_t* node);
    int     (*close)(vfs_node_t* node);
    int64_t (*read)(vfs_node_t* node, void* buf, uint64_t count, uint64_t offset);
    int64_t (*write)(vfs_node_t* node, const void* buf, uint64_t count, uint64_t offset);
    int     (*readdir)(vfs_node_t* node, uint32_t index, vfs_node_t** out);
    /* Most backends allocate each result; ramdisk returns tree-owned nodes. */
    int readdir_borrowed;
    int     (*create)(vfs_node_t* dir, const char* name, int is_dir);
    int     (*create_setup_home)(vfs_node_t* dir, const char* name);
    int     (*unlink)(vfs_node_t* dir, const char* name);
    int     (*link)(vfs_node_t* dir, const char* name, vfs_node_t* target);
    int     (*rename)(vfs_node_t* old_dir, const char* old_name, vfs_node_t* new_dir, const char* new_name);
    int     (*rename_local)(vfs_node_t* dir, const char* old_name, const char* new_name);
    int     (*stat)(vfs_node_t* node, vfs_stat_t* st);
    int     (*truncate)(vfs_node_t* node, uint64_t size);
    int     (*chmod)(vfs_node_t* node, uint32_t mode);
    int     (*lock)(vfs_node_t* node);
    int     (*unlock)(vfs_node_t* node);
    int     (*symlink)(vfs_node_t* dir, const char* name, const char* target);
    int     (*readlink)(vfs_node_t* node, char* buf, uint64_t size);
    int     (*ioctl)(vfs_node_t* node, uint64_t request, void* argp);
    int     (*poll)(vfs_node_t* node, int events, int* revents);
    int     (*poll_edge)(vfs_node_t* node, int events, int* revents, uint64_t* epochs);
    const void* (*poll_identity)(vfs_node_t* node); /* nonlocking opaque key */
    int poll_driven;          /* producer calls epoll_signal_source(private_data) */
    uint64_t (*get_page)(vfs_node_t* node, uint64_t offset);
    int64_t (*append)(vfs_node_t* node, const void* buf, uint64_t count, uint64_t* offset);
} vfs_file_ops_t;

typedef struct vfs_fs {
    char            name[16];
    vfs_node_t*     root;
    vfs_file_ops_t* ops;
    int             read_only;
    int             watch_content;
    int             strict_dir_search; /* persistent Unix directory mode */
    int             mappable; /* finite, seekable storage backing */
    int             share_regular_pos; /* opt-in positioned files; inert close hook */
} vfs_fs_t;

typedef struct vfs_path_label vfs_path_label_t;

typedef struct vfs_regular_pos vfs_regular_pos_t;

typedef struct vfs_fd {
    vfs_node_t* node;
    union {
        uint64_t offset;  /* used only by legacy, non-shared slots */
        vfs_regular_pos_t* regular_pos;
    };
    int         flags;
    int         used;
    unsigned    fd_flags;
    unsigned    shares_regular_pos;
    uint64_t    opened_path;
    uint64_t    open_cookie;
    vfs_path_label_t* path_label;
} vfs_fd_t;

/* Keep the boot-resident process descriptor tables at their prior size. */
_Static_assert(sizeof(vfs_fd_t) == 56, "vfs descriptor slot size");
static inline vfs_regular_pos_t* vfs_fd_regular_pos(const vfs_fd_t* fd) {
    return fd->shares_regular_pos ? fd->regular_pos : 0;
}

err_t vfs_init(void);
err_t vfs_mount(const char* path, vfs_fs_t* fs);
vfs_node_t* vfs_find(const char* path);
void vfs_put_node(vfs_node_t* node);
void vfs_hold_path_label(vfs_path_label_t* label);
void vfs_drop_path_label(vfs_path_label_t* label);
/* The caller must hold the owning FD table lock or a label reference. */
const char* vfs_path_label_text(const vfs_path_label_t* label);
vfs_node_t* vfs_find_nofollow(const char* path);
int  vfs_open(const char* path, int flags);
int  vfs_close(int fd);
void vfs_close_on_exec(void);
int  vfs_dup_fd(int source, int target, int minfd);
int  vfs_fcntl_fd(int fd, int cmd, long arg);
int64_t vfs_read(int fd, void* buf, uint64_t count);
int64_t vfs_write(int fd, const void* buf, uint64_t count);
int64_t vfs_write_checked(int fd,const void* buf,uint64_t count,int* missing);
int64_t vfs_lseek(int fd, int64_t offset, int whence);
int  vfs_register_fs(vfs_fs_t* fs);
int  vfs_create(const char* path, int is_dir);
int  vfs_unlink(const char* path);
int  vfs_link(const char* target, const char* linkpath);
int  vfs_rename(const char* oldpath, const char* newpath);
int  vfs_rename_local(const char* dir, const char* old_name, const char* new_name);
int  vfs_mkdir(const char* path);
int  vfs_create_setup_home(const char* name);
int  vfs_rmdir(const char* path);
int  vfs_stat(const char* path, vfs_stat_t* st);
int  vfs_ftruncate(int fd, uint64_t size);
int  vfs_chmod(const char* path, uint32_t mode);
int  vfs_lock(const char* path);
int  vfs_unlock(const char* path);
int  vfs_symlink(const char* target, const char* linkpath);
int  vfs_readlink(const char* path, char* buf, uint64_t size);
int  vfs_ioctl(int fd, uint64_t request, void* argp);
int  vfs_poll(int fd, int events, int* revents);
uint64_t vfs_poll_cookie(int fd,const vfs_node_t* exclude_fs);
int vfs_poll_matches(int fd,uint64_t cookie);
const void* vfs_poll_source(int fd,uint64_t cookie);
int vfs_poll_expected(int fd,uint64_t cookie,int events,int* revents,uint64_t* epochs);
int vfs_poll_edge(int fd, int events, int* revents, uint64_t epochs[VFS_POLL_EPOCHS]);
vfs_fd_t* vfs_get_fd_table(void);
void vfs_regular_pos_hold(vfs_regular_pos_t* pos);
void vfs_regular_pos_put(vfs_regular_pos_t* pos);
int vfs_dir_name_at(int fd, uint32_t index, char name[OP_DIR_NAME_CAP]);

#endif
