/* Opt-in local console. Do not include a default verifier in release media. */
#include <errno.h>
#include <fcntl.h>
#include <file_output.h>
#include <syscall_defs.h>
#include "../lib/libuser/syscall.h"
#include <file_info.h>
#include <mbedtls/constant_time.h>
#include <mbedtls/platform_util.h>
#include <psa/crypto.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "local_account_auth.h"

#define LOGIN_SHELL "/session-console.elf"
extern int console_claim(void);

static int non_root_home(const struct account *a, char path[40]) {
    vfs_stat_t st;
    if (snprintf(path, 40, "/home/%s", a->name) >= 40 || file_lstat(path, &st)) return 0;
    return (st.flags & OP_FILE_DIRECTORY) && !(st.flags & OP_FILE_SYMLINK) &&
           st.uid == a->uid && st.gid == a->gid && (st.mode & 0777) == 0700;
}

static int provision_owner(struct database *db) {
    puts("OPERtur first boot: create the owner account.");
    puts("Username: 1 to 31 lowercase letters, digits, hyphens or underscores; start with a letter.");
    puts("Passphrase: 15 to 128 printable ASCII characters; typing is hidden.");
    for (;;) {
        char name[32] = {0};
        if (write(1, "Choose username: ", 17) != 17) return -1;
        int n = read(0, name, sizeof name);
        if (n < 0) return -1;
        if (n == 0) {
            puts("No username entered; try again.");
            continue;
        }
        if (n >= (int)sizeof name || (size_t)n != strlen(name) || !valid_name(name, sizeof name)) {
            puts("Use 1 to 31 lowercase letters, digits, hyphens or underscores; start with a letter.");
            continue;
        }
        unsigned char pass[129] = {0}, confirm[129] = {0};
        int len = read_secret("Choose passphrase: ", pass);
        int again = len >= 0 ? read_secret("Confirm passphrase: ", confirm) : -1;
        int equal = valid_secret(pass, len) && len == again &&
                    !mbedtls_ct_memcmp(pass, confirm, sizeof pass);
        mbedtls_platform_zeroize(confirm, sizeof confirm);
        if (len < 0 || again < 0) {
            mbedtls_platform_zeroize(pass, sizeof pass);
            return -1;
        }
        if (!equal) {
            mbedtls_platform_zeroize(pass, sizeof pass);
            puts("Passphrases must match and contain 15 to 128 printable ASCII characters.");
            continue;
        }
        memset(db, 0, sizeof(*db));
        memcpy(db->magic, LOGIN_MAGIC, sizeof db->magic);
        struct account *a = &db->accounts[0];
        memcpy(a->name, name, sizeof name);
        a->uid = a->gid = OWNER_ID;
        puts("Saving owner account. This may take a few minutes.");
        int derived = psa_generate_random(a->salt, sizeof a->salt) == PSA_SUCCESS &&
                      derivation(a, pass, (size_t)len, a->verifier);
        mbedtls_platform_zeroize(pass, sizeof pass);
        if (!derived || chdir("/etc")) return -1;
        struct file_output staged;
        char dir[256], path[256];
        if (output_paths("opertu-login.db", dir, path) || file_output_begin(&staged, dir)) return -1;
        int written = !file_output_write(&staged, db, sizeof db->magic + sizeof(*a));
        int cleanup;
        int rc = file_output_finish(&staged, path, written, &cleanup);
        if (rc || cleanup || chdir("/")) return -1;
        puts("Owner account saved. Sign in to finish setup.");
        return 0;
    }
}

int main(void) {
    if (setpgid(0, 0) || console_claim()) return 1;
    /* Remain in charge of restoring tty settings even if Ctrl+C arrives. */
    if (signal(SIGINT, SIG_IGN) == SIG_ERR || signal(SIGQUIT, SIG_IGN) == SIG_ERR ||
        signal(SIGTSTP, SIG_IGN) == SIG_ERR) return 1;
    struct database db;
    if (psa_crypto_init() != PSA_SUCCESS) return 1;
    int setup = first_boot_profile();
    int rows = read_db(&db);
    if (setup && rows == 0 && !provision_owner(&db)) rows = read_db(&db);
    if (rows < 1 || (setup && (db.accounts[0].uid != OWNER_ID ||
                             db.accounts[0].gid != OWNER_ID))) {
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
        int total = read_secret("Password: ", secret);
        int valid = valid_secret(secret, total);
        const struct account *a = selected ? selected : &db.accounts[0];
        /* Unknown users and invalid lengths still do one bounded KDF. */
        const unsigned char dummy[] = "invalid-login-input";
        int derived = derivation(a, valid ? secret : dummy, valid ? (size_t)total : sizeof dummy - 1, check);
        int equal = !mbedtls_ct_memcmp(check, a->verifier, sizeof check);
        mbedtls_platform_zeroize(secret, sizeof secret);
        mbedtls_platform_zeroize(check, sizeof check);
        if (total < 0) return 1;
        if (valid && derived && equal && selected) {
            char home[40], home_env[45], user_env[37];
            if (!non_root_home(a, home) &&
                (!setup || a->uid != OWNER_ID || a->gid != OWNER_ID ||
                 __syscall1(SYS_CONSOLE_SETUP_HOME, (long)a->name) ||
                 !non_root_home(a, home))) {
                puts("Account home is unavailable.");
                return 1;
            }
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
