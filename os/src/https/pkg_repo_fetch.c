#include <dns_client.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <mbedtls/ssl.h>
#include "https_client.h"
#include "pkg_repo_fetch.h"

static int connect_repo(const struct pkg_repo_config *cfg) {
    struct sockaddr_in addr = {0};
    uint8_t ip[4];
    if (cfg->has_peer) memcpy(ip, cfg->peer4, sizeof ip);
    else if (dns_lookup4(cfg->host, ip, 3000)) return -1;
    addr.sin_family = AF_INET;
    addr.sin_port = __builtin_bswap16((uint16_t)cfg->port);
    memcpy(&addr.sin_addr, ip, sizeof ip);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval timeout = {.tv_sec = 12, .tv_usec = 0};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) ||
        connect(fd, (const struct sockaddr *)&addr, sizeof addr)) {
        close(fd);
        return -1;
    }
    return fd;
}

int pkg_repo_fetch(const struct pkg_repo_config *cfg, const uint8_t *ca, size_t ca_len,
                   const char *path, uint8_t *body, size_t cap, size_t *used) {
    char request[640];
    const size_t path_len = strlen(path);
    if (path_len < 7 || path_len > 96 || memcmp(path, "/repo/", 6) || cap > PKG_REPO_ARCHIVE_MAX) return -1;
    for (size_t i = 6; i < path_len; ++i) {
        char c = path[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-'))
            return -1;
    }
    int length = snprintf(request, sizeof request,
                          "GET %s HTTP/1.0\r\nHost: %s:%u\r\nConnection: close\r\n\r\n",
                          path, cfg->host, cfg->port);
    if (length <= 0 || (size_t)length >= sizeof request) return -1;
    uint8_t *response = malloc(cap + 8192);
    if (!response) return -1;
    uint32_t flags = 0;
    int n = -1;
    /* GET has no guest-side effect. Retry once on a fresh connection for
     * an authenticated session interrupted by transport, never for
     * certificate failures or a malformed HTTP response. */
    for (int attempt = 0; attempt < 2; ++attempt) {
        int fd = connect_repo(cfg);
        if (fd < 0) break;
        n = opertur_https_fetch(fd, cfg->host, ca, ca_len, request, (size_t)length,
                               response, cap + 8192, &flags, NULL);
        close(fd);
        if (!flags && attempt == 0 &&
            (n == MBEDTLS_ERR_SSL_INTERNAL_ERROR || n == MBEDTLS_ERR_SSL_TIMEOUT)) {
            puts("PKG: retrying one interrupted HTTPS GET");
            continue;
        }
        break;
    }
    if (n == -1) {
        free(response);
        puts("PKG: repository DNS or TCP connection failed");
        return -1;
    }
    size_t offset = 0;
    if (n < 0 || opertur_http_repo_body(response, (size_t)n, &offset) ||
        (size_t)n - offset > cap) {
        free(response);
        printf("PKG: repository HTTPS or response rejected (result=%d certificate_flags=%x)\n", n, flags);
        return -1;
    }
    *used = (size_t)n - offset;
    memcpy(body, response + offset, *used);
    free(response);
    return 0;
}
