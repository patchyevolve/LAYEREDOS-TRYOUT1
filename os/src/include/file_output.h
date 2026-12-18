#ifndef OPERTUR_FILE_OUTPUT_H
#define OPERTUR_FILE_OUTPUT_H

#include <fcntl.h>
#include <file_info.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

struct file_output {
    char temporary[256];
    int parent;
    int fd;
};

/* Publish only into a directory owned by the caller, reached through
 * directories that neither groups nor other users can modify. Limit this
 * first file-output interface to a name in the current directory. */
static inline int output_paths(const char *name, char dir[256], char path[256]) {
    size_t len = strlen(name);
    if (!len || len >= 64 || name[0] == '.') return -1;
    for (size_t i = 0; i < len; ++i)
        if ((unsigned char)name[i] < 32 || (unsigned char)name[i] >= 127 || name[i] == '/')
            return -1;
    if (!getcwd(dir, 256) || dir[0] != '/') return -1;
    uid_t uid = geteuid();
    vfs_stat_t st;
    if (file_lstat("/", &st) || st.uid || (st.mode & 022) ||
        (st.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK)) != OP_FILE_DIRECTORY)
        return -1;
    for (char *p = dir + 1; *p; ++p) {
        if (*p != '/') continue;
        *p = 0;
        int bad = file_lstat(dir, &st) || (st.uid && st.uid != uid) || (st.mode & 022) ||
            (st.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK)) != OP_FILE_DIRECTORY;
        *p = '/';
        if (bad) return -1;
    }
    if (file_lstat(dir, &st) || st.uid != uid || (st.mode & 022) || !(st.mode & 0200) ||
        (st.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK)) != OP_FILE_DIRECTORY)
        return -1;
    const char *slash = dir[1] ? "/" : "";
    int n = snprintf(path, 256, "%s%s%s", dir, slash, name);
    return n > 0 && n < 256 ? 0 : -1;
}


static inline int file_output_begin(struct file_output *out, const char *dir) {
    static const char digits[] = "0123456789abcdef";
    uint8_t nonce[12];
    if (getrandom(nonce, sizeof nonce, 0) != sizeof nonce) return -1;
    char hex[2 * sizeof nonce + 1];
    for (size_t i = 0; i < sizeof nonce; ++i) {
        hex[2*i] = digits[nonce[i] >> 4];
        hex[2*i+1] = digits[nonce[i] & 15];
    }
    hex[sizeof hex - 1] = 0;
    int n = snprintf(out->temporary, sizeof out->temporary, "%s%s.output-%s.part",
                     dir, dir[1] ? "/" : "", hex);
    if (n < 0 || (size_t)n >= sizeof out->temporary) return -1;
    out->parent = open(dir, O_RDONLY);
    if (out->parent < 0) return -1;
    out->fd = open(out->temporary, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (out->fd < 0) { close(out->parent); return -1; }
    if (chmod(out->temporary, 0600)) {
        close(out->fd);
        unlink(out->temporary);
        close(out->parent);
        return -1;
    }
    return 0;
}

static inline int file_output_write(struct file_output *out, const void *data, size_t len) {
    const uint8_t *body = data;
    for (size_t off = 0; off < len;) {
        ssize_t amount = write(out->fd, body + off, len - off);
        if (amount <= 0) return -1;
        off += (size_t)amount;
    }
    return 0;
}

/* Return 0 on success, 1 if published but not confirmed durable, or -1
 * without a new destination. Close all staging handles in every case. */
static inline int file_output_finish(struct file_output *out, const char *path,
                                     int publish, int *cleanup_error) {
    int failed = !publish;
    if (!failed && fsync(out->fd)) failed = 1;
    if (close(out->fd)) failed = 1;
    /* Link publication does not clobber even if a file arrived while we
     * were writing. The synced file becomes visible under its final name. */
    if (!failed && link(out->temporary, path)) failed = 1;
    *cleanup_error = unlink(out->temporary);
    int sync_error = fsync(out->parent);
    close(out->parent);
    return failed ? -1 : sync_error ? 1 : 0;
}

#endif
