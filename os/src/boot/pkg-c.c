/* Bounded local package verification and installation. */
#include <fcntl.h>
#include <file_info.h>
#include <pkg_paths.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#ifdef PKG_REPO
#include <errno.h>
#include <stdlib.h>
#include <time.h>
#include <pkg_selection.h>
#include "../lib/libuser/syscall.h"
#include "../https/pkg_repo_fetch.h"
#endif
#include "../libtls/sha256.h"
#ifdef PKG_SIGNED
#include "../https/pkg_signature.h"
#endif

#define ARCHIVE_MAX (128U * 1024U)
#define TAR_BLOCK 512U

static unsigned char archive[ARCHIVE_MAX + 1];
#define BUNDLE_MAX_MEMBERS 8
#define BUNDLE_MAGIC "OPERtur-bundle-1\n"
#define BUNDLE_ID_BYTES 32
#define BUNDLE_HEAD_BYTES (sizeof(BUNDLE_MAGIC) - 1 + BUNDLE_ID_BYTES)
struct member_file {
    char name[33];
    const unsigned char* data;
    size_t size;
};

#define DEP_MAX 4
#define DEP_APP 1
#define DEP_LIBRARY 2
struct pkg_requirement { char name[33], version[25]; };
struct package {
    char name[33], version[25];
    const unsigned char *payload;
    size_t size;
    int count, command, managed, requires;
    const unsigned char* path_plan;
    size_t path_plan_len;
    struct pkg_requirement need[DEP_MAX];
    struct member_file files[BUNDLE_MAX_MEMBERS];
};

static int hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static int parse_sha256(const char *text, unsigned char digest[32]) {
    if (strlen(text) != 64) return -1;
    for (unsigned i = 0; i < 32; ++i) {
        int a = hex(text[2*i]), b = hex(text[2*i+1]);
        if (a < 0 || b < 0) return -1;
        digest[i] = (unsigned char)((a << 4) | b);
    }
    return 0;
}

static int zeroes(const unsigned char *p, size_t n) {
    while (n--) if (*p++) return 0;
    return 1;
}

static int octal(const unsigned char *p, unsigned n, size_t *result) {
    unsigned i = 0;
    size_t value = 0;
    while (i < n && p[i] == ' ') ++i;
    if (i == n || p[i] < '0' || p[i] > '7') return -1;
    while (i < n && p[i] >= '0' && p[i] <= '7') {
        if (value > (ARCHIVE_MAX - (p[i] - '0')) / 8) return -1;
        value = value * 8 + (p[i++] - '0');
    }
    while (i < n) if (p[i] != ' ' && p[i] != 0) return -1; else ++i;
    *result = value;
    return 0;
}

static int member(const unsigned char *h, const char *name, size_t *len) {
    size_t n = strlen(name), checksum, sum = 0;
    if (memcmp(h, name, n) || !zeroes(h + n, 100 - n) ||
        memcmp(h + 257, "ustar\0" "00", 8) ||
        !zeroes(h + 345, 155) || !zeroes(h + 157, 100) ||
        (h[156] != '0' && h[156] != 0) || octal(h + 124, 12, len) ||
        octal(h + 148, 8, &checksum)) return -1;
    for (unsigned i = 0; i < TAR_BLOCK; ++i)
        sum += i >= 148 && i < 156 ? ' ' : h[i];
    return sum == checksum ? 0 : -1;
}

static int field(const unsigned char **src, const unsigned char *end,
                 const char *prefix, char *dst, size_t cap, int version) {
    const unsigned char *s = *src;
    size_t key = strlen(prefix), n = 0;
    if ((size_t)(end - s) < key || memcmp(s, prefix, key)) return -1;
    s += key;
    while (s < end && *s != '\n') {
        unsigned char c = *s++;
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
              (n && (c == '-' || (version && c == '.')))) || n + 1 >= cap)
            return -1;
        dst[n++] = c;
    }
    if (!n || s == end) return -1;
    dst[n] = 0;
    *src = s + 1;
    return 0;
}

static int dependency_fields(const unsigned char *data, const unsigned char *end,
                             struct package *pkg) {
    static const char app[] = "format=app\n", lib[] = "format=library\n";
    size_t len = (size_t)(end-data);
    if (len >= sizeof app - 1 && !memcmp(data, app, sizeof app - 1)) {
        pkg->managed = DEP_APP;
        data += sizeof app - 1;
    } else if (len >= sizeof lib - 1 && !memcmp(data, lib, sizeof lib - 1)) {
        pkg->managed = DEP_LIBRARY;
        data += sizeof lib - 1;
    } else return -1;
    while (data != end) {
        if (pkg->requires == DEP_MAX) return -1;
        struct pkg_requirement *req = &pkg->need[pkg->requires];
        if (field(&data, end, "require=", req->name, sizeof req->name, 0) ||
            field(&data, end, "version=", req->version, sizeof req->version, 1) ||
            (pkg->requires && strcmp(pkg->need[pkg->requires-1].name, req->name) >= 0))
            return -1;
        ++pkg->requires;
    }
    return pkg->managed == DEP_APP && !pkg->requires ? -1 : 0;
}

static int bundle_name(const char* s) {
    size_t n = strlen(s);
    if (!n || n >= sizeof(((struct member_file*)0)->name)) return 0;
    for (size_t i = 0; i < n; ++i)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'z') ||
              (i && (s[i] == '.' || s[i] == '-' || s[i] == '_')))) return 0;
    return 1;
}

