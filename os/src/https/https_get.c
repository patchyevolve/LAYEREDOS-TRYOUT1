/* Small authenticated fetch client. Linux's libc and trust configuration
 * are not used. A release must supply independently verified CA anchors. */
#include <dns_client.h>
#include <fcntl.h>
#include <file_output.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <mbedtls/base64.h>
#include <psa/crypto.h>
#include "https_client.h"

enum { CA_CAP = 262144, RESPONSE_CAP = 65536, DNS_MS = 10000, CONNECT_MS = 6500, STREAM_MS = 12000 };

static int dns_hostname(const char *s) {
    size_t n = strlen(s), label = 0;
    if (!n || n > 253 || s[n-1] == '.') return 0;
    for (size_t i = 0; i < n; ++i) {
        unsigned c = (unsigned char)s[i];
        if (c == '.') {
            if (!label || s[i-1] == '-') return 0;
            label = 0;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || (c == '-' && label))) return 0;
        if (++label > 63) return 0;
    }
    return label && s[n-1] != '-';
}

static int web_path(const char *s) {
    if (s[0] != '/' || strlen(s) > 1536) return 0;
    for (; *s; ++s) {
        unsigned c = (unsigned char)*s;
        if (c <= ' ' || c >= 127 || c == '#') return 0;
    }
    return 1;
}

static int port_number(const char *s) {
    int value = 0;
    if (!*s) return -1;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9' || value > 6553) return -1;
        value = value * 10 + *s - '0';
    }
    return value > 0 && value <= 65535 ? value : -1;
}

static int ipv4_literal(const char *s, uint8_t out[4]) {
    for (int i = 0; i < 4; ++i) {
        unsigned count = 0, n = 0;
        while (*s >= '0' && *s <= '9') {
            if (++count > 3) return 0;
            n = n * 10 + (unsigned)(*s++ - '0');
        }
        if (!count || n > 255) return 0;
        out[i] = (uint8_t)n;
        if (i < 3 && *s++ != '.') return 0;
    }
    return !*s;
}

static int dial(const char *host, int af, int port, const uint8_t *peer4) {
    int fd;
    struct timeval deadline = {.tv_sec = CONNECT_MS/1000, .tv_usec = (CONNECT_MS%1000)*1000};
    struct sockaddr_in v4 = {0};
    struct sockaddr_in6 v6 = {0};
    struct sockaddr *destination;
    socklen_t size;
    if (af == AF_INET6) {
        if (dns_lookup6(host, v6.sin6_addr, DNS_MS)) return -1;
        v6.sin6_family = AF_INET6;
        v6.sin6_port = __builtin_bswap16((uint16_t)port);
        destination = (struct sockaddr*)&v6;
        size = sizeof(v6);
    } else {
        uint8_t addr[4];
        if (peer4) memcpy(addr, peer4, sizeof(addr));
        else if (dns_lookup4(host, addr, DNS_MS)) return -1;
        v4.sin_family = AF_INET;
        v4.sin_port = __builtin_bswap16((uint16_t)port);
        memcpy(&v4.sin_addr, addr, sizeof(addr));
        destination = (struct sockaddr*)&v4;
        size = sizeof(v4);
    }
    fd = socket(af, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &deadline, sizeof(deadline)) ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &deadline, sizeof(deadline)) ||
        connect(fd, destination, size)) { close(fd); return -1; }
    /* Individual TLS reads and writes have their own bounded budget.
     * Do not reuse the shorter connect deadline for a delayed handshake. */
    deadline.tv_sec=STREAM_MS/1000;
    deadline.tv_usec=(STREAM_MS%1000)*1000;
    if (setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&deadline,sizeof deadline) ||
        setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&deadline,sizeof deadline)) { close(fd); return -1; }
    return fd;
}

static int save_body(const char *dir, const char *path, const uint8_t *body, size_t len) {
    struct file_output out;
    int debris;
    if (file_output_begin(&out, dir)) return -1;
    int written = !file_output_write(&out, body, len);
    int result = file_output_finish(&out, path, written, &debris);
    if (debris) puts("HTTPS output: could not remove hidden temporary file");
    if (result == 1) puts("HTTPS output: complete file published; persistence not confirmed");
    return result;
}

