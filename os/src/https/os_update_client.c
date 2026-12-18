/*
 * Root OS updater. No network key is trusted by default. The operator pins
 * the separate OS configuration, its TLS CA and the OS manifest publisher.
 * Firmware authenticates the independently signed PE again on trial boot.
 */
#include <fcntl.h>
#include <file_info.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../lib/libuser/syscall.h"
#include "../libtls/sha256.h"
#include "https_client.h"
#include "pkg_repo_fetch.h"
#include "pkg_signature.h"

#define CONFIG "/os-update.conf"
#define KEY_FILE "/os-update-key.der"
#define MANIFEST_BYTES 64
#define IMAGE_MAX (4U * 1024U * 1024U)
#define PIECE_BYTES (64U * 1024U)
static const char signature_domain[] = "OPERtur-OS-MANIFEST-v1\n";
static uint8_t ca[PKG_REPO_CA_MAX + 1];

static size_t trusted_file(const char *path, uint8_t *buf, size_t cap) {
    vfs_stat_t st;
    if (file_lstat(path, &st) || st.uid || (st.mode & 022) ||
        (st.flags & (OP_FILE_DIRECTORY | OP_FILE_SYMLINK))) return 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    size_t len = 0;
    while (len < cap) {
        long n = read(fd, buf + len, cap - len);
        if (n < 0) { close(fd); return 0; }
        if (!n) break;
        len += (size_t)n;
    }
    return close(fd) || len == cap ? 0 : len;
}

static int pinned(const uint8_t *p, size_t len, const uint8_t pin[32]) {
    uint8_t hash[32];
    if (len == 0) return 0;
    tls_sha256(p, len, hash);
    return !memcmp(hash, pin, 32);
}

static uint64_t le64(const uint8_t *p) {
    uint64_t n = 0;
    for (unsigned i = 0; i < 8; i++) n |= (uint64_t)p[i] << (i * 8);
    return n;
}

int main(int argc, char **argv) {
    uint8_t config[PKG_REPO_CONFIG_MAX + 1], explicit_pin[32];
    uint8_t key[1025], sig[PKG_RSA_SIGNATURE_BYTES], manifest[MANIFEST_BYTES], hash[32];
    size_t got;
    struct pkg_repo_config cfg;
    struct timespec now;
    if (getuid() || geteuid()) {
        puts("UPDATE: administrator privileges required");
        return 1;
    }
    if (argc != 2 || pkg_repo_hex(argv[1], strlen(argv[1]), explicit_pin)) {
        puts("Usage: run /os-update.elf <trusted OS configuration SHA-256>");
        return 1;
    }
    size_t len = trusted_file(CONFIG, config, sizeof config);
    if (!pinned(config, len, explicit_pin) ||
        pkg_repo_parse_config(config, len, &cfg) ||
        strcmp(cfg.key, "os-publisher")) {
        puts("UPDATE: OS configuration missing or fingerprint mismatch");
        return 1;
    }
    size_t key_len = trusted_file(KEY_FILE, key, sizeof key);
    size_t ca_len = trusted_file(cfg.ca, ca, sizeof ca);
    if (!pinned(ca, ca_len, cfg.ca_pin) || !pinned(key, key_len, cfg.key_pin)) {
        puts("UPDATE: OS signing key or HTTPS trust anchor mismatch");
        return 1;
    }
    if (ca[0] != 0x30) ca[ca_len++] = 0; /* PEM requires the NUL terminator. */
    if (clock_gettime(CLOCK_PLATFORM_UTC, &now) || now.tv_sec < 1577836800LL ||
        now.tv_sec >= 4102444800LL) {
        puts("UPDATE: trusted platform UTC unavailable");
        return 1;
    }
    if (pkg_repo_fetch(&cfg, ca, ca_len, "/repo/os-current.manifest",
                      manifest, sizeof manifest, &got) || got != sizeof manifest ||
        pkg_repo_fetch(&cfg, ca, ca_len, "/repo/os-current.sig",
                      sig, sizeof sig, &got) || got != sizeof sig) {
        puts("UPDATE: HTTPS manifest fetch failed");
        return 1;
    }
    tls_sha256_ctx sha;
    tls_sha256_init(&sha);
    tls_sha256_update(&sha, (const uint8_t *)signature_domain, sizeof signature_domain - 1);
    tls_sha256_update(&sha, manifest, sizeof manifest);
    tls_sha256_final(&sha, hash);
    if (pkg_rsa_pss_verify(key, key_len, hash, sig)) {
        puts("UPDATE: OS manifest signature rejected");
        return 1;
    }
    const uint64_t release = le64(manifest + 8);
    const uint64_t expiry = le64(manifest + 16);
    const uint64_t size = le64(manifest + 24);
    if (memcmp(manifest, "OPOSX641", 8) || !release || release == UINT64_MAX ||
        release < cfg.floor || expiry <= (uint64_t)now.tv_sec ||
        expiry >= 4102444800ULL || size < 512 || size > IMAGE_MAX) {
        puts("UPDATE: OS manifest format, sequence, expiry, or image size rejected");
        return 1;
    }
    uint8_t *image = malloc(size);
    if (!image) { puts("UPDATE: insufficient memory for declared image size"); return 1; }
    int error = 1;
    /* Retain the existing, verified per-request HTTP limit. No segment is
     * passed to the kernel until the entire signed length and hash match. */
    for (size_t off = 0; off < size; ) {
        size_t take = size - off < PIECE_BYTES ? size - off : PIECE_BYTES;
        char path[64];
        int plen = snprintf(path, sizeof path, "/repo/os-%llu-%03u.part",
                            (unsigned long long)release, (unsigned)(off / PIECE_BYTES));
        if (plen <= 0 || (size_t)plen >= sizeof path ||
            pkg_repo_fetch(&cfg, ca, ca_len, path, image + off, take, &got) || got != take) {
            puts("UPDATE: HTTPS image chunk failed or was incomplete");
            goto done;
        }
        off += take;
    }
    if (!pinned(image, size, manifest + 32) || image[0] != 'M' || image[1] != 'Z') {
        puts("UPDATE: image digest or format rejected");
        goto done;
    }
    long result = __syscall5(SYS_OS_UPDATE_STAGE, (long)image, (long)size, (long)release,
                             (long)(manifest + 32), 0);
    if (result < 0) {
        printf("UPDATE: slot staging refused (status=%ld)\n", result);
        goto done;
    }
    printf("UPDATE: release %llu staged; reboot when ready for one trial\n",
           (unsigned long long)release);
    error = 0;
done:
    free(image);
    return error;
}
