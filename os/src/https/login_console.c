/* Opt-in local console. Do not include a default verifier in release media. */
#include <fcntl.h>
#include <file_info.h>
#include <mbedtls/constant_time.h>
#include <mbedtls/platform_util.h>
#include <psa/crypto.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define LOGIN_DB "/etc/opertu-login.db"
#define LOGIN_SHELL "/session-console.elf"
#define LOGIN_MAGIC "OPLOGIN1"
#define LIMIT 8
#define COST 600000
/* Values shared with kernel tty.h. Clear all input-echo modes. */
#define ECHO_BITS 0x039U
#define CANON 0x002U

extern int console_claim(void);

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

static int read_db(struct database *db) {
    vfs_stat_t st, config;
    if (file_lstat("/etc", &config) || config.uid || config.gid ||
        !(config.flags & OP_FILE_DIRECTORY) || (config.flags & OP_FILE_SYMLINK) ||
        (config.mode & 022) || file_lstat(LOGIN_DB, &st) || st.uid || st.gid ||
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

static int non_root_home(const struct account *a, char path[40]) {
    vfs_stat_t st;
    if (snprintf(path, 40, "/home/%s", a->name) >= 40 || file_lstat(path, &st)) return 0;
    return (st.flags & OP_FILE_DIRECTORY) && !(st.flags & OP_FILE_SYMLINK) &&
           st.uid == a->uid && st.gid == a->gid && (st.mode & 0777) == 0700;
}

int main(void) {
    if (setpgid(0, 0) || console_claim()) return 1;
    /* Remain in charge of restoring tty settings even if Ctrl+C arrives. */
    if (signal(SIGINT, SIG_IGN) == SIG_ERR || signal(SIGQUIT, SIG_IGN) == SIG_ERR ||
        signal(SIGTSTP, SIG_IGN) == SIG_ERR) return 1;
    struct database db;
    int rows = read_db(&db);
    if (rows < 1 || psa_crypto_init() != PSA_SUCCESS) {
        puts("Login configuration unavailable.");
        return 1;
    }
    unsigned failures = 0;
    for (;;) {
        char username[32] = {0};
        unsigned char secret[129] = {0}, check[32] = {0};
        if (write(1,"login: ",7) != 7) return 1;
        int n = read(0, username, sizeof username);
        if (n < 0) return 1;
        const struct account *selected = NULL;
        if (n > 0 && n < (int)sizeof username && (size_t)n == strlen(username) &&
            valid_name(username, sizeof username))
            for (int i = 0; i < rows; i++)
                if (!strcmp(username, db.accounts[i].name)) selected = &db.accounts[i];
        struct termios saved, quiet;
        if (ioctl(0, TCGETATTR, &saved) || !(saved.c_lflag & CANON)) return 1;
        quiet = saved;
        quiet.c_lflag &= ~ECHO_BITS;
        if (ioctl(0, TCSETATTR, &quiet)) return 1;
        int total = write(1, "Password: ", 10) == 10 ? read(0, secret, sizeof secret) : -1;
        int restored = ioctl(0, TCSETATTR, &saved);
        write(1, "\n", 1);
        int valid = total >= 15 && total <= 128;
        for (int i = 0; valid && i < total; i++)
            if (secret[i] < 32 || secret[i] > 126) valid = 0;
        const struct account *a = selected ? selected : &db.accounts[0];
        /* Unknown users and invalid lengths still do one bounded KDF. */
        const unsigned char dummy[] = "invalid-login-input";
        int derived = derivation(a, valid ? secret : dummy, valid ? (size_t)total : sizeof dummy - 1, check);
        int equal = !mbedtls_ct_memcmp(check, a->verifier, sizeof check);
        mbedtls_platform_zeroize(secret, sizeof secret);
        mbedtls_platform_zeroize(check, sizeof check);
        if (restored || total < 0) return 1;
        if (valid && derived && equal && selected) {
            char home[40], home_env[45], user_env[37];
            if (!non_root_home(a, home)) { puts("Account home is unavailable."); return 1; }
            snprintf(home_env, sizeof home_env, "HOME=%s", home);
            snprintf(user_env, sizeof user_env, "USER=%s", a->name);
            uid_t uid = a->uid;
            gid_t gid = a->gid;
            mbedtls_platform_zeroize(&db, sizeof db);
            if (console_enter_user(uid, gid) || chdir(home)) return 1;
            char *const argv[] = {LOGIN_SHELL, NULL};
            char *const env[] = {home_env, user_env, "PATH=/usr/bin:/bin", NULL};
            execve(LOGIN_SHELL, argv, env);
            return 1;
        }
        puts("Login incorrect.");
        if (failures < 3) failures++;
        sleep(1U << failures);
    }
}