static int parse(const unsigned char *input, size_t len, struct package *pkg) {
    static const char title[] = "[package]\n", bundle[] = "format=bundle\n",
                      command[] = "format=command\n", system[] = "format=system\n";
    static struct pkg_path_entry system_map[PKG_PATH_FILES];
    int system_count = 0;
    unsigned matched = 0;
    size_t offset = 0;
    int is_bundle = 0, i = 0;
    memset(pkg, 0, sizeof *pkg);
    if (len % TAR_BLOCK) return -1;
    while (len - offset >= TAR_BLOCK && !zeroes(input + offset, TAR_BLOCK)) {
        size_t size;
        char name[101];
        if (i && is_bundle) {
            if (pkg->count == BUNDLE_MAX_MEMBERS || memcmp(input + offset, "data/", 5))
                return -1;
            const unsigned char* h = input + offset;
            size_t n = 5;
            while (n < 100 && h[n]) { name[n] = (char)h[n]; ++n; }
            if (n == 100) return -1;
            memcpy(name, "data/", 5);
            name[n] = 0;
            if (!bundle_name(name + 5)) return -1;
            for (int m = 0; m < pkg->count; ++m)
                if (!strcmp(pkg->files[m].name, name + 5)) return -1;
        } else {
            if (i > 1) return -1;
            strcpy(name, i ? "data/payload" : "metadata.ini");
        }
        if (member(input + offset, name, &size)) return -1;
        offset += TAR_BLOCK;
        size_t padded = (size + TAR_BLOCK - 1) & ~(TAR_BLOCK - 1);
        if (padded > len - offset || !size ||
            !zeroes(input + offset + size, padded - size)) return -1;
        const unsigned char *data = input + offset, *end = data + size;
        if (!i) {
            if (size < sizeof title - 1 || memcmp(data, title, sizeof title - 1)) return -1;
            data += sizeof title - 1;
            if (field(&data, end, "name=", pkg->name, sizeof pkg->name, 0) ||
                field(&data, end, "version=", pkg->version, sizeof pkg->version, 1))
                return -1;
            if (data != end) {
                size_t rest = (size_t)(end - data);
                if (rest == sizeof bundle - 1 && !memcmp(data, bundle, rest))
                    is_bundle = 1;
                else if (rest == sizeof command - 1 && !memcmp(data, command, rest))
                    pkg->command = 1;
                else if (rest >= sizeof system - 1 && !memcmp(data, system, sizeof system - 1)) {
                    if (!pkg_path_version(pkg->version)) return -1;
                    pkg->path_plan = data + sizeof system - 1;
                    pkg->path_plan_len = (size_t)(end - pkg->path_plan);
                    system_count = pkg_path_metadata(pkg->path_plan, end, system_map);
                    if (system_count < 1) return -1;
                    is_bundle = 1;
                } else if (dependency_fields(data, end, pkg)) return -1;
            }
        } else if (is_bundle) {
            if (system_count) {
                unsigned row;
                for (row = 0; row < (unsigned)system_count; row++)
                    if (!strcmp(system_map[row].source, name + 5)) break;
                if (row == (unsigned)system_count || (matched & (1U << row))) return -1;
                matched |= 1U << row;
            }
            struct member_file* f = &pkg->files[pkg->count++];
            strcpy(f->name, name + 5);
            f->data = data;
            f->size = size;
        } else {
            pkg->payload = data;
            pkg->size = size;
        }
        offset += padded;
        ++i;
    }
    if (is_bundle) pkg->size = len;
    if ((system_count && pkg->count != system_count) ||
        (is_bundle ? (!system_count && pkg->count < 2) : i != 2) ||
        len - offset < 2 * TAR_BLOCK)
        return -1;
    return zeroes(input + offset, len - offset) ? 0 : -1;
}

static int load(const char *path, size_t *len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    *len = 0;
    while (*len < sizeof archive) {
        int n = read(fd, archive + *len, sizeof archive - *len);
        if (n < 0) { close(fd); return -1; }
        if (!n) break;
        *len += n;
    }
    close(fd);
    return *len <= ARCHIVE_MAX ? 0 : -1;
}

static int package_name(const char *name) {
    size_t len = strlen(name);
    if (!len || len > 32) return 0;
    for (size_t i = 0; i < len; ++i) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || (i && c == '-')))
            return 0;
    }
    return 1;
}

static int package_dir(void) {
    vfs_stat_t dir;
    return file_lstat("/packages", &dir) == 0 && dir.uid == 0 &&
           (dir.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK)) == OP_FILE_DIRECTORY &&
           !(dir.mode & 022);
}

struct paths {
    char payload[64], stage[64], receipt[64], receipt_stage[64], bundle_stage[64];
};

static void paths_for(const char* name, struct paths* p) {
    snprintf(p->payload, sizeof p->payload, "/packages/%s", name);
    snprintf(p->stage, sizeof p->stage, "/packages/.%s.stage", name);
    snprintf(p->receipt, sizeof p->receipt, "/packages/.%s.receipt", name);
    snprintf(p->receipt_stage, sizeof p->receipt_stage, "/packages/.%s.pending", name);
    snprintf(p->bundle_stage, sizeof p->bundle_stage, "/packages/.%s.bundle-stage", name);
}

static int write_all(int fd, const void* data, size_t len) {
    for (size_t off = 0; off < len;) {
        int n = write(fd, (const char*)data + off, len - off);
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static void digest_text(const unsigned char* data, size_t len, char text[65]) {
    unsigned char digest[32];
    static const char digits[] = "0123456789abcdef";
    tls_sha256(data, len, digest);
    for (unsigned i = 0; i < sizeof digest; ++i) {
        text[2*i] = digits[digest[i] >> 4];
        text[2*i+1] = digits[digest[i] & 15];
    }
    text[64] = 0;
}

static int regular_root_file(const char* path) {
    vfs_stat_t st;
    return !file_lstat(path, &st) && st.uid == 0 && !(st.mode & 022) &&
           !(st.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK));
}

#ifdef PKG_SIGNED
#define PKG_KEY_DIR "/pkg-keys"
#define PKG_KEY_MAX 1024U

static int trusted_directory(const char *path) {
    vfs_stat_t st;
    return !file_lstat(path, &st) && st.uid == 0 && !(st.mode & 022) &&
        (st.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK)) == OP_FILE_DIRECTORY;
}

/* cap includes a sentinel byte so excess input is never silently truncated. */
static size_t read_bounded(const char *path, unsigned char *buf, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    size_t off = 0;
    while (off < cap) {
        int n = read(fd, buf + off, cap - off);
        if (n < 0) { close(fd); return 0; }
        if (!n) break;
        off += (size_t)n;
    }
    return close(fd) || off == cap ? 0 : off;
}