int main(int argc, char **argv) {
    int af = AF_INET, port = 443, at = 1, checksum = 0;
    uint8_t ip[4], *peer4 = NULL;
    const char *output = NULL;
    while (at < argc && argv[at][0] == '-') {
        const char *opt = argv[at++];
        if (!strcmp(opt, "--sha256")) checksum = 1;
        else if (!strcmp(opt, "--output") && !output && at < argc) output = argv[at++];
        else if (!strcmp(opt, "-4")) af = AF_INET;
        else if (!strcmp(opt, "-6")) af = AF_INET6;
        else if (!strcmp(opt, "-p") && at < argc) {
            port = port_number(argv[at++]);
            if (port < 0) return 2;
        } else if (!strcmp(opt, "--peer4") && at < argc && ipv4_literal(argv[at++], ip)) {
            peer4 = ip; /* Only selects the peer address, not the verified name. */
        } else return 2;
    }
    if (argc < at+1 || argc > at+3 || !dns_hostname(argv[at]) || (peer4 && af != AF_INET) || (checksum && output)) {
        puts("usage: https-get [--sha256 | --output filename] [-4|-6] [-p port] [--peer4 IPv4] hostname [/path] [/ca-file]");
        return 2;
    }
    const char *host = argv[at];
    const char *path = argc > at+1 ? argv[at+1] : "/";
    const char *trust = argc > at+2 ? argv[at+2] : "/ca-bundle.pem";
    if (!web_path(path) || trust[0] != '/') return 2;
    char output_dir[256], output_path[256];
    if (output) {
        if (output_paths(output, output_dir, output_path)) {
            puts("HTTPS output: use a filename in a directory you own that others cannot modify");
            return 2;
        }
        vfs_stat_t present;
        if (!file_lstat(output_path, &present)) {
            puts("HTTPS output: destination already exists; refusing overwrite");
            return 2;
        }
    }
    uint8_t *anchors = malloc(CA_CAP + 1);
    size_t response_cap = (checksum || output) ? OPERTUR_HTTP_CAP : RESPONSE_CAP;
    uint8_t *reply = malloc(response_cap);
    char *request = malloc(2048);
    if (!anchors || !reply || !request) {
        free(anchors); free(reply); free(request);
        return 3;
    }
    int ret = 1;
    int root = open(trust, O_RDONLY);
    if (root < 0) { puts("No trusted CA file; refusing HTTPS."); goto done; }
    size_t len = 0;
    while (len <= CA_CAP) {
        ssize_t n = read(root, anchors + len, CA_CAP + 1 - len);
        if (n < 0) { len = 0; break; }
        if (!n) break;
        len += (size_t)n;
    }
    close(root);
    if (!len || len > CA_CAP) { puts("Missing or oversized CA bundle."); goto done; }
    if (len > 4 && !memcmp(anchors, "b64:", 4)) {
        uint8_t der[512];
        size_t der_len = 0;
        if (mbedtls_base64_decode(der, sizeof(der), &der_len, anchors + 4, len - 4) || !der_len) {
            puts("Invalid b64: DER trust anchor.");
            goto done;
        }
        memcpy(anchors, der, der_len);
        len = der_len;
    } else if (anchors[0] != 0x30) {
        anchors[len++] = 0;
    }
    int req_len = snprintf(request, 2048,
                           "GET %s HTTP/1.0\r\nHost: %s\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n", path, host);
    if (req_len <= 0 || req_len >= 2048) goto done;
    int fd = dial(host, af, port, peer4);
    if (fd < 0) { puts("DNS lookup or TCP connection failed."); goto done; }
    uint32_t verify = 0;
    int authenticated_close;
    int read_len = opertur_https_fetch(fd, host, anchors, len, request, (size_t)req_len,
                                       reply, response_cap, &verify, &authenticated_close);
    close(fd);
    if (read_len < 0) {
        printf("HTTPS failed: error=%d certificate_flags=%x\n", read_len, verify);
        goto done;
    }
    if (output) {
        size_t offset;
        if (opertur_http_download_body(reply, read_len, authenticated_close, &offset)) {
            puts("HTTPS failed: incomplete or unsupported response body; nothing saved");
            goto done;
        }
        int saved = save_body(output_dir, output_path, reply + offset, (size_t)read_len - offset);
        if (saved < 0) puts("HTTPS output: could not save without overwriting");
        if (saved) goto done;
        printf("HTTPS saved %lu bytes\n", (size_t)read_len - offset);
        ret = 0;
        goto done;
    }
    if (checksum) {
        size_t offset, hash_len;
        uint8_t digest[32];
        if (opertur_http_download_body(reply, read_len, authenticated_close, &offset) ||
            psa_crypto_init() != PSA_SUCCESS ||
            psa_hash_compute(PSA_ALG_SHA_256, reply + offset, (size_t)read_len - offset,
                             digest, sizeof digest, &hash_len) != PSA_SUCCESS ||
            hash_len != sizeof digest) {
            puts("HTTPS failed: incomplete body or checksum unavailable");
            goto done;
        }
        char hex[65];
        const char digits[] = "0123456789abcdef";
        for (size_t i = 0; i < sizeof digest; i++) {
            hex[i*2] = digits[digest[i] >> 4];
            hex[i*2+1] = digits[digest[i] & 15];
        }
        hex[64] = 0;
        printf("HTTPS body SHA-256 %s (%lu bytes)\n", hex, (size_t)read_len - offset);
        ret = 0;
        goto done;
    }
    for (int at = 0; at < read_len; ) {
        ssize_t n = write(1, reply + at, (size_t)(read_len-at));
        if (n <= 0) goto done;
        at += (int)n;
    }
    ret = 0;
done:
    free(anchors); free(reply); free(request);
    return ret;
}
