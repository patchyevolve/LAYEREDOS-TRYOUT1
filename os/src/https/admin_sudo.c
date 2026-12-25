/* Restricted admin package client and PID-1-managed local broker. */
#include "local_account_auth.h"
#include <signal.h>
#include <stdio.h>
#include <time.h>

#define SOCKET_NAME "/opertur-admin"
#define BROKER_MARKER "/init.sudo"
#define PKG_BINARY "/pkg.elf"
#define OWNER_TIMEOUT 90000
#define RESULT_TIMEOUT 160000

/* Version-one protocol has exactly one operation; no user-supplied argv/env. */
struct install_request {
    char version[4];
    char name[33];
    unsigned char length;
    unsigned char secret[129];
};
enum status { DENIED, READY, SUCCESS, PACKAGE_FAILED };
_Static_assert(sizeof(struct ucred) == 16, "local socket credential ABI");
static volatile int stopping;

static struct sockaddr_un peer_address = {AF_UNIX, SOCKET_NAME};

static void stop_broker(int signal_number) {
    if (signal_number == SIGTERM) stopping = 1;
}

static int name_ok(const char pkg[33]) {
    for (size_t i = 0; i < 33; ++i) {
        unsigned char c = (unsigned char)pkg[i];
        if (!c) return i != 0;
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || (i && c == '-'))) return 0;
    }
    return 0;
}

static int private_root_file(const char *path, int secret) {
    vfs_stat_t st;
    return !file_lstat(path, &st) && !st.uid && !st.gid &&
           !(st.mode & (secret ? 077 : 022)) &&
           !(st.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK));
}

static int endpoint(int fd, struct ucred *cred) {
    socklen_t size = sizeof(*cred);
    return !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, cred, &size) &&
           size == sizeof(*cred) && cred->pid > 0;
}

static long long monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) return -1;
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int channel(int fd) {
    int nonblocking = 1;
    return fcntl(fd, F_SETFD, FD_CLOEXEC) || ioctl(fd, FIONBIO, &nonblocking) ? -1 : 0;
}

static int transfer(int fd, void *buf, size_t size, int sending, int timeout_ms) {
    long long at = monotonic_ms();
    if (at < 0) return -1;
    long long end = at + timeout_ms;
    size_t offset = 0;
    while (offset < size) {
        long long left = end - monotonic_ms();
        if (stopping || left <= 0 || left > timeout_ms) return -1;
        struct pollfd p = {.fd = fd, .events = sending ? POLLOUT : POLLIN};
        if (poll(&p, 1, (int)left) != 1) return -1;
        if (!(p.revents & p.events)) return -1;
        unsigned char *part = (unsigned char *)buf + offset;
        ssize_t n = sending ? send(fd, part, size - offset, 0) :
                              recv(fd, part, size - offset, 0);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (n <= 0) return -1;
        offset += (size_t)n;
    }
    return 0;
}

static unsigned char install(char name[33]) {
    if (!private_root_file(PKG_BINARY, 0)) return PACKAGE_FAILED;
    pid_t child = fork();
    if (child < 0) return PACKAGE_FAILED;
    if (!child) {
        char *const args[] = {PKG_BINARY, "install", name, NULL};
        char *const env[] = {NULL};
        execve(PKG_BINARY, args, env);
        _exit(127);
    }
    int status = -1;
    pid_t reaped;
    do { reaped = waitpid(child, &status, 0); } while (reaped < 0 && errno == EINTR);
    return reaped == child && status == 0 ? SUCCESS : PACKAGE_FAILED;
}