static size_t load_publisher_key(const char *key_id, const unsigned char pin[32],
                                 unsigned char key[PKG_KEY_MAX + 1]) {
    unsigned char hash[32];
    char path[sizeof PKG_KEY_DIR + 38];
    if (!package_name(key_id) || !trusted_directory("/") || !trusted_directory(PKG_KEY_DIR)) {
        puts("PKG: missing or unsafe publisher trust directory or key ID");
        return 0;
    }
    snprintf(path, sizeof path, PKG_KEY_DIR "/%s.der", key_id);
    if (!regular_root_file(path)) { puts("PKG: unknown or unsafe publisher key"); return 0; }
    size_t key_len = read_bounded(path, key, PKG_KEY_MAX + 1);
    if (!key_len) { puts("PKG: unreadable or oversized publisher key"); return 0; }
    tls_sha256(key, key_len, hash);
    if (memcmp(pin, hash, sizeof hash)) {
        puts("PKG: publisher key fingerprint mismatch");
        return 0;
    }
    return key_len;
}

static int authenticate_bytes(const char *domain, const unsigned char *bytes, size_t len,
                              const unsigned char *key, size_t key_len,
                              const unsigned char sig[PKG_RSA_SIGNATURE_BYTES]) {
    unsigned char hash[32];
    tls_sha256_ctx ctx;
    tls_sha256_init(&ctx);
    tls_sha256_update(&ctx, (const unsigned char *)domain, strlen(domain));
    tls_sha256_update(&ctx, bytes, len);
    tls_sha256_final(&ctx, hash);
    return pkg_rsa_pss_verify(key, key_len, hash, sig);
}

static int verify_signature(const char *sig_path, const char *key_id,
                            const unsigned char pin[32], size_t len) {
    unsigned char key[PKG_KEY_MAX + 1], sig[PKG_RSA_SIGNATURE_BYTES + 1];
    size_t key_len = load_publisher_key(key_id, pin, key);
    if (!key_len) return -1;
    if (read_bounded(sig_path, sig, sizeof sig) != PKG_RSA_SIGNATURE_BYTES) {
        puts("PKG: signature missing or wrong length");
        return -1;
    }
    if (authenticate_bytes("OPERtur-PKG-SIGN-v1\n", archive, len, key, key_len, sig)) {
        puts("PKG: publisher signature rejected");
        return -1;
    }
    return 0;
}
#endif

static int receipt_text(const struct package* pkg, char receipt[192], char hash[65]) {
    digest_text(pkg->payload, pkg->size, hash);
    return snprintf(receipt, 192, "[installed]\nname=%s\nversion=%s\npayload-sha256=%s\n",
                    pkg->name, pkg->version, hash);
}

#ifdef PKG_REPO
static int dep_reserved(const char *name);
static int dep_query(const char *name, int remove);
static int dep_list(unsigned *count);
#endif

