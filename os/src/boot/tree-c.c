#include <fcntl.h>
#include <file_info.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define MAX_PATH 256
#define MAX_DEPTH 12
#define MAX_ENTRIES 4096

static unsigned entries, errors;

static void print_name(const char *name) {
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p)
        putchar((*p < 32 || *p >= 127) ? '?' : *p);
}

static int walk(char path[MAX_PATH], size_t len, unsigned level, unsigned depth) {
    if (!depth) return 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) { puts("tree: cannot open directory"); return -1; }
    for (unsigned idx = 0;; ++idx) {
        char name[OP_DIR_NAME_CAP];
        int got = dir_name_at(fd, idx, name);
        if (!got) break;
        if (got < 0) { ++errors; break; }
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        if (entries == MAX_ENTRIES) { close(fd); return 1; }
        ++entries;
        size_t n = strlen(name), tail = len + (path[len-1] != '/');
        if (tail + n >= MAX_PATH) { ++errors; continue; }
        if (tail != len) path[len] = '/';
        memcpy(path + tail, name, n + 1);
        vfs_stat_t st;
        int ok = file_lstat(path, &st) == 0;
        int symlink = ok && (st.flags & OP_FILE_SYMLINK);
        int directory = ok && !symlink && (st.flags & OP_FILE_DIRECTORY);
        for (unsigned j = 0; j < level; ++j) printf("    ");
        printf("|-- ");
        print_name(name);
        puts(directory ? "/" : symlink ? "@" : ok ? "" : " [unreadable]");
        if (!ok) ++errors;
        if (directory) {
            int rc = walk(path, tail + n, level + 1, depth - 1);
            if (rc > 0) { close(fd); return rc; }
            if (rc < 0) ++errors;
        }
        path[len] = 0;
    }
    close(fd);
    return 0;
}

int main(int argc, char **argv) {
    const char *name = ".";
    unsigned depth = 4;
    int i = 1;
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        puts("Usage: tree [-L 1..12] [directory]"); return 0;
    }
    if (i < argc && !strcmp(argv[i], "-L")) {
        if (++i == argc || !argv[i][0]) goto usage;
        depth = 0;
        for (const char *p = argv[i++]; *p; ++p) {
            if (*p < '0' || *p > '9') goto usage;
            depth = 10 * depth + (unsigned)(*p - '0');
            if (depth > MAX_DEPTH) goto usage;
        }
        if (!depth) goto usage;
    }
    if (i < argc) name = argv[i++];
    if (i != argc || !name[0] || name[0] == '-') goto usage;
    char path[MAX_PATH];
    if (name[0] == '/') {
        if (strlen(name) >= sizeof path) goto usage;
        strcpy(path, name);
    } else {
        if (!getcwd(path, sizeof path)) { puts("tree: cannot read working directory"); return 1; }
        if (strcmp(name, ".")) {
            size_t n = strlen(path);
            if (n + strlen(name) + 1 >= sizeof path) goto usage;
            if (path[n-1] != '/') path[n++] = '/';
            strcpy(path + n, name);
        }
    }
    vfs_stat_t st;
    if (file_lstat(path, &st) || !(st.flags & OP_FILE_DIRECTORY) || (st.flags & OP_FILE_SYMLINK)) {
        puts("tree: expected a directory (symbolic links are not followed)"); return 1;
    }
    print_name(name);
    puts("");
    int result = walk(path, strlen(path), 0, depth);
    if (result > 0) puts("tree: entry limit reached");
    if (errors) puts("tree: some entries could not be read");
    return result != 0 || errors != 0;
usage:
    puts("Usage: tree [-L 1..12] [directory]");
    return 2;
}