static void answer(int fd) {
    struct ucred peer = {0};
    unsigned char status = DENIED;
    struct database db = {0};
    struct install_request request = {0};
    unsigned char checked[32] = {0};
    if (channel(fd)) return;
    if (!endpoint(fd, &peer) || peer.uid != OWNER_ID || peer.gid != OWNER_ID ||
        !first_boot_profile() || read_db(&db) < 1 ||
        db.accounts[0].uid != peer.uid || db.accounts[0].gid != peer.gid) goto done;
    status = READY;
    if (transfer(fd, &status, 1, 1, 2500)) goto cleanup;
    status = DENIED;
    if (!transfer(fd, &request, sizeof request, 0, OWNER_TIMEOUT) &&
        !memcmp(request.version, "OP01", 4) && name_ok(request.name) &&
        valid_secret(request.secret, request.length)) {
        int ok = derivation(&db.accounts[0], request.secret, request.length, checked) &&
                 !mbedtls_ct_memcmp(checked, db.accounts[0].verifier, sizeof checked);
        mbedtls_platform_zeroize(request.secret, sizeof request.secret);
        mbedtls_platform_zeroize(checked, sizeof checked);
        mbedtls_platform_zeroize(&db, sizeof db);
        if (ok && !stopping) status = install(request.name);
        else if (!stopping) sleep(2);
    }
done:
    if (!stopping) (void)transfer(fd, &status, 1, 1, 2500);
cleanup:
    mbedtls_platform_zeroize(&request, sizeof request);
    mbedtls_platform_zeroize(checked, sizeof checked);
    mbedtls_platform_zeroize(&db, sizeof db);
}

static int broker(void) {
    if (getuid() || geteuid() || getppid() != 1 || !first_boot_profile() ||
        !private_root_file(BROKER_MARKER, 1) || chdir("/") ||
        psa_crypto_init() != PSA_SUCCESS || signal(SIGTERM, stop_broker) == SIG_ERR)
        return 1;
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0 || channel(listener) ||
        bind(listener, (struct sockaddr *)&peer_address, sizeof peer_address) ||
        listen(listener, 4)) {
        if (listener >= 0) close(listener);
        return 1;
    }
    puts("sudo: restricted package broker ready");
    while (!stopping) {
        struct pollfd waiting = {.fd = listener, .events = POLLIN};
        if (poll(&waiting, 1, 1000) != 1 || !(waiting.revents & POLLIN)) continue;
        int client = accept(listener, NULL, NULL);
        if (client < 0) continue;
        answer(client);
        close(client);
    }
    close(listener);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--broker")) return broker();
    if (argc != 4 || strcmp(argv[1], "pkg") || strcmp(argv[2], "install") ||
        !name_ok(argv[3])) {
        puts("Usage: sudo pkg install NAME");
        return 2;
    }
    struct ucred cred = {0};
    unsigned char status = DENIED;
    struct install_request req = {{'O','P','0','1'}, {0}, 0, {0}};
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || channel(fd) ||
        connect(fd, (struct sockaddr *)&peer_address, sizeof peer_address) ||
        !endpoint(fd, &cred) || cred.uid || cred.gid) {
        if (fd >= 0) close(fd);
        puts("sudo: trusted admin service unavailable");
        return 1;
    }
    if (transfer(fd, &status, 1, 0, 5000) || status != READY) {
        close(fd);
        puts("sudo: this account is not authorized");
        return 1;
    }
    memcpy(req.name, argv[3], strlen(argv[3]) + 1);
    printf("Admin action: install signed package %s\n", req.name);
    int len = read_secret("Owner passphrase: ", req.secret);
    int sent = 0;
    if (valid_secret(req.secret, len)) {
        req.length = (unsigned char)len;
        sent = !transfer(fd, &req, sizeof req, 1, 3000);
    }
    mbedtls_platform_zeroize(&req, sizeof req);
    status = DENIED;
    int received = sent && !transfer(fd, &status, 1, 0, RESULT_TIMEOUT);
    close(fd);
    if (!received || status != SUCCESS) {
        puts(received && status == PACKAGE_FAILED ? "sudo: signed package install failed" :
              "sudo: authentication failed or request cancelled");
        return 1;
    }
    puts("sudo: signed package installed");
    return 0;
}
