#ifndef OPERTUR_LOCAL_ACCOUNT_AUTH_H
#define OPERTUR_LOCAL_ACCOUNT_AUTH_H

#include <errno.h>
#include <fcntl.h>
#include <file_info.h>
#include <mbedtls/constant_time.h>
#include <mbedtls/platform_util.h>
#include <psa/crypto.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define LOGIN_DB "/etc/opertu-login.db"
#define SETUP_MARKER "/etc/opertu-first-boot"
#define OWNER_ID 1000
#define LOGIN_MAGIC "OPLOGIN1"
#define LIMIT 8
#define COST 600000
/* Values shared with kernel tty.h. Clear all input-echo modes. */
#define ECHO_BITS 0x039U
#define CANON 0x002U


struct account {
    char name[32];
    uint32_t uid, gid;
    unsigned char salt[16], verifier[32];
};
struct database {
    char magic[8];
    struct account accounts[LIMIT];
};
_Static_assert(sizeof(struct account) == 88, "login database record size");

static int valid_name(const char *s, size_t cap) {
    if (!cap || *s < 'a' || *s > 'z') return 0;
    size_t i = 1;
    for (; i < cap && s[i]; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') ||
              s[i] == '_' || s[i] == '-')) return 0;
    return i < cap;
}

static int trusted_etc(void) {
    vfs_stat_t st;
    return !file_lstat("/etc", &st) && !st.uid && !st.gid && !(st.mode & 022) &&
           (st.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK)) == OP_FILE_DIRECTORY;
}

static int first_boot_profile(void) {
    vfs_stat_t st;
    return trusted_etc() && !file_lstat(SETUP_MARKER, &st) && !st.uid && !st.gid &&
           !(st.mode & 077) && !(st.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK)) && st.size == 9;
}

static int read_db(struct database *db) {
    vfs_stat_t st;
    if (!trusted_etc()) return -1;
    if (file_lstat(LOGIN_DB, &st)) return errno == ENOENT ? 0 : -1;
    if (st.uid || st.gid ||
        (st.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK)) || (st.mode & 077) ||
        st.size <= sizeof db->magic || st.size > sizeof(*db) ||
        (st.size - sizeof db->magic) % sizeof(struct account))
        return -1;
    int fd = open(LOGIN_DB, O_RDONLY);
    if (fd < 0) return -1;
    size_t used = 0;
    while (used < st.size) {
        int n = read(fd, (char*)db + used, st.size - used);
        if (n <= 0) { close(fd); return -1; }
        used += n;
    }
    char extra;
    int tail = read(fd, &extra, 1);
    close(fd);
    if (tail != 0 || memcmp(db->magic, LOGIN_MAGIC, sizeof db->magic)) return -1;
    int count = (int)((used - sizeof db->magic) / sizeof(struct account));
    for (int i = 0; i < count; i++) {
        const struct account* a = &db->accounts[i];
        if (!valid_name(a->name, sizeof a->name) || a->uid < 1000 ||
            a->gid < 1000 || a->uid >= 0x80000000U || a->gid >= 0x80000000U)
            return -1;
        for (int j = 0; j < i; j++)
            if (a->uid == db->accounts[j].uid || !strcmp(a->name, db->accounts[j].name))
                return -1;
    }
    return count;
}

static int derivation(const struct account *a, const unsigned char *secret, size_t length,
                      unsigned char out[32]) {
    psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;
    psa_status_t rc = psa_key_derivation_setup(&op, PSA_ALG_PBKDF2_HMAC(PSA_ALG_SHA_256));
    if (!rc) rc = psa_key_derivation_input_integer(&op, PSA_KEY_DERIVATION_INPUT_COST, COST);
    if (!rc) rc = psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SALT,
                                                a->salt, sizeof a->salt);
    if (!rc) rc = psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_PASSWORD, secret, length);
    if (!rc) rc = psa_key_derivation_output_bytes(&op, out, 32);
    psa_key_derivation_abort(&op);
    return rc == PSA_SUCCESS;
}

static int read_secret(const char *prompt, unsigned char secret[129]) {
    struct termios saved, quiet;
    if (ioctl(0, TCGETATTR, &saved) || !(saved.c_lflag & CANON)) return -1;
    quiet = saved;
    quiet.c_lflag &= ~ECHO_BITS;
    if (ioctl(0, TCSETATTR, &quiet)) return -1;
    size_t len = strlen(prompt);
    int n = write(1, prompt, len) == (ssize_t)len ? read(0, secret, 129) : -1;
    int restored = ioctl(0, TCSETATTR, &saved);
    (void)write(1, "\n", 1);
    return restored ? -1 : n;
}

static int valid_secret(const unsigned char *secret, int length) {
    if (length < 15 || length > 128) return 0;
    for (int i = 0; i < length; ++i)
        if (secret[i] < 32 || secret[i] > 126) return 0;
    return 1;
}

#endif