static int install(const struct package *pkg) {
#ifdef PKG_REPO
    if (dep_reserved(pkg->name)) { puts("PKG: name reserved by a dependency install"); return 1; }
#endif
    if (!package_dir()) { puts("PKG: install requires a trusted /packages directory"); return 1; }
    struct paths p;
    paths_for(pkg->name, &p);
    int fd = open(p.stage, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) { puts("PKG: package directory or staging unavailable"); return 1; }

    int written = write_all(fd, pkg->payload, pkg->size) == 0;
    if (close(fd)) written = 0;
    char receipt[192], hash[65];
    int len = receipt_text(pkg, receipt, hash);
    int receipt_fd = -1, written_receipt = 0;
    if (written && len > 0 && (size_t)len < sizeof receipt)
        receipt_fd = open(p.receipt_stage, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (receipt_fd >= 0) {
        written_receipt = write_all(receipt_fd, receipt, len) == 0;
        if (close(receipt_fd)) written_receipt = 0;
    }

    /* An executable is linked into the command namespace only after its
     * receipt exists. A failed transfer never reaches this function. */
    if (pkg->command && written_receipt && chmod(p.stage, 0755)) written_receipt = 0;
    sync();
    int published = 0, recorded = 0;
    if (written_receipt && pkg->command) {
        vfs_stat_t existing;
        if (file_lstat(p.payload, &existing))
            recorded = link(p.receipt_stage, p.receipt) == 0;
        if (recorded) {
            sync();
            published = link(p.stage, p.payload) == 0;
        }
    } else if (written_receipt) {
        published = link(p.stage, p.payload) == 0;
        recorded = published && link(p.receipt_stage, p.receipt) == 0;
    }
    int committed = published && recorded;
    int clean = 1;
    if (published && !committed && unlink(p.payload)) clean = 0;
    if (recorded && !committed && unlink(p.receipt)) clean = 0;
    if (receipt_fd >= 0 && unlink(p.receipt_stage)) clean = 0;
    if (unlink(p.stage)) clean = 0;
    sync();
    if (!committed) {
        puts(clean ? "PKG: not installed (existing package or write failure)" :
                     "PKG: not installed; manual cleanup needed");
        return 1;
    }
    printf("PKG: installed %s %s%s\n", pkg->name, pkg->version,
           clean ? "" : " (staging needs manual cleanup)");
    return 0;
}

static int read_receipt(const char* name, const struct paths* p, struct package* pkg) {
    static const char heading[] = "[installed]\n", key[] = "payload-sha256=";
    char wanted[65], found[65];
    size_t len;
    if (!regular_root_file(p->receipt) || load(p->receipt, &len) ||
        len < sizeof heading - 1 || len >= 192 || memcmp(archive, heading, sizeof heading - 1))
        return -1;
    const unsigned char* cursor = archive + sizeof heading - 1;
    const unsigned char* end = archive + len;
    if (field(&cursor, end, "name=", pkg->name, sizeof pkg->name, 0) ||
        strcmp(name, pkg->name) ||
        field(&cursor, end, "version=", pkg->version, sizeof pkg->version, 1) ||
        end - cursor != sizeof key - 1 + 65 || memcmp(cursor, key, sizeof key - 1) ||
        end[-1] != '\n') return -1;
    cursor += sizeof key - 1;
    for (unsigned i = 0; i < 64; ++i) {
        if (hex((char)cursor[i]) < 0) return -1;
        wanted[i] = (char)cursor[i];
    }
    wanted[64] = 0;
    if (!regular_root_file(p->payload) || load(p->payload, &len)) return -1;
    digest_text(archive, len, found);
    if (strcmp(found, wanted)) return -1;
    pkg->size = len;
    return 0;
}

static void bundle_header(unsigned char* header, const unsigned char* digest) {
    memcpy(header, BUNDLE_MAGIC, sizeof(BUNDLE_MAGIC) - 1);
    memcpy(header + sizeof(BUNDLE_MAGIC) - 1, digest, BUNDLE_ID_BYTES);
}

static int read_bundle(const char* name, const struct paths* p, struct package* pkg) {
    if (!regular_root_file(p->payload)) return -1;
    int fd = open(p->payload, O_RDONLY);
    if (fd < 0) return -1;
    unsigned char head[BUNDLE_HEAD_BYTES], actual[BUNDLE_ID_BYTES];
    int n = read(fd, head, sizeof head);
    if (n != sizeof head || memcmp(head, BUNDLE_MAGIC, sizeof(BUNDLE_MAGIC) - 1)) {
        close(fd);
        return -1;
    }
    size_t off = 0;
    while (off < sizeof archive) {
        n = read(fd, archive + off, sizeof archive - off);
        if (n <= 0) break;
        off += (size_t)n;
    }
    if (close(fd) || n < 0 || off > ARCHIVE_MAX) return -1;
    tls_sha256(archive, off, actual);
    if (memcmp(actual, head + sizeof(BUNDLE_MAGIC) - 1, sizeof actual) ||
        parse(archive, off, pkg) || !pkg->count || strcmp(name, pkg->name)) return -1;
    return 0;
}

/* Compare a reserved stage against the independently pinned input held in
 * archive[]. A truncated matching prefix is recoverable; foreign bytes aren't. */
static int match_stage(const char* path, const unsigned char* head, size_t len) {
    if (!regular_root_file(path)) return -1;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    unsigned char data[512];
    size_t total = BUNDLE_HEAD_BYTES + len, off = 0;
    int result = 0;
    for (;;) {
        int n = read(fd, data, sizeof data);
        if (n < 0 || (size_t)n > total - off) { result = -1; break; }
        if (!n) { result = off == total ? 1 : 0; break; }
        for (int i = 0; i < n; ++i, ++off) {
            unsigned char expected = off < BUNDLE_HEAD_BYTES ? head[off] :
                archive[off - BUNDLE_HEAD_BYTES];
            if (data[i] != expected) { close(fd); return -1; }
        }
    }
    return close(fd) ? -1 : result;
}

#ifdef PKG_BUNDLE_TEST_GATE
static int bundle_cut;
static void check_cut(int point, int fd) {
    if (bundle_cut != point) return;
    if (fsync(fd)) { puts("BUNDLE CUT: flush failed"); return; }
    printf("BUNDLE CUT %d\n", point);
    const struct timespec delay = {0, 100000000};
    for (;;) nanosleep(&delay, NULL);
}
#else
#define check_cut(point, fd) ((void)0)
#endif

static int publish_bundle(const struct package* pkg, const struct paths* p) {
    int fd = open(p->bundle_stage, O_RDONLY);
    if (fd < 0) return 1;
    int ret = 1;
    if (fsync(fd)) puts("PKG: bundle stage flush failed");
    else {
        vfs_stat_t staged, final;
        if (file_lstat(p->bundle_stage, &staged) || link(p->bundle_stage, p->payload))
            puts("PKG: bundle names already occupied or publication failed; stage kept");
        else if (file_lstat(p->payload, &final) || staged.inode != final.inode || fsync(fd))
            puts("PKG: bundle publication uncertain; recovery required");
        else {
            check_cut(2, fd);
            if (unlink(p->bundle_stage) || fsync(fd))
                puts("PKG: bundle published; staging cleanup needs recovery");
            else {
                printf("PKG: installed bundle %s %s (%u files)\n",
                       pkg->name, pkg->version, (unsigned)pkg->count);
                ret = 0;
            }
        }
    }
    return close(fd) ? 1 : ret;
}

static int install_bundle(const struct package* pkg, const unsigned char* digest) {
#ifdef PKG_REPO
    if (dep_reserved(pkg->name)) { puts("PKG: name reserved by a dependency install"); return 1; }
#endif
    struct paths p;
    paths_for(pkg->name, &p);
    vfs_stat_t st;
    if (!package_dir() || !file_lstat(p.payload, &st) || !file_lstat(p.receipt, &st) ||
        !file_lstat(p.receipt_stage, &st)) {
        puts("PKG: bundle requires an unoccupied name in a trusted package directory");
        return 1;
    }
    unsigned char head[BUNDLE_HEAD_BYTES];
    bundle_header(head, digest);
    int fd = open(p.bundle_stage, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) { puts("PKG: bundle staging busy; use recover"); return 1; }
    size_t half = pkg->size / 2;
    int written = !write_all(fd, head, sizeof head) && !write_all(fd, archive, half);
    if (written) check_cut(1, fd);
    if (written) written = !write_all(fd, archive + half, pkg->size - half) && !fsync(fd);
    if (close(fd)) written = 0;
    if (!written || match_stage(p.bundle_stage, head, pkg->size) != 1) {
        puts("PKG: bundle staging incomplete; no package published");
        return 1;
    }
    return publish_bundle(pkg, &p);
}

static int recover_bundle(const struct package* pkg, const unsigned char* digest) {
    struct paths p;
    vfs_stat_t staged, final;
    paths_for(pkg->name, &p);
    if (!package_dir()) return 1;
    unsigned char head[BUNDLE_HEAD_BYTES];
    bundle_header(head, digest);
    int has_stage = !file_lstat(p.bundle_stage, &staged);
    int has_final = !file_lstat(p.payload, &final);
    if (has_final) {
        if (match_stage(p.payload, head, pkg->size) != 1 ||
            (has_stage && (staged.inode != final.inode || !regular_root_file(p.bundle_stage)))) {
            puts("PKG: recovery refused (bundle name already occupied)");
            return 1;
        }
        int fd = open(p.payload, O_RDONLY);
        if (fd < 0) return 1;
        int ret = fsync(fd) || (has_stage && (unlink(p.bundle_stage) || fsync(fd)));
        if (close(fd)) ret = 1;
        if (ret) return 1;
        printf("PKG: recovered bundle %s %s (%u files)\n",
               pkg->name, pkg->version, (unsigned)pkg->count);
        return 0;
    }
    if (!has_stage) { puts("PKG: no staged bundle"); return 1; }
    if (!file_lstat(p.receipt, &final) || !file_lstat(p.receipt_stage, &final)) {
        puts("PKG: legacy receipt occupies this package name");
        return 1;
    }
    int state = match_stage(p.bundle_stage, head, pkg->size);
    if (state < 0) { puts("PKG: recovery refused (staging prefix differs)"); return 1; }
    if (state == 1) return publish_bundle(pkg, &p);
    if (unlink(p.bundle_stage)) return 1;
    return install_bundle(pkg, digest);
}

static int bundle_contents(const char* name, const char* member_name) {
    struct paths p;
    struct package pkg;
    if (!package_name(name) || !package_dir()) return 1;
    paths_for(name, &p);
    if (read_bundle(name, &p, &pkg)) {
        puts("PKG: no matching verified bundle");
        return 1;
    }
    for (int i = 0; i < pkg.count; ++i) {
        const struct member_file* f = &pkg.files[i];
        if (!member_name)
            printf("PKG: member %s (%u bytes)\n", f->name, (unsigned)f->size);
        else if (!strcmp(member_name, f->name)) return write_all(1, f->data, f->size) != 0;
    }
    if (member_name) puts("PKG: member not found");
    return member_name != NULL;
}

static int remove_bundle(const char* name, const struct paths* p) {
    int fd = open(p->bundle_stage, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) { puts("PKG: bundle staging busy"); return 1; }
    struct package pkg;
    int ret = read_bundle(name, p, &pkg) || unlink(p->payload) || fsync(fd);
    if (unlink(p->bundle_stage) || fsync(fd)) ret = 1;
    if (close(fd)) ret = 1;
    if (ret) { puts("PKG: bundle removal failed or not confirmed"); return 1; }
    printf("PKG: removed bundle %s\n", name);
    return 0;
}

static int inspect_package(const char *name, int remove) {
    struct paths p;
    struct package pkg;
    if (!package_name(name) || !package_dir() || (remove && geteuid())) {
        puts("PKG: operation refused");
        return 1;
    }
    paths_for(name, &p);
    if (!remove) {
        if (read_receipt(name, &p, &pkg)) {
            if (!read_bundle(name, &p, &pkg)) {
                printf("PKG: installed bundle %s %s (%u files)\n",
                       pkg.name, pkg.version, (unsigned)pkg.count);
                return 0;
            }
            puts("PKG: no matching verified installation");
            return 1;
        }
        printf("PKG: installed %s %s (%u bytes)\n", pkg.name, pkg.version, (unsigned)pkg.size);
        return 0;
    }
    if (!read_bundle(name, &p, &pkg)) return remove_bundle(name, &p);
    int lock = open(p.stage, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (lock < 0) { puts("PKG: package staging busy"); return 1; }
    close(lock);
    int verified = read_receipt(name, &p, &pkg) == 0;
    int removed = verified && unlink(p.payload) == 0;
    int receipt_removed = removed && unlink(p.receipt) == 0;
    int clean = unlink(p.stage) == 0;
    sync();
    if (!receipt_removed || !clean) {
        puts(removed ? "PKG: payload removed; manual cleanup needed" :
                       "PKG: package not removed (no matching verified installation)");
        return 1;
    }
    printf("PKG: removed %s\n", name);
    return 0;
}

/* Quiescent recovery only. Never adopt a different inode even if its
 * data happens to equal the pinned package. The staged links are our proof. */
static int existing_link(const char* path, uint64_t inode) {
    vfs_stat_t st;
    if (file_lstat(path, &st)) return 0;
    return st.inode == inode && regular_root_file(path) ? 1 : -1;
}

static int recover(const struct package* pkg) {
    struct paths p;
    vfs_stat_t staged, pending;
    char receipt[192], hash[65], found[65];
    int expected = receipt_text(pkg, receipt, hash);
    size_t len;
    paths_for(pkg->name, &p);
    if (!package_dir() || expected <= 0 || (size_t)expected >= sizeof receipt ||
        !regular_root_file(p.stage) || !regular_root_file(p.receipt_stage) ||
        file_lstat(p.stage, &staged) || file_lstat(p.receipt_stage, &pending) ||
        load(p.stage, &len) || len != pkg->size) {
        puts("PKG: recovery refused (missing or incomplete staging)");
        return 1;
    }
    digest_text(archive, len, found);
    if (strcmp(found, hash) || load(p.receipt_stage, &len) ||
        len != (size_t)expected || memcmp(archive, receipt, len)) {
        puts("PKG: recovery refused (staging does not match pinned archive)");
        return 1;
    }
    int payload = existing_link(p.payload, staged.inode);
    int record = existing_link(p.receipt, pending.inode);
    if (payload < 0 || record < 0) {
        puts("PKG: recovery refused (installation names already occupied)");
        return 1;
    }
    if ((!payload && link(p.stage, p.payload)) || (!record && link(p.receipt_stage, p.receipt))) {
        puts("PKG: unable to publish recovery; staging preserved");
        return 1;
    }
    sync();
    if (unlink(p.receipt_stage) || unlink(p.stage)) {
        puts("PKG: recovered; staging needs manual cleanup");
        return 1;
    }
    sync();
    printf("PKG: recovered %s %s\n", pkg->name, pkg->version);
    return 0;
}

static int list_packages(void) {
    if (!package_dir()) {
        puts("PKG: list requires a trusted /packages directory");
        return 1;
    }
    int fd = open("/packages", O_RDONLY), complete = 0;
    unsigned count = 0;
    if (fd < 0) { puts("PKG: cannot open package index"); return 1; }
    for (unsigned i = 0; i <= 4096; ++i) {
        char name[OP_DIR_NAME_CAP];
        int ret = dir_name_at(fd, i, name);
        if (ret <= 0) { complete = ret == 0; break; }
        if (i == 4096) break;
        struct paths p;
        struct package pkg;
        if (!package_name(name)) continue;
        paths_for(name, &p);
        if (read_receipt(name, &p, &pkg)) {
            if (read_bundle(name, &p, &pkg)) continue;
            printf("PKG: installed bundle %s %s (%u files)\n",
                   pkg.name, pkg.version, (unsigned)pkg.count);
        } else printf("PKG: installed %s %s (%u bytes)\n",
                      pkg.name, pkg.version, (unsigned)pkg.size);
        ++count;
    }
    if (close(fd) || !complete) { puts("PKG: package index is incomplete"); return 1; }
#ifdef PKG_REPO
    if (dep_list(&count)) { puts("PKG: dependency index is incomplete"); return 1; }
#endif
    printf("PKG: %u verified package(s)\n", count);
    return 0;
}

#ifdef PKG_REPO
#define REPO_CONFIG "/pkg-repo.conf"
#define REPO_STATE "/pkg-repo.state"
#define REPO_LOCK "/pkg-repo.lock"
#define REPO_TRUST "/pkg-repo.pin"

static int repo_clock(uint64_t *now) {
    struct timespec t;
    if (clock_gettime(CLOCK_PLATFORM_UTC, &t) || t.tv_sec < 1577836800LL ||
        t.tv_sec >= 4102444800LL) {
        puts("PKG: trusted platform UTC unavailable");
        return -1;
    }
    *now = (uint64_t)t.tv_sec;
    return 0;
}

static int repo_record(const unsigned char config_pin[32], const unsigned char index_hash[32],
                       uint64_t revision) {
    static unsigned char data[PKG_REPO_STATE_MAX + 1];
    vfs_stat_t st;
    size_t len = 0;
    int exists = file_lstat(REPO_STATE, &st) == 0;
    if (exists) {
        if (st.uid || (st.mode & 022) || (st.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK)))
            goto invalid;
        len = read_bounded(REPO_STATE, data, sizeof data);
        if (!len) goto invalid;
    } else if (errno != ENOENT) goto invalid;
    int advance;
    int check = pkg_repo_check_state(data, len, config_pin, index_hash, revision, &advance);
    if (check == -2) { puts("PKG: repository index rollback or conflicting revision"); return -1; }
    if (check) goto invalid;
    if (!advance) return 0;
    char record[PKG_REPO_STATE_RECORD + 1];
    if (pkg_repo_make_state(record, config_pin, index_hash, revision)) goto invalid;
    int fd = open(REPO_STATE, O_WRONLY | O_APPEND | (exists ? 0 : O_CREAT | O_EXCL), 0600);
    if (fd < 0) goto invalid;
    int error = write_all(fd, record, PKG_REPO_STATE_RECORD) || fsync(fd);
    if (close(fd)) error = 1;
    if (!error) return 0;
invalid:
    puts("PKG: repository checkpoint unavailable or unsafe");
    return -1;
}

static int fetch_archive(const struct pkg_repo_config *cfg, const struct pkg_repo_index entry,
                         const unsigned char *ca, size_t ca_len, const unsigned char *key,
                         size_t key_len, unsigned char *data, struct package *pkg) {
    unsigned char sig[PKG_RSA_SIGNATURE_BYTES], digest[32];
    size_t sig_len, len;
    char path[80];
    snprintf(path, sizeof path, "/repo/%s-%s.pkg", entry.name, entry.version);
    /* Stage verified downloads in bounded memory: failures never create
     * package files or leave partial downloads in the filesystem. */
    if (pkg_repo_fetch(cfg, ca, ca_len, path, data, entry.size, &len)) return 1;
    if (len != entry.size) { puts("PKG: downloaded package size mismatch"); return 1; }
    tls_sha256(data, len, digest);
    if (memcmp(digest, entry.digest, sizeof digest)) { puts("PKG: downloaded package digest mismatch"); return 1; }
    snprintf(path, sizeof path, "/repo/%s-%s.sig", entry.name, entry.version);
    if (pkg_repo_fetch(cfg, ca, ca_len, path, sig, sizeof sig, &sig_len)) return 1;
    if (sig_len != sizeof sig ||
        authenticate_bytes("OPERtur-PKG-SIGN-v1\n", data, len, key, key_len, sig)) {
        puts("PKG: downloaded package signature rejected");
        return 1;
    }
    if (parse(data, len, pkg) || strcmp(pkg->name, entry.name) || strcmp(pkg->version, entry.version)) {
        puts("PKG: package metadata does not match verified index");
        return 1;
    }
    return 0;
}

#include "pkg-deps.inc"
#include "pkg-system.inc"

static int repo_locked_install(const struct pkg_repo_config *cfg, const char *name, int update,
                               const unsigned char config_pin[32], const unsigned char *ca,
                               size_t ca_len, const unsigned char *key, size_t key_len) {
    static unsigned char index_data[PKG_REPO_INDEX_MAX];
    unsigned char sig[PKG_RSA_SIGNATURE_BYTES], hash[32];
    struct pkg_repo_index entry;
    size_t index_len, sig_len;
    if (pkg_repo_fetch(cfg, ca, ca_len, "/repo/index", index_data, sizeof index_data, &index_len) ||
        pkg_repo_fetch(cfg, ca, ca_len, "/repo/index.sig", sig, sizeof sig, &sig_len)) return 1;
    if (sig_len != sizeof sig ||
        authenticate_bytes("OPERtur-INDEX-SIGN-v1\n", index_data, index_len, key, key_len, sig)) {
        puts("PKG: repository index signature rejected");
        return 1;
    }
    uint64_t now;
    if (repo_clock(&now)) return 1;
    int parsed = pkg_repo_parse_index(index_data, index_len, name, now, &entry);
    if (parsed == -2) { puts("PKG: repository index expired or outside freshness window"); return 1; }
    if (parsed) { puts("PKG: malformed signed repository index"); return 1; }
    if (entry.revision < cfg->floor) { puts("PKG: repository index below configured revision floor"); return 1; }
    tls_sha256(index_data, index_len, hash);
    if (repo_record(config_pin, hash, entry.revision)) return 1;
    if (!entry.found) { puts("PKG: package not present in verified index"); return 1; }

    struct package pkg;
    if (fetch_archive(cfg, entry, ca, ca_len, key, key_len, archive, &pkg)) return 1;
    if (pkg.managed) return dep_install(cfg, index_data, index_len, now, entry, &pkg,
                                        ca, ca_len, key, key_len, update);
    if (pkg.path_plan) {
        if (repo_clock(&now) || now >= entry.expires) return 1;
        return sys_install(&pkg, pkg.name, update);
    }
    if (update) { puts("PKG: only dependency apps support upgrades"); return 1; }
    if (pkg.command) {
        const unsigned char *e = pkg.payload;
        if (pkg.size < 64 || memcmp(e, "\177ELF\2\1\1", 7) ||
            (e[16] != 2 && e[16] != 3) || e[17] || e[18] != 62 || e[19]) {
            puts("PKG: command payload is not an x86-64 ELF executable");
            return 1;
        }
    }
    if (repo_clock(&now)) return 1;
    if (now >= entry.expires) { puts("PKG: repository index expired during download"); return 1; }
    printf("PKG: repository revision %llu and package verified\n",
           (unsigned long long)entry.revision);
    return pkg.count ? install_bundle(&pkg, entry.digest) : install(&pkg);
}

static int repo_load_config(const unsigned char pin[32], struct pkg_repo_config *cfg) {
    unsigned char raw[PKG_REPO_CONFIG_MAX + 1], hash[32];
    if (!trusted_directory("/") || !regular_root_file(REPO_CONFIG)) {
        puts("PKG: no trusted repository configuration");
        return -1;
    }
    size_t len = read_bounded(REPO_CONFIG, raw, sizeof raw);
    if (!len) { puts("PKG: repository configuration unreadable or oversized"); return -1; }
    tls_sha256(raw, len, hash);
    if (memcmp(hash, pin, sizeof hash)) { puts("PKG: repository config fingerprint mismatch"); return -1; }
    if (pkg_repo_parse_config(raw, len, cfg)) {
        puts("PKG: malformed pinned repository configuration");
        return -1;
    }
    return 0;
}

static int repo_trust(const char *pin_text) {
    unsigned char pin[32];
    struct pkg_repo_config cfg;
    if (geteuid() || parse_sha256(pin_text, pin)) {
        puts("PKG: repository enrollment requires root and a trusted config fingerprint");
        return 2;
    }
    if (repo_load_config(pin, &cfg)) return 1;
    int fd = open(REPO_TRUST, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        puts("PKG: repository trust already enrolled or cannot be written");
        return 1;
    }
    char record[66];
    pkg_repo_hex_encode(pin, record);
    record[64] = '\n';
    int err = write_all(fd, record, 65) || fsync(fd);
    if (close(fd)) err = 1;
    if (err) { puts("PKG: repository trust write incomplete; inspect before retry"); return 1; }
    puts("PKG: repository configuration fingerprint enrolled");
    return 0;
}

static int repo_install(const char *name, const char *pin_text, int update) {
    struct pkg_repo_config cfg;
    unsigned char pin[32], hash[32], key[PKG_KEY_MAX + 1];
    if (geteuid() || !pkg_repo_name(name)) {
        puts("PKG: repository install requires root and a valid package name");
        return 2;
    }
    if (pin_text) {
        if (parse_sha256(pin_text, pin)) { puts("PKG: invalid repository config fingerprint"); return 2; }
    } else {
        unsigned char record[66];
        if (!trusted_directory("/") || !regular_root_file(REPO_TRUST) ||
            read_bounded(REPO_TRUST, record, sizeof record) != 65 || record[64] != '\n' ||
            pkg_repo_hex((const char *)record, 64, pin)) {
            puts("PKG: no enrolled repository config fingerprint");
            return 1;
        }
    }
    if (repo_load_config(pin, &cfg)) return 1;
    uint64_t now;
    if (repo_clock(&now)) return 1;
    if (!package_dir()) { puts("PKG: install requires a trusted /packages directory"); return 1; }
    size_t key_len = load_publisher_key(cfg.key, cfg.key_pin, key);
    if (!key_len) return 1;
    if (!regular_root_file(cfg.ca)) { puts("PKG: unknown or unsafe repository CA file"); return 1; }
    unsigned char *ca = malloc(PKG_REPO_CA_MAX + 1);
    if (!ca) return 1;
    size_t ca_len = read_bounded(cfg.ca, ca, PKG_REPO_CA_MAX + 1);
    tls_sha256(ca, ca_len, hash);
    if (!ca_len || memcmp(hash, cfg.ca_pin, sizeof hash)) {
        puts("PKG: repository CA fingerprint mismatch or missing CA");
        free(ca);
        return 1;
    }
    if (ca[0] != 0x30) ca[ca_len++] = 0; /* PSA/mbed TLS PEM parser includes final NUL. */
    int lock = open(REPO_LOCK, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (lock < 0) {
        puts("PKG: repository lock occupied; stop other package operations before inspection");
        free(ca);
        return 1;
    }
    int result = close(lock) ? 1 : repo_locked_install(&cfg, name, update, pin, ca, ca_len, key, key_len);
    free(ca);
    if (unlink(REPO_LOCK)) {
        puts("PKG: repository lock cleanup failed");
        return 1;
    }
    return result;
}
#endif

int main(int argc, char **argv) {
#ifdef PKG_BUNDLE_TEST_GATE
    if (argc == 4 && !strcmp(argv[1], "cut1")) { bundle_cut = 1; argv[1] = "install"; }
    if (argc == 4 && !strcmp(argv[1], "cut2")) { bundle_cut = 2; argv[1] = "install"; }
#endif
    if (argc == 3 && !strcmp(argv[1], "members")) return bundle_contents(argv[2], NULL);
    if (argc == 4 && !strcmp(argv[1], "read")) return bundle_contents(argv[2], argv[3]);
    if (argc == 2 && !strcmp(argv[1], "list")) {
#ifdef PKG_REPO
        if (sys_lookup(NULL, 0) > 0) return 1;
#endif
        return list_packages();
    }
    if (argc == 3 && (!strcmp(argv[1], "info") || !strcmp(argv[1], "remove"))) {
        int remove = !strcmp(argv[1], "remove");
#ifdef PKG_REPO
        int paths = sys_lookup(argv[2], remove);
        if (paths >= 0) return paths;
        int dep = dep_query(argv[2], remove);
        if (dep >= 0) return dep;
#endif
        return inspect_package(argv[2], remove);
    }
    if (argc == 3 && !strcmp(argv[1], "repo-trust")) {
#ifdef PKG_REPO
        return repo_trust(argv[2]);
#else
        puts("PKG: repository enrollment requires the maintained-crypto build");
        return 1;
#endif
    }
#if defined(PKG_REPO) && defined(PKG_DEP_TEST)
    if (argc == 3 && (!strcmp(argv[1],"dep-cut1") || !strcmp(argv[1],"dep-cut2"))) {
        dep_cut=argv[1][7]-'0';
        return repo_install(argv[2],NULL,0);
    }
#endif
#if defined(PKG_REPO) && defined(PKG_DEP_TEST)
    if (argc == 3 && (!strcmp(argv[1],"upgrade-cut1") || !strcmp(argv[1],"upgrade-cut2") ||
                      !strcmp(argv[1],"upgrade-cut3"))) {
        dep_cut=argv[1][11]-'0';
        return repo_install(argv[2],NULL,1);
    }
#endif
    if (argc == 3 && !strcmp(argv[1],"rollback")) {
#ifdef PKG_REPO
        int paths = sys_lookup(argv[2], 2);
        if (paths >= 0) return paths;
        return dep_rollback(argv[2]);
#else
        puts("PKG: rollback requires the maintained-crypto build");
        return 1;
#endif
    }
    if (argc >= 3 && (!strcmp(argv[1],"install") || !strcmp(argv[1],"upgrade")) &&
        argv[2][0] != '/') {
#ifdef PKG_REPO
        if (argc <= 4) return repo_install(argv[2], argc == 4 ? argv[3] : NULL, !strcmp(argv[1],"upgrade"));
        puts("Usage: run /pkg.elf install|upgrade NAME [TRUSTED_REPO_CONFIG_SHA256]");
        return 2;
#else
        puts("PKG: repository installs require the maintained-crypto build");
        return 1;
#endif
    }
#if defined(PKG_REPO) && defined(PKG_DEP_TEST)
    if (argc == 6 && (!strcmp(argv[1],"system-cut1") ||
                      !strcmp(argv[1],"system-cut2") || !strcmp(argv[1],"system-cut3"))) {
        system_cut=argv[1][10]-'0';
        argv[1]="upgrade-signed";
    }
#endif
    int signed_command = argc >= 2 &&
        (!strcmp(argv[1], "verify-signed") || !strcmp(argv[1], "install-signed") ||
         !strcmp(argv[1], "recover-signed") || !strcmp(argv[1], "upgrade-signed"));
    if (signed_command) {
        if (argc != 6 || argv[2][0] != '/' || argv[3][0] != '/') {
            puts("Usage: run /pkg.elf verify-signed|install-signed|upgrade-signed|recover-signed /archive.pkg /archive.sig KEY_ID TRUSTED_KEY_SHA256");
            return 2;
        }
#ifndef PKG_SIGNED
        puts("PKG: signed commands require the maintained-crypto build");
        return 1;
#endif
    } else if (argc != 4 || (strcmp(argv[1], "verify") && strcmp(argv[1], "install") &&
                             strcmp(argv[1], "recover")) ||
               argv[2][0] != '/' || strlen(argv[3]) != 64) {
        puts("Usage: run /pkg.elf verify|install|recover /archive.pkg TRUSTED_SHA256");
        puts("       run /pkg.elf verify-signed|install-signed|upgrade-signed|recover-signed /archive.pkg /archive.sig KEY_ID TRUSTED_KEY_SHA256");
        puts("       run /pkg.elf repo-trust TRUSTED_REPO_CONFIG_SHA256");
        puts("       run /pkg.elf install|upgrade NAME [TRUSTED_REPO_CONFIG_SHA256]");
        puts("       run /pkg.elf list");
        puts("       run /pkg.elf info|remove|members|rollback NAME");
        puts("       run /pkg.elf read NAME MEMBER");
        return 2;
    }
    int installing = !strcmp(argv[1], "install") || !strcmp(argv[1], "install-signed");
    int recovering = !strcmp(argv[1], "recover") || !strcmp(argv[1], "recover-signed");
    int upgrading = !strcmp(argv[1], "upgrade-signed");
    if ((installing || recovering || upgrading) && geteuid()) { puts("PKG: operation requires root"); return 1; }
    size_t len;
    if (load(argv[2], &len)) { puts("PKG: unreadable or oversized archive"); return 1; }
    unsigned char expected[32], digest[32];
    tls_sha256(archive, len, digest);
    if (signed_command) {
#ifdef PKG_SIGNED
        unsigned char pin[32];
        if (parse_sha256(argv[5], pin)) { puts("PKG: invalid publisher key fingerprint"); return 2; }
        if (verify_signature(argv[3], argv[4], pin, len)) return 1;
        memcpy(expected, digest, sizeof expected);
#endif
    } else {
        if (parse_sha256(argv[3], expected)) { puts("PKG: invalid digest"); return 2; }
        if (memcmp(digest, expected, sizeof digest)) { puts("PKG: digest mismatch"); return 1; }
    }
    struct package pkg;
    if (parse(archive, len, &pkg)) { puts("PKG: unsupported or invalid archive"); return 1; }
    if (pkg.path_plan) {
        if (!signed_command) {
            puts("PKG: system path packages require a trusted publisher");
            return 1;
        }
#if defined(PKG_SIGNED) && defined(PKG_REPO)
        if (installing || recovering || upgrading) return sys_install(&pkg, pkg.name, upgrading);
#else
        if (installing || recovering || upgrading) return 1;
#endif
        printf("PKG: verified system path package %s %s (%u files)\n",
               pkg.name, pkg.version, (unsigned)pkg.count);
        return 0;
    }
    if (upgrading) { puts("PKG: upgrade-signed requires a system path package"); return 1; }
    if (pkg.command || pkg.managed) {
        puts("PKG: command and dependency packages require a trusted HTTPS repository install");
        return 1;
    }
    if (signed_command) printf("PKG: trusted publisher %s\n", argv[4]);
    if (pkg.count) {
        if (installing) return install_bundle(&pkg, expected);
        if (recovering) return recover_bundle(&pkg, expected);
        printf("PKG: verified bundle %s %s (%u files)\n",
               pkg.name, pkg.version, (unsigned)pkg.count);
        return 0;
    }
    if (installing) return install(&pkg);
    if (recovering) return recover(&pkg);
    printf("PKG: verified %s %s (%u bytes)\n", pkg.name, pkg.version, (unsigned)pkg.size);
    return 0;
}
